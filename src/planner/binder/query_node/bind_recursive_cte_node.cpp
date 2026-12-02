#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/function/aggregate/distributive_function_utils.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/stack_depth.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

#include <absl/strings/str_cat.h>

namespace duckdb {

namespace {

enum class RecursionContext : uint8_t { ALLOWED, NON_RECURSIVE_TERM, SUBQUERY, OUTER_JOIN, INTERSECT, EXCEPT };

class RecursionChecker {
public:
	explicit RecursionChecker(const Identifier &ctename) : ctename(ctename) {
	}

	void Check(QueryNode &node, RecursionContext term) {
		context = term;
		references = 0;
		CheckNode(node);
	}

private:
	void CheckNode(QueryNode &node) {
		StackDepth::Check();
		const auto shadowed_outside = shadowed;
		if (node.type == QueryNodeType::RECURSIVE_CTE_NODE && node.Cast<RecursiveCTENode>().ctename == ctename) {
			shadowed = true;
		}
		for (auto &cte : node.cte_map.map) {
			CheckNode(*cte.second->query_node);
			shadowed = shadowed || cte.first == ctename;
		}
		switch (node.type) {
		case QueryNodeType::SELECT_NODE: {
			auto &select = node.Cast<SelectNode>();
			for (auto &expr : select.select_list) {
				CheckExpression(*expr);
			}
			CheckRef(*select.from_table);
			if (select.where_clause) {
				CheckExpression(*select.where_clause);
			}
			for (auto &group : select.groups.group_expressions) {
				CheckExpression(*group);
			}
			if (select.having) {
				CheckExpression(*select.having);
			}
			if (select.qualify) {
				CheckExpression(*select.qualify);
			}
			break;
		}
		case QueryNodeType::SET_OPERATION_NODE: {
			auto &setop = node.Cast<SetOperationNode>();
			const auto outside = context;
			for (idx_t arm = 0; arm < setop.children.size(); arm++) {
				if (outside == RecursionContext::ALLOWED && setop.setop_type == SetOperationType::INTERSECT &&
				    setop.setop_all) {
					context = RecursionContext::INTERSECT;
				}
				if (outside == RecursionContext::ALLOWED && setop.setop_type == SetOperationType::EXCEPT &&
				    (setop.setop_all || arm > 0)) {
					context = RecursionContext::EXCEPT;
				}
				CheckNode(*setop.children[arm]);
			}
			context = outside;
			break;
		}
		case QueryNodeType::RECURSIVE_CTE_NODE: {
			auto &recursive = node.Cast<RecursiveCTENode>();
			CheckNode(*recursive.left);
			CheckNode(*recursive.right);
			break;
		}
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(
		    node, [&](unique_ptr<ParsedExpression> &child) { CheckExpression(*child); });
		shadowed = shadowed_outside;
	}

	void CheckRef(TableRef &ref) {
		StackDepth::Check();
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE:
			CheckReference(ref.Cast<BaseTableRef>());
			break;
		case TableReferenceType::SUBQUERY:
			CheckNode(*ref.Cast<SubqueryRef>().subquery->node);
			break;
		case TableReferenceType::JOIN: {
			auto &join = ref.Cast<JoinRef>();
			const auto outside = context;
			const auto nullable = outside == RecursionContext::ALLOWED ? RecursionContext::OUTER_JOIN : outside;
			context = join.type == JoinType::RIGHT || join.type == JoinType::OUTER ? nullable : outside;
			CheckRef(*join.left);
			context = join.type == JoinType::LEFT || join.type == JoinType::OUTER ? nullable : outside;
			CheckRef(*join.right);
			context = outside;
			if (join.condition) {
				CheckExpression(*join.condition);
			}
			break;
		}
		case TableReferenceType::TABLE_FUNCTION:
		case TableReferenceType::EXPRESSION_LIST:
			ParsedExpressionIterator::EnumerateTableRefChildren(
			    ref, [&](unique_ptr<ParsedExpression> &child) { CheckExpression(*child); });
			break;
		default:
			break;
		}
	}

	void CheckExpression(ParsedExpression &expr) {
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			const auto outside = context;
			context = RecursionContext::SUBQUERY;
			CheckNode(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node);
			context = outside;
		}
		ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { CheckExpression(child); });
	}

	void CheckReference(const BaseTableRef &ref) {
		if (shadowed || ref.GetQualifiedName().Path().size() != 1 || ref.Table() != ctename) {
			return;
		}
		std::string_view placement;
		switch (context) {
		case RecursionContext::ALLOWED:
			if (++references == 1) {
				return;
			}
			placement = "more than once";
			break;
		case RecursionContext::NON_RECURSIVE_TERM:
			placement = "within its non-recursive term";
			break;
		case RecursionContext::SUBQUERY:
			placement = "within a subquery";
			break;
		case RecursionContext::OUTER_JOIN:
			placement = "within an outer join";
			break;
		case RecursionContext::INTERSECT:
			placement = "within INTERSECT";
			break;
		case RecursionContext::EXCEPT:
			placement = "within EXCEPT";
			break;
		}
		throw BinderException(Exception::InitializeExtraInfo("INVALID_RECURSION", ref.query_location),
		                      absl::StrCat("recursive reference to query \"", ctename.GetIdentifierName(),
		                                   "\" must not appear ", placement));
	}

	const Identifier &ctename;
	RecursionContext context = RecursionContext::ALLOWED;
	idx_t references = 0;
	bool shadowed = false;
};

optional_ptr<Expression> FindAggregateOverReference(LogicalOperator &op, TableIndex cte_index,
                                                    optional_ptr<Expression> aggregate) {
	StackDepth::Check();
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		auto &ref = op.Cast<LogicalCTERef>();
		if (ref.cte_index == cte_index && !ref.is_recurring) {
			return aggregate;
		}
		return nullptr;
	}
	case LogicalOperatorType::LOGICAL_PROJECTION:
		aggregate = nullptr;
		break;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		for (auto &expr : op.expressions) {
			if (expr->GetAlias() != "__collated_group") {
				aggregate = expr.get();
				break;
			}
		}
		break;
	default:
		break;
	}
	for (auto &child : op.children) {
		auto found = FindAggregateOverReference(*child, cte_index, aggregate);
		if (found) {
			return found;
		}
	}
	return nullptr;
}

} // namespace

BoundStatement Binder::BindNode(RecursiveCTENode &statement) {
	// first recursively visit the recursive CTE operations
	// the left side is visited first and is added to the BindContext of the right side
	D_ASSERT(statement.left);
	D_ASSERT(statement.right);

	auto is_using_key = !statement.key_targets.empty();
	auto postgres_recursion = !is_using_key && Catalog::DefaultCompatibility(context) == SqlCompatibility::POSTGRES;
	if (postgres_recursion) {
		RecursionChecker checker(statement.ctename);
		for (auto &cte : statement.cte_map.map) {
			checker.Check(*cte.second->query_node, RecursionContext::SUBQUERY);
		}
		checker.Check(*statement.left, RecursionContext::NON_RECURSIVE_TERM);
		checker.Check(*statement.right, RecursionContext::ALLOWED);
	}

	auto ctename = statement.ctename;
	auto union_all = statement.union_all;
	auto setop_index = GenerateTableIndex();

	auto left_binder = Binder::CreateBinder(context, this);
	auto left = left_binder->BindNode(*statement.left);

	BoundStatement result;
	// the result types of the CTE are the types of the LHS
	result.types = left.types;
	vector<LogicalType> internal_types = left.types;
	vector<unique_ptr<Expression>> key_targets, payload_aggregates;

	// names are picked from the LHS, unless aliases are explicitly specified
	result.names = left.names;
	for (idx_t i = 0; i < statement.aliases.size() && i < result.names.size(); i++) {
		result.names[i] = statement.aliases[i];
	}
	// the names become a binding, which requires them to be unique
	QueryResult::DeduplicateColumns(result.names);

	// This allows the right side to reference the CTE recursively
	bind_context.AddGenericBinding(setop_index, statement.ctename, result.names, result.types);

	// Create temporary binder to bind expressions
	auto aggregate_binder = Binder::CreateBinder(context, nullptr);
	ErrorData error;
	FunctionBinder function_binder(*aggregate_binder);
	aggregate_binder->bind_context.AddGenericBinding(setop_index, statement.ctename, result.names, result.types);
	ExpressionBinder expression_binder(*aggregate_binder, context);

	// Set contains column indices that are already bound
	unordered_set<ProjectionIndex> key_references;
	unordered_map<ProjectionIndex, unique_ptr<Expression>> payload_references;
	// Temporary copy of return types that we can modify without having a conflict with binding the aggregates
	vector<LogicalType> return_types = result.types;

	// Bind specified keys to the referenced column
	for (idx_t expr_idx = 0; expr_idx < statement.key_targets.size(); expr_idx++) {
		auto &expr = statement.key_targets[expr_idx];

		if (expr->GetExpressionType() == ExpressionType::COLUMN_REF) {
			if (expr->HasAlias()) {
				throw BinderException(expr->GetQueryLocation(),
				                      "In USING KEY, only direct calls to an aggregate function can have an alias.");
			}

			auto bound_expr = expression_binder.Bind(expr);
			auto &bound_ref = bound_expr->Cast<BoundColumnRefExpression>();

			auto column_index = bound_ref.Binding().column_index;
			if (key_references.find(column_index) != key_references.end()) {
				continue;
			}

			key_references.insert(column_index);
			key_targets.push_back(std::move(bound_expr));
		} else if (expr->GetExpressionType() == ExpressionType::FUNCTION) {
			auto &func_expr = expr->Cast<FunctionExpression>();

			if (func_expr.Filter()) {
				throw BinderException(func_expr.Filter()->GetQueryLocation(),
				                      "FILTER clause is not yet supported for aggregates in USING KEY");
			}

			if (!func_expr.OrderBy()->orders.empty()) {
				throw BinderException(func_expr.GetQueryLocation(),
				                      "ORDER BY clause is not yet supported for aggregates in USING KEY");
			}

			if (func_expr.Distinct()) {
				throw BinderException(func_expr.GetQueryLocation(),
				                      "DISTINCT is not yet supported for aggregates in USING KEY");
			}

			QueryErrorContext error_context(expr->GetQueryLocation());

			auto function_name = func_expr.GetQualifiedName();
			BindSchemaOrCatalog(function_name);
			EntryLookupInfo function_lookup(CatalogType::AGGREGATE_FUNCTION_ENTRY, BindTableName(function_name),
			                                error_context);
			auto entry = GetCatalogEntry(function_lookup, OnEntryNotFound::RETURN_NULL);

			if (!entry || entry->type != CatalogType::AGGREGATE_FUNCTION_ENTRY) {
				throw BinderException(
				    expr->GetQueryLocation(),
				    "'%s' can't be used in the USING KEY clause.\n"
				    "It has to be either a column name as a key or a direct call to an aggregate function.",
				    expr->ToString());
			}
			auto &func = entry->Cast<AggregateFunctionCatalogEntry>();

			vector<LogicalType> aggregation_input_types;
			vector<unique_ptr<Expression>> bound_children;

			// Bind the children of the aggregate function
			for (auto &child : func_expr.GetArgumentsMutable()) {
				auto bound_child = expression_binder.Bind(child.GetExpressionMutable());
				aggregation_input_types.push_back(bound_child->GetReturnType());
				bound_children.push_back(std::move(bound_child));
			}

			ProjectionIndex aggregate_idx;
			// If user provided an alias, prioritize that.
			// Otherwise, we try to infer the target column from the first argument
			if (func_expr.HasAlias()) {
				auto names_iter = find(result.names.begin(), result.names.end(), func_expr.GetAlias());
				if (names_iter == result.names.end()) {
					throw BinderException(expr->GetQueryLocation(),
					                      "Could not find column with name %s to bind aggregate to.",
					                      func_expr.GetAlias());
				}
				aggregate_idx = ProjectionIndex(NumericCast<idx_t>(std::distance(result.names.begin(), names_iter)));
			} else {
				if (bound_children.empty() ||
				    bound_children[0]->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
					// No alias and no way to infer target column through first argument
					throw BinderException(
					    expr->GetQueryLocation(),
					    "In USING KEY, an aggregate must either have a column reference or an alias.");
				}
				aggregate_idx = bound_children[0]->Cast<BoundColumnRefExpression>().Binding().column_index;
			}

			// Find the best matching aggregate function
			auto best_function_idx =
			    function_binder.BindFunction(func.name, func.functions, aggregation_input_types, error);
			if (!best_function_idx.IsValid()) {
				throw BinderException("No matching aggregate function\n%s", error.Message());
			}
			// Found a matching function, bind it as an aggregate
			const auto &best_function = func.functions.GetFunctionByOffset(best_function_idx.GetIndex());
			auto aggregate = function_binder.BindAggregateFunction(best_function, std::move(bound_children), nullptr,
			                                                       AggregateType::NON_DISTINCT);

			if (payload_references.find(aggregate_idx) != payload_references.end()) {
				throw BinderException(func_expr.GetQueryLocation(),
				                      "Column '%s' referenced multiple times in USING KEY clause.\n"
				                      "Try using an alias for one of the aggregates.",
				                      result.names[aggregate_idx]);
			}

			if (key_references.find(aggregate_idx) != key_references.end()) {
				throw BinderException(func_expr.GetQueryLocation(),
				                      "Column '%s' cannot be used as both key and aggregate in USING KEY clause.\n"
				                      "Try using an alias for the aggregation.",
				                      result.names[aggregate_idx]);
			}

			return_types[aggregate_idx] = aggregate->GetReturnType();
			payload_references[aggregate_idx] = std::move(aggregate);
		} else {
			throw BinderException(
			    expr->GetQueryLocation(),
			    "'%s' can't be used in the USING KEY clause.\n"
			    "It has to be either a column name as a key or a direct call to an aggregate function.",
			    expr->ToString());
		}
	}

	if (key_targets.empty() && !payload_references.empty()) {
		throw BinderException("USING KEY clause requires at least one key column.");
	}

	// Now that we have finished binding all aggregates, we can update the operator types
	result.types = std::move(return_types);

	// If we have key targets, then all the other columns must be aggregated
	if (!key_targets.empty()) {
		// Bind every column that is neither referenced as a key nor by an aggregate to a LAST aggregate
		for (idx_t i = 0; i < left.types.size(); i++) {
			if (key_references.find(ProjectionIndex(i)) == key_references.end()) {
				auto payload_entry = payload_references.find(ProjectionIndex(i));
				if (payload_entry == payload_references.end()) {
					// Create a new bound column reference for the missing columns
					vector<unique_ptr<Expression>> first_children;
					auto bound = make_uniq<BoundColumnRefExpression>(result.types[i],
					                                                 ColumnBinding(setop_index, ProjectionIndex(i)));
					first_children.push_back(std::move(bound));

					// Create a last aggregate for the newly bound column reference
					auto last_fun = GetBuiltinAggregateFunction(context, LastFun::Name, {result.types[i]});
					auto first_aggregate = function_binder.BindAggregateFunction(
					    std::move(last_fun), std::move(first_children), nullptr, AggregateType::NON_DISTINCT);

					payload_aggregates.push_back(std::move(first_aggregate));
				} else {
					payload_aggregates.push_back(std::move(payload_entry->second));
				}
			}
		}
	}

	auto right_binder = Binder::CreateBinder(context, this);

	// Add bindings of left side to temporary CTE bindings context
	BindingAlias cte_alias(statement.ctename);
	auto &recursive_types = is_using_key && !union_all ? result.types : internal_types;
	right_binder->bind_context.AddCTEBinding(setop_index, std::move(cte_alias), result.names, recursive_types);

	BindingAlias recurring_alias("recurring", statement.ctename);
	right_binder->bind_context.AddCTEBinding(setop_index, std::move(recurring_alias), result.names, result.types);

	auto right = right_binder->BindNode(*statement.right);
	if (postgres_recursion) {
		auto aggregate = FindAggregateOverReference(*right.plan, setop_index, nullptr);
		if (aggregate) {
			throw BinderException(Exception::InitializeExtraInfo("INVALID_RECURSION", aggregate->GetQueryLocation()),
			                      "aggregate functions are not allowed in a recursive query's recursive term");
		}
	}
	for (auto &c : left_binder->correlated_columns) {
		right_binder->AddCorrelatedColumn(c);
	}

	// move the correlated expressions from the child binders to this binder
	MoveCorrelatedExpressions(*left_binder);
	MoveCorrelatedExpressions(*right_binder);

	// now both sides have been bound we can resolve types
	if (left.types.size() != right.types.size()) {
		throw BinderException("Set operations can only apply to expressions with the "
		                      "same number of result columns");
	}

	if (!statement.modifiers.empty()) {
		throw NotImplementedException("FIXME: bind modifiers in recursive CTE");
	}

	// Generate the logical plan for the left and right sides of the set operation
	left_binder->is_outside_flattened = is_outside_flattened;
	right_binder->is_outside_flattened = is_outside_flattened;

	auto left_node = std::move(left.plan);
	auto right_node = std::move(right.plan);

	// for both the left and right sides, cast them to the same types
	left_node = CastLogicalOperatorToTypes(left.types, internal_types, std::move(left_node));
	right_node = CastLogicalOperatorToTypes(right.types, internal_types, std::move(right_node));

	auto recurring_binding = right_binder->GetCTEBinding(BindingAlias("recurring", ctename));
	bool ref_recurring = recurring_binding && recurring_binding->IsReferenced();

	// Check if there is a reference to the recursive or recurring table, if not create a set operator.
	auto cte_binding = right_binder->GetCTEBinding(BindingAlias(ctename));
	bool ref_cte = cte_binding && cte_binding->IsReferenced();
	if (!ref_cte && !ref_recurring) {
		auto root = make_uniq<LogicalSetOperation>(setop_index, internal_types.size(), std::move(left_node),
		                                           std::move(right_node), LogicalOperatorType::LOGICAL_UNION,
		                                           is_using_key || union_all);
		if (!is_using_key) {
			result.plan = std::move(root);
			return result;
		}

		auto group_index = GenerateTableIndex();
		auto aggregate_index = GenerateTableIndex();
		unordered_map<ProjectionIndex, ProjectionIndex> group_bindings;
		unordered_map<ProjectionIndex, ProjectionIndex> collated_group_bindings;
		for (idx_t group_idx = 0; group_idx < key_targets.size(); group_idx++) {
			auto &group = key_targets[group_idx]->Cast<BoundColumnRefExpression>();
			const auto column_index = group.Binding().column_index;
			const auto group_type = group.GetReturnType();
			auto uncollated_group = key_targets[group_idx]->Copy();
			if (ExpressionBinder::PushCollation(context, key_targets[group_idx], group_type,
			                                    CollationType::EQUALITY_COLLATIONS)) {
				vector<unique_ptr<Expression>> first_children;
				first_children.push_back(std::move(uncollated_group));
				FunctionBinder function_binder(*this);
				auto first_fun = GetBuiltinAggregateFunction(context, FirstFun::Name, {group_type});
				auto first = function_binder.BindAggregateFunction(std::move(first_fun), std::move(first_children));
				first->SetAlias("__collated_group");
				collated_group_bindings[column_index] = ProjectionIndex(payload_aggregates.size());
				payload_aggregates.push_back(std::move(first));
			} else {
				group_bindings[column_index] = ProjectionIndex(group_idx);
			}
		}
		auto aggregate = make_uniq<LogicalAggregate>(group_index, aggregate_index, std::move(payload_aggregates));
		aggregate->groups = std::move(key_targets);
		aggregate->AddChild(std::move(root));

		vector<unique_ptr<Expression>> projections;
		projections.reserve(result.types.size());
		idx_t payload_idx = 0;
		for (idx_t column_idx = 0; column_idx < result.types.size(); column_idx++) {
			auto group_entry = group_bindings.find(ProjectionIndex(column_idx));
			auto collated_group_entry = collated_group_bindings.find(ProjectionIndex(column_idx));
			if (group_entry != group_bindings.end()) {
				projections.push_back(make_uniq<BoundColumnRefExpression>(
				    result.types[column_idx], ColumnBinding(group_index, group_entry->second)));
			} else if (collated_group_entry != collated_group_bindings.end()) {
				projections.push_back(make_uniq<BoundColumnRefExpression>(
				    result.types[column_idx], ColumnBinding(aggregate_index, collated_group_entry->second)));
			} else {
				projections.push_back(make_uniq<BoundColumnRefExpression>(
				    result.types[column_idx], ColumnBinding(aggregate_index, ProjectionIndex(payload_idx++))));
			}
		}
		auto projection = make_uniq<LogicalProjection>(GenerateTableIndex(), std::move(projections));
		projection->AddChild(std::move(aggregate));
		result.plan = std::move(projection);
	} else {
		auto root = make_uniq<LogicalRecursiveCTE>(ctename, setop_index, result.types.size(), union_all,
		                                           std::move(key_targets), std::move(left_node), std::move(right_node));
		root->ref_recurring = ref_recurring;
		root->internal_types = std::move(internal_types);
		root->payload_aggregates = std::move(payload_aggregates);
		result.plan = std::move(root);
	}
	return result;
}

} // namespace duckdb
