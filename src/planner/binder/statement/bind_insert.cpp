#include "duckdb/catalog/catalog.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder/insert_binder.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression_binder/index_binder.hpp"
#include "duckdb/planner/expression_binder/where_binder.hpp"
#include "duckdb/planner/expression_binder/update_binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/planner/expression/bound_default_expression.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar/struct_functions.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/bound_ref_wrapper.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"

#include <absl/algorithm/container.h>

#include <ranges>

namespace duckdb {

void Binder::CheckInsertColumnCountMismatch(idx_t expected_columns, idx_t result_columns, bool columns_provided,
                                            const Identifier &tname) {
	if (result_columns != expected_columns) {
		string msg = StringUtil::Format(!columns_provided ? "table %s has %lld columns but %lld values were supplied"
		                                                  : "Column name/value mismatch for insert on %s: "
		                                                    "expected %lld columns but %lld values were supplied",
		                                tname, expected_columns, result_columns);
		throw BinderException(msg);
	}
}

void Binder::ExpandDefaultInValuesList(InsertQueryNode &node, TableCatalogEntry &table,
                                       optional_ptr<ExpressionListRef> values_list,
                                       const vector<LogicalIndex> &named_column_map) {
	if (!values_list) {
		return;
	}
	idx_t expected_columns = node.columns.empty() ? table.GetColumns().PhysicalColumnCount() : node.columns.size();

	// special case: check if we are inserting from a VALUES statement
	auto &expr_list = values_list->Cast<ExpressionListRef>();
	expr_list.expected_types.resize(expected_columns);
	expr_list.expected_names.resize(expected_columns);
	expr_list.case_sensitive_names = table.GetColumns().IsCaseSensitive();

	D_ASSERT(!expr_list.values.empty());
	CheckInsertColumnCountMismatch(expected_columns, expr_list.values[0].size(), !node.columns.empty(), table.name);

	// VALUES list!
	for (idx_t col_idx = 0; col_idx < expected_columns; col_idx++) {
		D_ASSERT(named_column_map.size() >= col_idx);
		auto &table_col_idx = named_column_map[col_idx];

		// set the expected types as the types for the INSERT statement
		auto &column = table.GetColumn(table_col_idx);
		expr_list.expected_types[col_idx] = table.GetExpectedTypeForInsert(column);
		expr_list.expected_names[col_idx] = column.Name();

		// A generated column only accepts DEFAULT (its value is computed, not stored); anything else is an error,
		// matching PostgreSQL. Otherwise, replace any DEFAULT with the column's default expression.
		unique_ptr<ParsedExpression> default_value;
		for (idx_t list_idx = 0; list_idx < expr_list.values.size(); list_idx++) {
			auto &value = expr_list.values[list_idx][col_idx];
			if (value->GetExpressionType() != ExpressionType::VALUE_DEFAULT) {
				if (column.Generated()) {
					throw BinderException("Cannot insert a non-DEFAULT value into generated column \"%s\"",
					                      column.Name().GetIdentifierName());
				}
				continue;
			}
			if (!default_value) {
				default_value = QualifiedDefaultValue(context, table, column);
			}
			value = default_value->Copy();
		}
	}
}

bool Binder::BindStoredGeneratedColumns(
    TableCatalogEntry &table, optional_ptr<const logical_index_set_t> changed,
    absl::FunctionRef<unique_ptr<Expression>(const ColumnDefinition &)> read,
    absl::FunctionRef<void(const ColumnDefinition &, unique_ptr<Expression>)> assign) {
	auto &columns = table.GetColumns();
	if (!columns.HasStoredGeneratedColumns()) {
		return false;
	}
	auto generated = columns.GeneratedColumns(changed);
	std::erase_if(generated, [&](LogicalIndex index) {
		return columns.GetColumn(index).Category() != TableColumnType::GENERATED_STORED;
	});
	if (generated.empty()) {
		return false;
	}
	vector<Identifier> names;
	names.reserve(columns.LogicalColumnCount());
	for (auto &col : columns.Logical()) {
		names.push_back(col.Name());
	}
	vector<ColumnIndex> read_columns;
	const auto column_index = GenerateTableIndex();
	auto generated_binder = CreateTableBinder(context, table.ParentSchema(context), this);
	generated_binder->BindStoredDefinition();
	generated_binder->bind_context.AddBaseTable(column_index, table.name, names, columns.GetColumnTypes(), read_columns,
	                                            table, false);
	ExpressionBinder generated_expr_binder(*generated_binder, context);
	for (auto index : generated) {
		auto &col = columns.GetColumn(index);
		auto generated_expr = QualifiedGeneratedExpression(context, table, col);
		auto bound = generated_expr_binder.Bind(generated_expr);
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    bound, [&](BoundColumnRefExpression &colref, unique_ptr<Expression> &child) {
			    if (colref.Binding().table_index == column_index) {
				    auto &read_column = read_columns[colref.Binding().column_index];
				    child = read(columns.GetColumn(LogicalIndex(read_column.GetPrimaryIndex())));
			    }
		    });
		assign(col, BoundCastExpression::AddCastToType(*this, std::move(bound), col.Type()));
	}
	return true;
}

void Binder::ComputeStoredGeneratedColumns(TableCatalogEntry &table, TableIndex values_index,
                                           vector<unique_ptr<Expression>> &values) {
	BindStoredGeneratedColumns(
	    table, nullptr,
	    [&](const ColumnDefinition &column) -> unique_ptr<Expression> {
		    const auto position = column.StorageOid();
		    return make_uniq<BoundColumnRefExpression>(values[position]->GetReturnType(),
		                                               ColumnBinding(values_index, ProjectionIndex(position)));
	    },
	    [&](const ColumnDefinition &column, unique_ptr<Expression> value) {
		    values[column.StorageOid()] = std::move(value);
	    });
}

unique_ptr<LogicalOperator> Binder::ResolveInputProjection(LogicalInsert &insert,
                                                           const IndexVector<idx_t, PhysicalIndex> &column_index_map,
                                                           unique_ptr<LogicalOperator> root,
                                                           const vector<LogicalType> &source_types) {
	auto &table = insert.table;
	auto source_bindings = root->GetColumnBindings();

	// Compute one non-generated physical column: the user value (reordered from the source) or, when unmapped,
	// its DEFAULT expression. Both are logical-safe (column refs / constants).
	auto bind_base_column = [&](const ColumnDefinition &col) -> unique_ptr<Expression> {
		auto storage_idx = col.StorageOid();
		auto mapped_index = column_index_map.empty() ? storage_idx : column_index_map[col.Physical()];
		if (mapped_index == DConstants::INVALID_INDEX) {
			return std::move(insert.bound_defaults[storage_idx]);
		}
		auto &original_type = source_types[mapped_index];
		auto source_binding = source_bindings[mapped_index];
		auto expression = table.GetDefaultExpressionForColumn(context, original_type, col.Type(), source_binding,
		                                                      *insert.bound_defaults[storage_idx]);
		if (!expression->HasQueryLocation() && root->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			expression->SetQueryLocation(root->expressions[mapped_index]->GetQueryLocation());
		}
		return expression;
	};

	// Fill each non-generated physical column's value; stored generated columns are computed from those.
	const auto projection_index = GenerateTableIndex();
	vector<unique_ptr<Expression>> select_list(table.GetColumns().PhysicalColumnCount());
	idx_t idx = 0;
	for (auto &col : table.GetColumns().Physical()) {
		if (col.Category() != TableColumnType::GENERATED_STORED) {
			select_list[idx] = bind_base_column(col);
		}
		idx++;
	}
	ComputeStoredGeneratedColumns(table, projection_index, select_list);

	bool can_inline_projection = root->type == LogicalOperatorType::LOGICAL_PROJECTION;
	if (can_inline_projection) {
		for (auto &expression : root->expressions) {
			if (expression->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
				can_inline_projection = false;
				break;
			}
		}
	}
	if (can_inline_projection) {
		auto &child_projection = root->Cast<LogicalProjection>();
		for (auto &expression : select_list) {
			ExpressionIterator::EnumerateExpression(expression, [&](unique_ptr<Expression> &child) {
				if (child->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
					return;
				}
				auto &column_ref = child->Cast<BoundColumnRefExpression>();
				if (column_ref.Binding().table_index != child_projection.table_index) {
					return;
				}
				child = child_projection.expressions[column_ref.Binding().column_index]->Copy();
			});
		}
		root = std::move(child_projection.children[0]);
	}

	auto projection = make_uniq<LogicalProjection>(projection_index, std::move(select_list));
	projection->AddChild(std::move(root));
	if (!table.GetColumns().HasStoredGeneratedColumns()) {
		return std::move(projection);
	}
	return StageProjection(std::move(projection));
}

void DoUpdateSetQualify(unique_ptr<ParsedExpression> &expr, const string &table_name,
                        vector<identifier_set_t> &lambda_params);

void DoUpdateSetQualifyInLambda(FunctionExpression &function, const string &table_name,
                                vector<identifier_set_t> &lambda_params) {
	for (auto &child : function.GetArgumentsMutable()) {
		if (child.GetExpression().GetExpressionClass() != ExpressionClass::LAMBDA) {
			DoUpdateSetQualify(child.GetExpressionMutable(), table_name, lambda_params);
			continue;
		}

		// Special-handling for LHS lambda parameters.
		// We do not qualify them, and we add them to the lambda_params vector.
		auto &lambda_expr = child.GetExpressionMutable()->Cast<LambdaExpression>();
		string error_message;
		auto column_ref_expressions = lambda_expr.ExtractColumnRefExpressions(error_message);

		if (!error_message.empty()) {
			// Possibly a JSON function, qualify both LHS and RHS.
			ParsedExpressionIterator::EnumerateChildren(
			    *lambda_expr.LeftMutable(),
			    [&](unique_ptr<ParsedExpression> &child) { DoUpdateSetQualify(child, table_name, lambda_params); });
			ParsedExpressionIterator::EnumerateChildren(
			    *lambda_expr.RightMutable(),
			    [&](unique_ptr<ParsedExpression> &child) { DoUpdateSetQualify(child, table_name, lambda_params); });
			continue;
		}

		// Push the lambda parameter names of this level.
		lambda_params.emplace_back();
		for (const auto &column_ref_expr : column_ref_expressions) {
			const auto &column_ref = column_ref_expr.get().Cast<ColumnRefExpression>();
			lambda_params.back().emplace(column_ref.GetName());
		}

		// Only qualify in the RHS of the expression.
		ParsedExpressionIterator::EnumerateChildren(
		    *lambda_expr.RightMutable(),
		    [&](unique_ptr<ParsedExpression> &child) { DoUpdateSetQualify(child, table_name, lambda_params); });

		lambda_params.pop_back();
	}
}

void DoUpdateSetQualify(unique_ptr<ParsedExpression> &expr, const string &table_name,
                        vector<identifier_set_t> &lambda_params) {
	// We avoid ambiguity with EXCLUDED columns by qualifying all column references.
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr->Cast<ColumnRefExpression>();
		if (col_ref.IsQualified()) {
			return;
		}

		// Don't qualify lambda parameters.
		if (LambdaExpression::IsLambdaParameter(lambda_params, col_ref.GetColumnName())) {
			return;
		}

		// Qualify the column reference.
		expr = make_uniq<ColumnRefExpression>(col_ref.GetColumnName(), Identifier(table_name));
		return;
	}
	case ExpressionClass::FUNCTION: {
		// Special-handling for lambdas, which are inside function expressions.
		auto &function = expr->Cast<FunctionExpression>();
		if (function.IsLambdaFunction()) {
			return DoUpdateSetQualifyInLambda(function, table_name, lambda_params);
		}
		break;
	}
	case ExpressionClass::SUBQUERY: {
		throw BinderException("DO UPDATE SET clause cannot contain a subquery");
	}
	default:
		break;
	}

	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { DoUpdateSetQualify(child, table_name, lambda_params); });
}

void Binder::BindInsertColumnList(TableCatalogEntry &table, vector<Identifier> &columns, bool default_values,
                                  vector<LogicalIndex> &named_column_map, vector<LogicalType> &expected_types,
                                  IndexVector<idx_t, PhysicalIndex> &column_index_map) {
	if (!columns.empty() || default_values) {
		// insertion statement specifies column list

		// create a mapping of (list index) -> (column index)
		const auto case_sensitive = table.GetColumns().IsCaseSensitive();
		identifier_map_t<idx_t> column_name_map(0, IdentifierHashFunction(case_sensitive),
		                                        IdentifierEquality(case_sensitive));
		for (idx_t i = 0; i < columns.size(); i++) {
			auto entry = column_name_map.insert(make_pair(columns[i], i));
			if (!entry.second) {
				throw BinderException("Duplicate column name %s in INSERT", columns[i]);
			}
			auto column_index = table.GetColumnIndex(columns[i]);
			if (column_index.index == COLUMN_IDENTIFIER_ROW_ID) {
				throw BinderException("Cannot explicitly insert values into rowid column");
			}
			auto &col = table.GetColumn(column_index);
			// A generated column may be named (PostgreSQL allows it, but only with
			// DEFAULT). The VALUES binder enforces DEFAULT-only, and an INSERT ...
			// SELECT that names a generated column is rejected by the caller. The
			// value is then computed by the defaults/generated projection.
			expected_types.push_back(col.Type());
			named_column_map.push_back(column_index);
		}
		for (auto &col : table.GetColumns().Physical()) {
			auto entry = column_name_map.find(col.Name());
			if (entry == column_name_map.end()) {
				// column not specified, set index to DConstants::INVALID_INDEX
				column_index_map.push_back(DConstants::INVALID_INDEX);
			} else {
				// column was specified, set to the index
				column_index_map.push_back(entry->second);
			}
		}
	} else {
		// insert by position and no columns specified - insertion into all columns of the table
		// intentionally don't populate 'column_index_map' as an indication of this
		for (auto &col : table.GetColumns().Physical()) {
			named_column_map.push_back(col.Logical());
			expected_types.push_back(col.Type());
		}
	}
}

static void CheckSelectTargets(const InsertQueryNode &node, optional_ptr<ExpressionListRef> values_list,
                               const TableCatalogEntry &table, const vector<LogicalIndex> &named_column_map) {
	// An INSERT ... SELECT supplies a value for every targeted column, so naming a
	// generated column there is not allowed -- a generated column only accepts
	// DEFAULT (handled by the VALUES binder). Matches PostgreSQL. A VALUES insert
	// is also carried on select_statement, so exclude it via values_list.
	if (!node.select_statement || values_list) {
		return;
	}
	for (auto &col_idx : named_column_map) {
		auto &col = table.GetColumn(col_idx);
		if (col.Generated()) {
			throw BinderException("Cannot insert into a generated column \"%s\"", col.Name().GetIdentifierName());
		}
	}
}

static constexpr const char *EXCLUDED = "excluded";

struct ConflictArbiter {
	unordered_set<column_t> columns;
	optional_ptr<const IndexCatalogEntry> index;
	bool deferred = false;
};

static unordered_map<idx_t, optional_ptr<IndexCatalogEntry>>
FindIndexDefinitions(ClientContext &context, const TableCatalogEntry &table, const TableStorageInfo &storage_info) {
	unordered_map<idx_t, optional_ptr<IndexCatalogEntry>> definitions;
	for (auto &index : storage_info.index_info) {
		if (index.is_unique && index.index_oid != DConstants::INVALID_INDEX) {
			definitions.emplace(index.index_oid, nullptr);
		}
	}
	if (definitions.empty()) {
		return definitions;
	}
	for (auto &constraint : table.GetConstraints()) {
		if (constraint->type == ConstraintType::UNIQUE) {
			definitions.erase(constraint->GetBackingIndexOid());
		}
	}
	if (definitions.empty()) {
		return definitions;
	}
	auto &schema = table.ParentSchema(context);
	auto transaction = schema.GetCatalogTransaction(context);
	for (auto &index : storage_info.index_info) {
		auto definition = definitions.find(index.index_oid);
		if (definition != definitions.end()) {
			definition->second = IndexCatalogEntry::Find(schema, transaction, index.index_name, index.index_oid);
		}
	}
	return definitions;
}

static ConflictArbiter DescribeArbiter(const IndexCatalogEntry &index, const TableCatalogEntry &table) {
	ConflictArbiter result;
	if (index.where_clause) {
		result.index = &index;
	}
	const BindingAlias table_alias(table);
	for (auto &key : index.parsed_expressions) {
		if (key->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			auto &colref = key->Cast<ColumnRefExpression>();
			auto &names = colref.ColumnNames();
			const auto name_index = IndexCatalogEntry::GetColumnNameIndex(colref, table, table_alias);
			auto &column = table.GetColumn(names[name_index]);
			if (name_index + 1 == names.size() && column.Category() != TableColumnType::GENERATED_VIRTUAL) {
				result.columns.insert(column.Physical().index);
				continue;
			}
		}
		result.columns.clear();
		result.index = &index;
		break;
	}
	return result;
}

static vector<ConflictArbiter> GetUniqueIndexes(ClientContext &context, TableCatalogEntry &table) {
	auto storage_info = table.GetStorageInfo(context);
	const auto definitions = FindIndexDefinitions(context, table, storage_info);
	vector<ConflictArbiter> result;
	for (auto &index : storage_info.index_info) {
		if (!index.is_unique) {
			continue;
		}
		ConflictArbiter arbiter;
		auto definition = definitions.find(index.index_oid);
		if (definition == definitions.end()) {
			arbiter.columns = std::move(index.column_set);
		} else if (definition->second) {
			arbiter = DescribeArbiter(*definition->second, table);
		}
		if (arbiter.columns.empty() && !arbiter.index) {
			continue;
		}
		arbiter.deferred = index.check_mode == ConstraintCheckMode::DEFERRED;
		result.push_back(std::move(arbiter));
	}
	return result;
}

static unique_ptr<ParsedExpression> ReadFromRelation(const ParsedExpression &expression, const TableCatalogEntry &table,
                                                     const Identifier &relation) {
	auto result = expression.Copy();
	const BindingAlias table_alias(table);
	ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(*result, [&](ColumnRefExpression &colref) {
		vector<Identifier> names {relation};
		for (auto i = IndexCatalogEntry::GetColumnNameIndex(colref, table, table_alias);
		     i < colref.ColumnNames().size(); i++) {
			names.push_back(colref.ColumnNames()[i]);
		}
		colref.ColumnNamesMutable() = std::move(names);
	});
	return result;
}

static const Identifier &GetTargetName(const InsertQueryNode &node, const TableCatalogEntry &table) {
	return node.table_ref->alias.empty() ? table.name : node.table_ref->alias;
}

static void RemoveUnmatchedPartialIndexes(Binder &binder, InsertQueryNode &node, TableCatalogEntry &table,
                                          const RelationChecks &target, vector<ConflictArbiter> &indexes) {
	auto &condition = node.on_conflict_info->condition;
	if (!condition) {
		std::erase_if(indexes, [](const ConflictArbiter &index) { return static_cast<bool>(index.index); });
		return;
	}
	auto &target_name = GetTargetName(node, table);
	ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(*condition, [&](const ColumnRefExpression &colref) {
		if (colref.IsQualified() && colref.ColumnNames()[0] == EXCLUDED && target_name != EXCLUDED) {
			throw BinderException("\"excluded\" in an ON CONFLICT WHERE clause is only supported in DO UPDATE SET ... "
			                      "WHERE ...\nThe WHERE clause after the conflict columns is the predicate of a "
			                      "partial index.");
		}
	});

	auto &columns = table.GetColumns();
	vector<ColumnIndex> read_columns;
	auto table_binder = Binder::CreateBinder(binder.context, &binder);
	auto &binding = table_binder->bind_context.AddBaseTable(binder.GenerateTableIndex(), node.table_ref->alias,
	                                                        StringsToIdentifiers(columns.GetColumnNames()),
	                                                        columns.GetColumnTypes(), read_columns, table, false);
	IndexBinder predicate_binder(*table_binder, binder.context);
	predicate_binder.target_type = LogicalType::BOOLEAN;
	const auto bind_conjuncts = [&](unique_ptr<ParsedExpression> &predicate) {
		vector<unique_ptr<Expression>> conjuncts;
		conjuncts.push_back(predicate_binder.Bind(predicate));
		LogicalFilter::SplitPredicates(conjuncts);
		return conjuncts;
	};
	binding.checks = binder.ReadChecks(table, target);
	const auto given = bind_conjuncts(condition);
	binding.checks = {};
	table_binder->BindStoredDefinition();
	std::erase_if(indexes, [&](const ConflictArbiter &index) {
		if (!index.index) {
			return false;
		}
		auto predicate = ReadFromRelation(*index.index->where_clause, table, target_name);
		return absl::c_any_of(bind_conjuncts(predicate), [&](const unique_ptr<Expression> &required) {
			return absl::c_none_of(given,
			                       [&](const unique_ptr<Expression> &conjunct) { return conjunct->Equals(*required); });
		});
	});
}

static vector<ConflictArbiter> GetConflictArbiters(Binder &binder, InsertQueryNode &node, TableCatalogEntry &table,
                                                   const RelationChecks &checks) {
	auto &on_conflict_info = *node.on_conflict_info;
	auto indexes = GetUniqueIndexes(binder.context, table);
	const auto is_deferred = [](const ConflictArbiter &index) {
		return index.deferred;
	};
	if (on_conflict_info.indexed_columns.empty()) {
		if (absl::c_any_of(indexes, is_deferred)) {
			// Without a conflict target, every constraint is a conflict target.
			throw BinderException("DEFERRED PRIMARY KEY or UNIQUE constraints cannot be ON CONFLICT targets, "
			                      "specify the ON CONFLICT columns of a constraint that is not DEFERRED");
		}
		const auto do_nothing = on_conflict_info.action_type == OnConflictAction::NOTHING;
		if (indexes.empty() && !(do_nothing && table.catalog.SupportsInsertOnConflict())) {
			throw BinderException("There are no UNIQUE/PRIMARY KEY constraints that refer to this table, specify ON "
			                      "CONFLICT columns manually");
		}
		if (indexes.size() > 1 && !do_nothing) {
			// When no conflict target is provided, and the action type is UPDATE,
			// we only allow the operation when only a single Index exists
			throw BinderException("Conflict target has to be provided for a DO UPDATE operation when the table has "
			                      "multiple UNIQUE/PRIMARY KEY constraints");
		}
		return indexes;
	}

	unordered_set<column_t> target;
	for (auto name : on_conflict_info.indexed_columns) {
		const auto column_index = table.GetColumnIndex(name);
		if (column_index.index == COLUMN_IDENTIFIER_ROW_ID) {
			throw BinderException("Cannot specify ROWID as ON CONFLICT target");
		}
		auto &column = table.GetColumn(column_index);
		if (column.Category() == TableColumnType::GENERATED_VIRTUAL) {
			throw BinderException("Cannot specify a virtual generated column as ON CONFLICT target");
		}
		target.insert(column.Physical().index);
	}
	std::erase_if(indexes, [&](const ConflictArbiter &index) { return index.columns != target; });
	const auto deferred_index_matches = std::erase_if(indexes, is_deferred) > 0;
	RemoveUnmatchedPartialIndexes(binder, node, table, checks, indexes);

	auto full_index = absl::c_find_if(indexes, [](const ConflictArbiter &index) { return !index.index; });
	if (full_index != indexes.end()) {
		return {std::move(*full_index)};
	}
	if (!indexes.empty()) {
		return indexes;
	}
	if (deferred_index_matches) {
		throw BinderException("DEFERRED PRIMARY KEY or UNIQUE constraints cannot be ON CONFLICT targets");
	}
	throw BinderException("The specified columns as conflict target are not referenced by a UNIQUE/PRIMARY KEY "
	                      "CONSTRAINT or INDEX");
}

struct ReplacedColumns {
	vector<PhysicalIndex> columns;
	bool whole_row = true;
	bool generated = false;
};

static ReplacedColumns GetReplacedColumns(TableCatalogEntry &table, const vector<Identifier> &listed,
                                          const unordered_set<column_t> &key) {
	unordered_set<column_t> named;
	for (auto &name : listed) {
		if (!table.ColumnExists(name)) {
			continue;
		}
		auto &column = table.GetColumn(name);
		if (!column.Generated()) {
			named.insert(column.Physical().index);
		}
	}
	ReplacedColumns result;
	for (auto &column : table.GetColumns().Physical()) {
		const auto index = column.Physical().index;
		if (key.count(index)) {
			continue;
		}
		result.generated = result.generated || column.Generated();
		if (listed.empty() || column.Generated() || named.count(index)) {
			result.columns.push_back(column.Physical());
		} else {
			result.whole_row = false;
		}
	}
	return result;
}

static bool ReadsOnly(const ParsedExpression &expr, TableCatalogEntry &table, const unordered_set<column_t> &columns) {
	const auto everything = columns.size() == table.GetColumns().PhysicalColumnCount();
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::STAR:
	case ExpressionClass::SUBQUERY:
		return everything;
	case ExpressionClass::COLUMN_REF: {
		auto &name = expr.Cast<ColumnRefExpression>().GetColumnName();
		if (!table.ColumnExists(name)) {
			return false;
		}
		auto &column = table.GetColumn(name);
		return column.Category() == TableColumnType::GENERATED_VIRTUAL ? everything
		                                                               : columns.count(column.Physical().index) != 0;
	}
	default:
		break;
	}
	bool only = true;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { only = only && ReadsOnly(child, table, columns); });
	return only;
}

static bool ArbitratesInserts(ClientContext &context, const InsertQueryNode &node,
                              const vector<ConflictArbiter> &arbiters, LogicalInsert &insert) {
	auto &table = insert.table;
	auto &on_conflict_info = *node.on_conflict_info;
	if (!table.catalog.SupportsInsertOnConflict() || on_conflict_info.action_type == OnConflictAction::UPDATE) {
		return false;
	}
	if (on_conflict_info.action_type == OnConflictAction::NOTHING) {
		insert.action_type = OnConflictAction::NOTHING;
		if (!on_conflict_info.indexed_columns.empty()) {
			insert.on_conflict_filter = arbiters[0].columns;
		}
		return true;
	}
	auto &key = arbiters[0].columns;
	auto replaced = GetReplacedColumns(table, node.columns, key);
	const auto [in_place, exact_key] = table.catalog.GetConflictReplace(context, table, key, replaced.columns);
	unordered_set<column_t> stored;
	for (auto &column : replaced.columns) {
		stored.insert(column.index);
	}
	if (exact_key) {
		stored.insert(key.begin(), key.end());
	}
	if ((!replaced.whole_row && replaced.generated) || !(in_place || (replaced.whole_row && exact_key)) ||
	    !absl::c_all_of(node.returning_list,
	                    [&](const unique_ptr<ParsedExpression> &expr) { return ReadsOnly(*expr, table, stored); })) {
		return false;
	}
	insert.action_type = OnConflictAction::REPLACE;
	insert.on_conflict_filter = key;
	insert.set_columns = std::move(replaced.columns);
	insert.replace_in_place = in_place;
	return true;
}

static unique_ptr<ParsedExpression> CombineConditions(ExpressionType type,
                                                      vector<unique_ptr<ParsedExpression>> conditions) {
	if (conditions.size() == 1) {
		return std::move(conditions[0]);
	}
	return make_uniq<ConjunctionExpression>(type, std::move(conditions));
}

static vector<unique_ptr<ParsedExpression>> GetConflictKey(const ConflictArbiter &arbiter,
                                                           const TableCatalogEntry &table, const Identifier &relation) {
	vector<unique_ptr<ParsedExpression>> result;
	if (arbiter.columns.empty()) {
		for (auto &key : arbiter.index->parsed_expressions) {
			result.push_back(ReadFromRelation(*key, table, relation));
		}
		return result;
	}
	for (auto &column : table.GetColumns().Physical()) {
		if (arbiter.columns.count(column.Physical().index)) {
			result.push_back(make_uniq<ColumnRefExpression>(column.Name(), relation));
		}
	}
	return result;
}

static unique_ptr<ParsedExpression> GetConflictCondition(const ConflictArbiter &arbiter, const TableCatalogEntry &table,
                                                         const Identifier &table_name) {
	auto stored_key = GetConflictKey(arbiter, table, table_name);
	auto inserted_key = GetConflictKey(arbiter, table, EXCLUDED);
	vector<unique_ptr<ParsedExpression>> conditions;
	for (idx_t i = 0; i < stored_key.size(); i++) {
		conditions.push_back(make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, std::move(stored_key[i]),
		                                                     std::move(inserted_key[i])));
	}
	if (arbiter.index && arbiter.index->where_clause) {
		conditions.push_back(ReadFromRelation(*arbiter.index->where_clause, table, table_name));
		conditions.push_back(ReadFromRelation(*arbiter.index->where_clause, table, EXCLUDED));
	}
	return CombineConditions(ExpressionType::CONJUNCTION_AND, std::move(conditions));
}

static bool IsNotNullColumn(const TableCatalogEntry &table, LogicalIndex column_index) {
	for (auto &constraint : table.GetConstraints()) {
		if (constraint->type == ConstraintType::NOT_NULL &&
		    constraint->Cast<NotNullConstraint>().index == column_index) {
			return true;
		}
	}
	return false;
}

static vector<unique_ptr<ParsedExpression>> GetDistinctKey(const ConflictArbiter &arbiter,
                                                           const TableCatalogEntry &table) {
	auto result = GetConflictKey(arbiter, table, EXCLUDED);
	vector<unique_ptr<ParsedExpression>> conflicts;
	if (arbiter.columns.empty()) {
		for (auto &key : result) {
			conflicts.push_back(make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, key->Copy()));
		}
	}
	for (auto &column : table.GetColumns().Physical()) {
		if (arbiter.columns.count(column.Physical().index) && !IsNotNullColumn(table, column.Logical())) {
			conflicts.push_back(make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL,
			                                                  make_uniq<ColumnRefExpression>(column.Name(), EXCLUDED)));
		}
	}
	if (arbiter.index && arbiter.index->where_clause) {
		conflicts.push_back(ReadFromRelation(*arbiter.index->where_clause, table, EXCLUDED));
	}
	if (conflicts.empty()) {
		return result;
	}
	// rows with a NULL key column never conflict (NULLs are distinct in unique indexes), like rows outside a partial
	// index - make them distinct
	auto unique_key = make_uniq<CaseExpression>();
	CaseCheck can_conflict;
	can_conflict.when_expr = CombineConditions(ExpressionType::CONJUNCTION_AND, std::move(conflicts));
	can_conflict.then_expr = ConstantExpression::FromValue(Value());
	unique_key->CaseChecksMutable().push_back(std::move(can_conflict));
	unique_key->ElseMutable() = FunctionExpression::Builtin("uuid", vector<unique_ptr<ParsedExpression>>());
	result.push_back(std::move(unique_key));
	return result;
}

static unique_ptr<UpdateSetInfo> CreateSetInfoForReplace(const InsertQueryNode &insert, const TableCatalogEntry &table,
                                                         const ConflictArbiter &arbiter) {
	auto set_info = make_uniq<UpdateSetInfo>();
	const auto replace_column = [&](const ColumnDefinition &column) {
		// REPLACE is rewritten to UPDATE. Conflict-key columns are used to match existing rows and
		// should not be part of the SET list.
		if (column.Generated() || arbiter.columns.count(column.Physical().index)) {
			return;
		}
		set_info->columns.push_back(column.Name());
		set_info->expressions.push_back(make_uniq<ColumnRefExpression>(column.Name(), EXCLUDED));
	};
	if (insert.columns.empty()) {
		for (auto &column : table.GetColumns().Physical()) {
			replace_column(column);
		}
	} else {
		// a list of columns was explicitly supplied, only update those
		for (auto &name : insert.columns) {
			replace_column(table.GetColumn(name));
		}
	}
	return set_info;
}

BoundStatement Binder::BindOnConflict(InsertQueryNode &node, TableCatalogEntry &table,
                                      const vector<ConflictArbiter> &arbiters, unique_ptr<LogicalOperator> rows) {
	auto &on_conflict_info = *node.on_conflict_info;
	auto &columns = table.GetColumns();
	auto &catalog = table.ParentCatalog();
	MergeIntoStatement merge_into;
	auto &merge_node = *merge_into.node;

	// set up the target table
	const auto table_name = GetTargetName(node, table);
	node.table_ref->Cast<BaseTableRef>().SetQualifiedName(QualifiedName::FromCatalogSchema(
	    catalog.GetName(), table.ParentSchemaPath(catalog.GetCatalogTransaction(context)), table.name));
	merge_node.target = std::move(node.table_ref);

	// set up the columns on which to join
	if (arbiters.size() == 1 && !arbiters[0].index) {
		for (auto &column : columns.Physical()) {
			if (arbiters[0].columns.count(column.Physical().index)) {
				merge_node.using_columns.push_back(column.Name());
			}
		}
	} else {
		vector<unique_ptr<ParsedExpression>> join_conditions;
		for (auto &arbiter : arbiters) {
			join_conditions.push_back(GetConflictCondition(arbiter, table, table_name));
		}
		merge_node.join_condition = CombineConditions(ExpressionType::CONJUNCTION_OR, std::move(join_conditions));
	}

	// set up the data source
	BoundStatement source;
	vector<ColumnIndex> row_columns;
	for (auto &column : columns.Physical()) {
		source.names.push_back(column.Name());
		source.types.push_back(column.Type());
		row_columns.emplace_back(column.Logical().index);
	}
	auto source_binder = Binder::CreateBinder(context, this);
	source_binder->BindStoredDefinition();
	auto &excluded = source_binder->bind_context.AddBaseTable(rows->GetRootIndex(), EXCLUDED,
	                                                          StringsToIdentifiers(columns.GetColumnNames()),
	                                                          columns.GetColumnTypes(), row_columns, table, false);
	if (!table.catalog.SupportsInsertOnConflict()) {
		// push DISTINCT ON(unique_columns)
		ExpressionBinder key_binder(*source_binder, context);
		for (auto &arbiter : arbiters) {
			BoundDistinctModifier distinct;
			distinct.distinct_type = DistinctType::DISTINCT_ON;
			for (auto &key : GetDistinctKey(arbiter, table)) {
				auto target = key_binder.Bind(key);
				ExpressionBinder::PushCollation(context, target, target->GetReturnType(),
				                                CollationType::EQUALITY_COLLATIONS);
				distinct.target_distincts.push_back(std::move(target));
			}
			rows = PlanDistinct(distinct, nullptr, std::move(rows));
		}
	}
	source.plan = std::move(rows);
	merge_node.source = make_uniq<BoundRefWrapper>(std::move(source), std::move(source_binder));

	// now set up the merge actions
	// first set up the base (insert) action when not matched
	auto insert_action = make_uniq<MergeIntoAction>();
	insert_action->action_type = MergeActionType::MERGE_INSERT;
	insert_action->on_conflict = true;
	for (auto &column : columns.Physical()) {
		insert_action->insert_columns.push_back(column.Name());
		insert_action->expressions.push_back(make_uniq<ColumnRefExpression>(column.Name(), EXCLUDED));
	}
	merge_node.actions[MergeActionCondition::WHEN_NOT_MATCHED_BY_TARGET].push_back(std::move(insert_action));

	if (on_conflict_info.action_type != OnConflictAction::NOTHING) {
		// when doing UPDATE set up the when matched action
		auto update_action = make_uniq<MergeIntoAction>();
		update_action->action_type = MergeActionType::MERGE_UPDATE;
		update_action->on_conflict = true;
		if (on_conflict_info.action_type == OnConflictAction::REPLACE) {
			update_action->update_info = CreateSetInfoForReplace(node, table, arbiters[0]);
		} else {
			update_action->update_info = std::move(on_conflict_info.set_info);
			update_action->condition = std::move(update_action->update_info->condition);
			vector<identifier_set_t> lambda_params;
			for (auto &expr : update_action->update_info->expressions) {
				DoUpdateSetQualify(expr, table_name.GetIdentifierName(), lambda_params);
			}
			if (update_action->condition) {
				DoUpdateSetQualify(update_action->condition, table_name.GetIdentifierName(), lambda_params);
			}
		}
		merge_node.actions[MergeActionCondition::WHEN_MATCHED].push_back(std::move(update_action));
	}

	// move over extra properties
	merge_node.returning_list = std::move(node.returning_list);
	const bool reads_rows = on_conflict_info.action_type == OnConflictAction::UPDATE;
	return BindNode(merge_node, true, reads_rows ? optional_ptr<Binding>(excluded) : optional_ptr<Binding>());
}

BoundStatement Binder::Bind(InsertStatement &stmt) {
	return Bind(*stmt.node);
}

BoundStatement Binder::BindNode(InsertQueryNode &node) {
	BoundStatement result;
	result.names = {"Count"};
	result.types = {LogicalType::BIGINT};

	node.qualified_name = BindTableName(node.qualified_name);
	EntryLookupInfo table_lookup(CatalogType::TABLE_ENTRY, node.qualified_name);
	auto &table_entry = *entry_retriever.GetEntry(AclMode::NoRights, table_lookup, OnEntryNotFound::THROW_EXCEPTION);
	if (table_entry.type != CatalogType::TABLE_ENTRY) {
		throw CatalogException("%s is not an %s", node.qualified_name.Name().GetIdentifierName(),
		                       TableCatalogEntry::Name);
	}
	auto &table = table_entry.Cast<TableCatalogEntry>();
	const auto target = NewRelationChecks();
	if (node.overwrite) {
		if (target.role) {
			Deny(Check<AclMode::Delete>(context, *target.role, table), target);
		}
		if (!table.ParentCatalog().SupportsInsertOverwrite()) {
			RequireColumns(table, target, AclMode::Insert, std::span<const LogicalIndex>());
			CheckPrivileges();
			throw BinderException("INSERT OVERWRITE is not supported for tables of database %s",
			                      table.ParentCatalog().GetName());
		}
	}

	// SereneDB fork: a zero-physical-column table (CREATE TABLE t();) has no columns to
	// materialize a row into, so INSERT ... DEFAULT VALUES is rejected here (PostgreSQL allows it).
	if (node.default_values && table.GetColumns().PhysicalColumnCount() == 0) {
		throw NotImplementedException("cannot insert into table %s with no columns", table.name);
	}

	if (auto expanded = TryExpandTriggers(node, table, TriggerEventType::INSERT_EVENT)) {
		return std::move(*expanded);
	}
	if (auto expanded = TryExpandRowTriggers(node, node.returning_list, table, TriggerEventType::INSERT_EVENT)) {
		return std::move(*expanded);
	}

	if (node.column_order == InsertColumnOrder::INSERT_BY_NAME) {
		if (node.GetValuesList()) {
			throw BinderException("INSERT BY NAME can only be used when inserting from a SELECT statement");
		}
		if (node.default_values) {
			throw BinderException("INSERT BY NAME cannot be combined with with DEFAULT VALUES");
		}
		if (!node.columns.empty()) {
			throw BinderException("INSERT BY NAME cannot be combined with an explicit column list");
		}
	}
	GetStatementProperties().RegisterDBModify(table.GetStorageCatalog(context), context,
	                                          DatabaseModificationType::INSERT_DATA);

	auto insert = make_uniq<LogicalInsert>(table, GenerateTableIndex());

	auto values_list = node.GetValuesList();

	// bind the root select node (if any)
	BoundStatement root_select;
	if (node.column_order == InsertColumnOrder::INSERT_BY_NAME) {
		D_ASSERT(node.select_statement);
		// INSERT BY NAME - generate the columns from the names of the SELECT statement
		auto select_binder = Binder::CreateBinder(context, this);
		root_select = select_binder->Bind(*node.select_statement);
		MoveCorrelatedExpressions(*select_binder);

		node.columns = root_select.names;
	}

	vector<ConflictArbiter> arbiters;
	bool merge = false;
	if (node.on_conflict_info) {
		arbiters = GetConflictArbiters(*this, node, table, target);
		merge = !ArbitratesInserts(context, node, arbiters, *insert);
		auto &columns = table.GetColumns();
		if (!insert->on_conflict_filter.empty()) {
			RequireColumns(table, target, AclMode::Select,
			               std::views::transform(insert->on_conflict_filter, [&](column_t column) {
				               return columns.GetColumn(PhysicalIndex(column)).Logical();
			               }));
		}
		if (insert->action_type == OnConflictAction::REPLACE) {
			RequireColumns(
			    table, target, AclMode::Update,
			    insert->set_columns | std::views::filter([&](PhysicalIndex column) {
				    return columns.GetColumn(column).Category() != TableColumnType::GENERATED_STORED;
			    }) | std::views::transform([&](PhysicalIndex column) { return columns.GetColumn(column).Logical(); }));
		}
	}

	physical_index_vector_t<idx_t> column_index_map;
	vector<LogicalIndex> named_column_map;
	BindInsertColumnList(table, node.columns, node.default_values, named_column_map, insert->expected_types,
	                     column_index_map);
	const auto check_insert = [&](idx_t source_columns) {
		RequireColumns(table, target, AclMode::Insert,
		               std::span<const LogicalIndex>(named_column_map)
		                   .first(MinValue<idx_t>(source_columns, named_column_map.size())));
	};

	CheckSelectTargets(node, values_list, table, named_column_map);

	// bind the default values
	BindDefaultValues(table, insert->bound_defaults, [&](const ColumnDefinition &column) {
		return !column_index_map.empty() && column_index_map[column.Physical()] == DConstants::INVALID_INDEX;
	});
	if (!merge) {
		insert->bound_constraints = BindConstraints(table);
		RequireIndexCalls(table, target, nullptr);
	}
	if (!node.select_statement && !node.default_values) {
		check_insert(named_column_map.size());
		result.plan = std::move(insert);
		return result;
	}
	// Exclude the generated columns from this amount
	idx_t expected_columns = node.columns.empty() ? table.GetColumns().PhysicalColumnCount() : node.columns.size();
	ExpandDefaultInValuesList(node, table, values_list, named_column_map);

	// parse select statement and add to logical plan
	unique_ptr<LogicalOperator> root;
	if (node.select_statement) {
		if (node.column_order == InsertColumnOrder::INSERT_BY_POSITION) {
			auto select_binder = Binder::CreateBinder(context, this);
			root_select = select_binder->Bind(*node.select_statement);
			MoveCorrelatedExpressions(*select_binder);
		}
		// inserting from a select - check if the column count matches
		CheckInsertColumnCountMismatch(expected_columns, root_select.types.size(), !node.columns.empty(), table.name);
		check_insert(root_select.types.size());

		auto source_types = root_select.types;
		auto target_types = insert->expected_types;
		root_select.plan = ResolveInputProjection(*insert, column_index_map, std::move(root_select.plan), source_types);
		target_types.clear();
		for (auto &column : table.GetColumns().Physical()) {
			target_types.push_back(column.Type());
		}
		source_types.clear();
		for (auto &expr : root_select.plan->expressions) {
			source_types.push_back(expr->GetReturnType());
		}
		root = CastLogicalOperatorToTypes(source_types, target_types, std::move(root_select.plan));
	} else {
		check_insert(0);
		root = make_uniq<LogicalDummyScan>(GenerateTableIndex());
		if (node.default_values) {
			root = ResolveInputProjection(*insert, column_index_map, std::move(root), {});
		}
	}

	if (merge) {
		// generate a MERGE INTO statement and bind it instead
		return BindOnConflict(node, table, arbiters, std::move(root));
	}

	insert->AddChild(std::move(root));
	if (!node.returning_list.empty()) {
		insert->return_chunk = true;
		auto insert_table_index = GenerateTableIndex();
		insert->table_index = insert_table_index;
		unique_ptr<LogicalOperator> index_as_logicaloperator = std::move(insert);

		return BindReturning(node, std::move(node.returning_list), table, target,
		                     node.table_ref ? node.table_ref->alias : Identifier(), insert_table_index,
		                     std::move(index_as_logicaloperator));
	}

	D_ASSERT(result.types.size() == result.names.size());
	result.plan = std::move(insert);

	auto &properties = GetStatementProperties();
	if (!IsInsideSubquery()) {
		properties.return_type = StatementReturnType::CHANGED_ROWS;
	}
	return result;
}

} // namespace duckdb
