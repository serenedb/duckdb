#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/tableref/bound_joinref.hpp"
#include "duckdb/planner/constraints/bound_check_constraint.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_default_expression.hpp"
#include "duckdb/planner/expression_binder/update_binder.hpp"
#include "duckdb/planner/expression_binder/where_binder.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/storage/data_table.hpp"

#include <absl/algorithm/container.h>

#include <algorithm>
#include <ranges>

namespace duckdb {

void Binder::ExpandStoredGeneratedExpression(unique_ptr<ParsedExpression> &expr, TableCatalogEntry &table) {
	if (expr->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		ParsedExpressionIterator::EnumerateChildren(
		    *expr, [&](unique_ptr<ParsedExpression> &child) { ExpandStoredGeneratedExpression(child, table); });
		return;
	}
	const auto &name = expr->Cast<ColumnRefExpression>().GetColumnName();
	// A reference to another generated column is inlined and expanded, so chains resolve here.
	if (table.ColumnExists(name) && table.GetColumn(name).Generated()) {
		expr = QualifyTableExpression(context, table,
		                              table.GetColumns().SharedGeneratedExpression(table.GetColumn(name), true));
		ExpandStoredGeneratedExpression(expr, table);
	}
}

static ColumnBinding ScanColumn(LogicalGet &get, column_t column) {
	auto &column_ids = get.GetColumnIds();
	for (idx_t i = 0; i < column_ids.size(); i++) {
		if (column_ids[i].GetPrimaryIndex() == column) {
			return ColumnBinding(get.table_index, ProjectionIndex(i));
		}
	}
	return ColumnBinding(get.table_index, get.AddColumnId(column));
}

void Binder::AssignStoredGeneratedColumns(TableIndex proj_index, TableCatalogEntry &table, LogicalGet &get,
                                          vector<PhysicalIndex> &columns,
                                          vector<unique_ptr<Expression>> &update_expressions,
                                          vector<unique_ptr<Expression>> &projection_expressions) {
	auto &all_columns = table.GetColumns();
	if (!all_columns.HasStoredGeneratedColumns()) {
		return;
	}
	logical_index_set_t changed;
	physical_index_map_t<idx_t> assigned;
	for (idx_t i = 0; i < columns.size(); i++) {
		changed.insert(all_columns.PhysicalToLogical(columns[i]));
		assigned.emplace(columns[i], i);
	}
	BindStoredGeneratedColumns(
	    table, changed,
	    [&](const ColumnDefinition &column) -> unique_ptr<Expression> {
		    auto entry = assigned.find(column.Physical());
		    if (entry != assigned.end()) {
			    return update_expressions[entry->second]->Copy();
		    }
		    return make_uniq<BoundColumnRefExpression>(column.Name(), column.Type(),
		                                               ScanColumn(get, column.Logical().index));
	    },
	    [&](const ColumnDefinition &column, unique_ptr<Expression> value) {
		    assigned.emplace(column.Physical(), columns.size());
		    columns.push_back(column.Physical());
		    auto expr_index = ColumnBinding::PushExpression(projection_expressions, std::move(value));
		    update_expressions.push_back(
		        make_uniq<BoundColumnRefExpression>(column.Type(), ColumnBinding(proj_index, expr_index)));
	    });
}

unique_ptr<LogicalProjection> Binder::StageProjection(unique_ptr<LogicalProjection> proj) {
	const auto output_index = proj->table_index;
	const auto output_count = proj->expressions.size();
	const auto is_output = [&](const BoundColumnRefExpression &colref) {
		return colref.Binding().table_index == output_index;
	};
	while (true) {
		auto &values = proj->expressions;
		bool complete = true;
		for (auto &value : values) {
			ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
			    value, [&](BoundColumnRefExpression &colref, unique_ptr<Expression> &child) {
				    if (!is_output(colref)) {
					    return;
				    }
				    auto &read = *values[colref.Binding().column_index];
				    if (read.IsFoldable() || (read.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
				                              !is_output(read.Cast<BoundColumnRefExpression>()))) {
					    child = read.Copy();
				    } else {
					    complete = false;
				    }
			    });
		}
		if (complete) {
			return proj;
		}
		const auto values_index = GenerateTableIndex();
		proj->table_index = values_index;
		column_binding_map_t<ProjectionIndex> passed;
		vector<unique_ptr<Expression>> output;
		output.reserve(output_count);
		for (idx_t i = 0; i < output_count; i++) {
			auto type = values[i]->GetReturnType();
			if (!ExpressionIterator::AnyExpression<BoundColumnRefExpression>(*values[i], is_output)) {
				output.push_back(make_uniq<BoundColumnRefExpression>(std::move(type),
				                                                     ColumnBinding(values_index, ProjectionIndex(i))));
				continue;
			}
			auto expression = std::move(values[i]);
			values[i] = make_uniq<BoundConstantExpression>(Value(std::move(type)));
			ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
			    expression, [&](BoundColumnRefExpression &colref, unique_ptr<Expression> &child) {
				    if (is_output(colref)) {
					    return;
				    }
				    auto entry = passed.find(colref.Binding());
				    if (entry == passed.end()) {
					    auto expr_index = ColumnBinding::PushExpression(values, colref.Copy());
					    entry = passed.emplace(colref.Binding(), expr_index).first;
				    }
				    child = colref.WithBinding(ColumnBinding(values_index, entry->second));
			    });
			output.push_back(std::move(expression));
		}
		auto result = make_uniq<LogicalProjection>(output_index, std::move(output));
		result->AddChild(std::move(proj));
		proj = std::move(result);
	}
}

void Binder::AddAssignedDefaults(const TableCatalogEntry &table, const UpdateSetInfo &set_info,
                                 logical_index_set_t &defaults) {
	for (idx_t i = 0; i < set_info.columns.size(); i++) {
		if (set_info.expressions[i]->GetExpressionType() == ExpressionType::VALUE_DEFAULT &&
		    table.ColumnExists(set_info.columns[i])) {
			defaults.insert(table.GetColumn(set_info.columns[i]).Logical());
		}
	}
}

void Binder::BindUpdateSet(TableIndex proj_index, unique_ptr<LogicalOperator> &root, UpdateSetInfo &set_info,
                           TableCatalogEntry &table, const RelationChecks &target, vector<PhysicalIndex> &columns,
                           const vector<unique_ptr<Expression>> &bound_defaults,
                           vector<unique_ptr<Expression>> &update_expressions,
                           vector<unique_ptr<Expression>> &projection_expressions, bool prioritize_table_when_binding) {
	D_ASSERT(set_info.columns.size() == set_info.expressions.size());

	Binder *expr_binder_ptr = this;
	shared_ptr<Binder> binder_with_search_path;

	if (prioritize_table_when_binding) {
		binder_with_search_path =
		    CreateBinderWithSearchPath(table.ParentCatalog().GetName(), table.ParentSchema(context).GetSchemaPath());
		expr_binder_ptr = binder_with_search_path.get();
	}

	const auto assigned = columns.size();
	for (idx_t i = 0; i < set_info.columns.size(); i++) {
		auto &colname = set_info.columns[i];
		auto &expr = set_info.expressions[i];
		if (!table.ColumnExists(colname)) {
			vector<string> column_names;
			for (auto &col : table.GetColumns().Physical()) {
				column_names.emplace_back(col.Name().GetIdentifierName());
			}
			auto candidates =
			    StringUtil::CandidatesErrorMessage(column_names, colname.GetIdentifierName(), "Did you mean");
			throw BinderException("Referenced update column %s not found in table!\n%s", colname.GetIdentifierName(),
			                      candidates);
		}
		auto &column = table.GetColumn(colname);
		if (column.Generated()) {
			throw BinderException("Cant update column %s because it is a generated column!", column.Name());
		}
		if (absl::c_contains(columns, column.Physical())) {
			throw BinderException("Multiple assignments to same column %s", colname);
		}
		columns.push_back(column.Physical());
		if (expr->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
			auto bound_default = bound_defaults[column.StorageOid()]->Copy();
			auto expr_index = ColumnBinding::PushExpression(projection_expressions, std::move(bound_default));
			update_expressions.push_back(
			    make_uniq<BoundColumnRefExpression>(column.Type(), ColumnBinding(proj_index, expr_index)));
		} else {
			UpdateBinder binder(*expr_binder_ptr, context);
			binder.target_type = table.GetExpectedTypeForInsert(column);
			auto bound_expr = binder.Bind(expr);
			if (root) {
				PlanSubqueries(bound_expr, root);
			}

			auto bound_type = bound_expr->GetReturnType();
			auto expr_index = ColumnBinding::PushExpression(projection_expressions, std::move(bound_expr));
			auto source_binding = ColumnBinding(proj_index, expr_index);

			update_expressions.push_back(table.GetDefaultExpressionForColumn(
			    context, bound_type, column.Type(), source_binding, *bound_defaults[column.StorageOid()]));
		}
	}
	auto &all_columns = table.GetColumns();
	RequireColumns(
	    table, target, AclMode::Update,
	    std::views::transform(std::span<const PhysicalIndex>(columns).subspan(assigned),
	                          [&](PhysicalIndex column) { return all_columns.GetColumn(column).Logical(); }));
}

// This creates a LogicalProjection and moves 'root' into it as a child
// unless there are no expressions to project, in which case it just returns 'root'
unique_ptr<LogicalOperator> Binder::BindUpdateSet(LogicalOperator &op, unique_ptr<LogicalOperator> root,
                                                  UpdateSetInfo &set_info, TableCatalogEntry &table,
                                                  const RelationChecks &target,
                                                  const vector<unique_ptr<Expression>> &bound_defaults,
                                                  vector<PhysicalIndex> &columns, bool prioritize_table_when_binding) {
	auto proj_index = GenerateTableIndex();

	vector<unique_ptr<Expression>> projection_expressions;
	BindUpdateSet(proj_index, root, set_info, table, target, columns, bound_defaults, op.expressions,
	              projection_expressions, prioritize_table_when_binding);
	if (op.type != LogicalOperatorType::LOGICAL_UPDATE && projection_expressions.empty()) {
		return root;
	}
	// now create the projection
	auto proj = make_uniq<LogicalProjection>(proj_index, std::move(projection_expressions));
	proj->AddChild(std::move(root));
	return unique_ptr_cast<LogicalProjection, LogicalOperator>(std::move(proj));
}

void Binder::BindRowIdColumns(TableCatalogEntry &table, LogicalGet &get, vector<unique_ptr<Expression>> &expressions) {
	auto row_id_columns = table.GetRowIdColumns();
	auto virtual_columns = table.GetVirtualColumns();
	for (auto &row_id_column : row_id_columns) {
		auto row_id_entry = virtual_columns.find(row_id_column);
		if (row_id_entry == virtual_columns.end()) {
			throw InternalException(
			    "BindRowIdColumns could not find the row id column in the virtual columns list of the table");
		}
		expressions.push_back(make_uniq<BoundColumnRefExpression>(row_id_entry->second.name, row_id_entry->second.type,
		                                                          ScanColumn(get, row_id_column)));
	}
}

void Binder::BindOldRowCapture(TableCatalogEntry &table, LogicalGet &get, LogicalProjection &proj,
                               LogicalUpdate &update) {
	// Append a reference to each physical column's scanned pre-update value, in table order, recording the
	// input-chunk index of each so the operator can locate the OLD image without assuming a contiguous layout.
	// rowid is appended afterwards, so it stays the last input column. A column that is SET to a constant is not
	// otherwise scanned, so we add it to the scan here.
	for (auto &column : table.GetColumns().Physical()) {
		update.old_row_columns.push_back(proj.expressions.size());
		proj.expressions.push_back(
		    make_uniq<BoundColumnRefExpression>(column.Type(), ScanColumn(get, column.Logical().index)));
	}
}

BoundStatement Binder::Bind(UpdateStatement &stmt) {
	return Bind(*stmt.node);
}

BoundStatement Binder::BindNode(UpdateQueryNode &node) {
	unique_ptr<LogicalOperator> root;

	// visit the table reference
	auto bound_table = BindTarget(*node.table, TableRefUse::DML_TARGET);
	if (bound_table.plan->type != LogicalOperatorType::LOGICAL_GET) {
		throw BinderException("Can only update base table");
	}
	auto &bound_table_get = bound_table.plan->Cast<LogicalGet>();
	auto table_ptr = bound_table_get.GetTable();
	if (!table_ptr) {
		throw BinderException("Can only update base table");
	}
	if (node.table->type == TableReferenceType::BASE_TABLE) {
		// A catalog may delegate the scan of its table to a storage table in
		// another catalog; the update targets the entry the name resolves to.
		auto &target_ref = node.table->Cast<BaseTableRef>();
		EntryLookupInfo table_lookup(CatalogType::TABLE_ENTRY, target_ref.GetQualifiedName());
		auto resolved = Catalog::GetEntry(context, table_lookup, OnEntryNotFound::RETURN_NULL);
		if (resolved && resolved->type == CatalogType::TABLE_ENTRY) {
			table_ptr = &resolved->Cast<TableCatalogEntry>();
		}
	}
	auto &table = *table_ptr;

	if (!node.prioritize_table_when_binding) {
		if (auto expanded = TryExpandTriggers(node, table, TriggerEventType::UPDATE_EVENT)) {
			return std::move(*expanded);
		}
	}
	const auto target = NewRelationChecks();
	optional_ptr<LogicalGet> get;
	if (node.from_table) {
		auto from_binder = Binder::CreateBinder(context, this);
		BoundJoinRef bound_crossproduct(JoinRefType::CROSS);
		bound_crossproduct.left = std::move(bound_table);
		bound_crossproduct.right = from_binder->Bind(*node.from_table);
		root = CreatePlan(bound_crossproduct);
		get = &root->children[0]->Cast<LogicalGet>();
		bind_context.AddContext(std::move(from_binder->bind_context));
	} else {
		root = std::move(bound_table.plan);
		get = &root->Cast<LogicalGet>();
	}

	GetStatementProperties().RegisterDBModify(table.GetStorageCatalog(context), context,
	                                          DatabaseModificationType::UPDATE_DATA);
	auto update = make_uniq<LogicalUpdate>(table);

	// Trigger expansion flags its generated base UPDATE for OLD capture via scoped binder state (keyed by node
	// identity), so the parsed AST carries no trigger-internal state.
	auto trigger_base = global_binder_state->trigger_bases.find(node);
	bool capture_old_rows = trigger_base != global_binder_state->trigger_bases.end() && !trigger_base->second.empty();

	// set return_chunk boolean early because it needs uses update_is_del_and_insert logic
	if (!node.returning_list.empty() || capture_old_rows) {
		update->return_chunk = true;
	}
	update->capture_old_rows = capture_old_rows;
	// bind the default values
	logical_index_set_t assigned_defaults;
	AddAssignedDefaults(table, *node.set_info, assigned_defaults);
	BindDefaultValues(table, update->bound_defaults,
	                  [&](const ColumnDefinition &column) { return assigned_defaults.count(column.Logical()) != 0; });
	update->bound_constraints = BindConstraints(table);

	// project any additional columns required for the condition/expressions
	if (node.set_info->condition) {
		WhereBinder binder(*this, context);
		auto condition = binder.Bind(node.set_info->condition);

		PlanSubqueries(condition, root);
		auto filter = make_uniq<LogicalFilter>(std::move(condition));
		filter->AddChild(std::move(root));
		root = std::move(filter);
	}

	D_ASSERT(node.set_info);
	D_ASSERT(node.set_info->columns.size() == node.set_info->expressions.size());

	auto proj_tmp = BindUpdateSet(*update, std::move(root), *node.set_info, table, target, update->bound_defaults,
	                              update->columns, node.prioritize_table_when_binding);
	D_ASSERT(proj_tmp->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto proj = unique_ptr_cast<LogicalOperator, LogicalProjection>(std::move(proj_tmp));
	AssignStoredGeneratedColumns(proj->table_index, table, *get, update->columns, update->expressions,
	                             proj->expressions);
	RequireIndexCalls(table, target, update->columns);

	// bind any extra columns necessary for CHECK constraints or indexes;
	// storage-derived decisions (index updates force delete+insert) come
	// from the scan-bound table when the catalog delegates storage
	auto storage_table = get->GetTable();
	if (storage_table && storage_table.get() != &table) {
		storage_table->BindUpdateConstraints(*this, *get, *proj, *update, context);
	} else {
		table.BindUpdateConstraints(*this, *get, *proj, *update, context);
	}

	// capture the pre-update (OLD) row image before rowid so rowid stays the final input column
	if (update->capture_old_rows) {
		BindOldRowCapture(table, *get, *proj, *update);
	}

	// finally bind the row id column and add them to the projection list
	BindRowIdColumns(table, *get, proj->expressions);

	// set the projection as child of the update node and finalize the result
	update->AddChild(StageProjection(std::move(proj)));

	auto update_table_index = GenerateTableIndex();
	update->table_index = update_table_index;
	if (!node.returning_list.empty()) {
		bool capture_old = update->capture_old_rows;
		unique_ptr<LogicalOperator> update_as_logicaloperator = std::move(update);

		auto returning_result = BindReturning(node, std::move(node.returning_list), table, target, node.table->alias,
		                                      update_table_index, std::move(update_as_logicaloperator));
		if (capture_old) {
			// Expose the captured OLD physical columns as extra output columns of the base CTE, under the reserved
			// names computed once by trigger expansion (threaded via binder state), so the trigger's OLD transition
			// alias can rename them. Public RETURNING (bound above) references only the NEW image, so its semantics
			// are unchanged.
			auto &old_capture_names = global_binder_state->trigger_bases.at(node);
			auto &proj = returning_result.plan->Cast<LogicalProjection>();
			auto new_column_count = table.GetTypes().size();
			idx_t physical_index = 0;
			for (auto &column : table.GetColumns().Physical()) {
				auto &name = old_capture_names[physical_index];
				proj.expressions.push_back(make_uniq<BoundColumnRefExpression>(
				    name, column.Type(),
				    ColumnBinding(update_table_index, ProjectionIndex(new_column_count + physical_index))));
				returning_result.names.push_back(name);
				returning_result.types.push_back(column.Type());
				physical_index++;
			}
		}
		return returning_result;
	}

	BoundStatement result;
	result.names = {"Count"};
	result.types = {LogicalType::BIGINT};
	result.plan = std::move(update);

	auto &properties = GetStatementProperties();
	if (!IsInsideSubquery()) {
		properties.return_type = StatementReturnType::CHANGED_ROWS;
	}
	return result;
}

} // namespace duckdb
