#include <absl/algorithm/container.h>
#include <absl/cleanup/cleanup.h>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/permissions.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/enums/on_entry_not_found.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/positional_reference_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_binder/select_bind_state.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"

namespace duckdb {

namespace {

constexpr idx_t MAX_ARGUMENT_LITERAL_SIZE = 1 << 12;

bool IsFoldedValue(const Expression &expr) {
	if (!BoundCastExpression::IsCast(expr)) {
		return expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
	}
	auto &value = BoundCastExpression::Child(expr.Cast<BoundFunctionExpression>());
	return value.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
	       value.GetReturnType() == expr.GetReturnType();
}

optional_ptr<const Expression> FindBoundArgument(const ColumnRefExpression &column,
                                                 const identifier_map_t<BoundMacroArgument> &bound_arguments) {
	if (column.IsQualified() || !column.IsMacroArgument()) {
		return nullptr;
	}
	auto bound = bound_arguments.find(column.GetColumnName());
	return bound == bound_arguments.end() ? nullptr : bound->second.expression.get();
}

bool IsTrivialMacroArgument(const ParsedExpression &argument, const GlobalBinderState &state) {
	switch (argument.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &column = argument.Cast<ColumnRefExpression>();
		if (column.MacroParameter().IsValid()) {
			return IsTrivialMacroArgument(*state.macro_parameters[column.MacroParameter().GetIndex()].argument, state);
		}
		auto bound = FindBoundArgument(column, state.bound_macro_arguments);
		return !bound || IsFoldedValue(*bound);
	}
	case ExpressionClass::CONSTANT:
	case ExpressionClass::LAMBDA_REF:
	case ExpressionClass::PARAMETER:
	case ExpressionClass::STAR:
	case ExpressionClass::LAMBDA:
	case ExpressionClass::DEFAULT:
		return true;
	case ExpressionClass::CAST:
		return argument.Cast<CastExpression>().Child().GetExpressionClass() == ExpressionClass::CONSTANT;
	case ExpressionClass::FUNCTION: {
		auto &function = argument.Cast<FunctionExpression>();
		return function.FunctionName() == "struct_pack" &&
		       absl::c_all_of(function.GetArguments(), [&](const FunctionArgument &field) {
			       return field.GetExpression().GetExpressionClass() == ExpressionClass::COLUMN_REF &&
			              IsTrivialMacroArgument(field.GetExpression(), state);
		       });
	}
	default:
		return false;
	}
}

void ResolvePositionalReferences(unique_ptr<ParsedExpression> &expr, BindContext &bind_context) {
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::POSITIONAL_REFERENCE: {
		auto column = bind_context.PositionToColumn(expr->Cast<PositionalReferenceExpression>());
		column->SetAlias(expr->GetAlias());
		column->SetQueryLocation(expr->GetQueryLocation());
		expr = std::move(column);
		return;
	}
	case ExpressionClass::SUBQUERY:
		return;
	default:
		ParsedExpressionIterator::EnumerateChildren(
		    *expr, [&](unique_ptr<ParsedExpression> &child) { ResolvePositionalReferences(child, bind_context); });
		return;
	}
}

optional_ptr<SelectNode> SingleItemSelect(ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::SUBQUERY) {
		return nullptr;
	}
	auto &subquery = expr.Cast<SubqueryExpression>();
	auto &node = subquery.SubqueryMutable()->node;
	if (subquery.GetSubqueryType() != SubqueryType::SCALAR || node->type != QueryNodeType::SELECT_NODE) {
		return nullptr;
	}
	auto &select = node->Cast<SelectNode>();
	if (!select.cte_map.map.empty() || select.select_list.size() != 1 || !select.modifiers.empty() ||
	    select.from_table->type != TableReferenceType::EMPTY_FROM || select.where_clause ||
	    !select.groups.group_expressions.empty() || !select.groups.grouping_sets.empty() || select.having ||
	    select.qualify || select.sample || select.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return nullptr;
	}
	return select;
}

bool ReferencesColumn(unique_ptr<ParsedExpression> &expr,
                      const std::function<bool(const ColumnRefExpression &)> &matches) {
	if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		return matches(expr->Cast<ColumnRefExpression>());
	}
	bool found = false;
	auto visit = [&](unique_ptr<ParsedExpression> &child) {
		found = found || ReferencesColumn(child, matches);
	};
	if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
		ParsedExpressionIterator::EnumerateQueryNodeChildren(*expr->Cast<SubqueryExpression>().SubqueryMutable()->node,
		                                                     visit);
	}
	ParsedExpressionIterator::EnumerateChildren(*expr, visit);
	return found;
}

optional_idx ParameterPosition(const ColumnRefExpression &column_ref, DummyBinding &parameters) {
	auto &names = column_ref.ColumnNames();
	if (names.size() == 2 && names[0].StartsWith(DummyBinding::DUMMY_NAME) && parameters.HasMatchingBinding(names[1])) {
		return 1;
	}
	if (names.size() > 1 && names[0] == parameters.dummy_name && parameters.HasMatchingBinding(names[1])) {
		return 1;
	}
	if (parameters.HasMatchingBinding(names[0])) {
		return 0;
	}
	return optional_idx();
}

bool ReadsOnlyParameters(unique_ptr<ParsedExpression> &expr, DummyBinding &parameters) {
	return !ReferencesColumn(
	    expr, [&](const ColumnRefExpression &column) { return !ParameterPosition(column, parameters).IsValid(); });
}

bool ReadsRows(const QueryNode &node) {
	if (node.type != QueryNodeType::SELECT_NODE || !node.cte_map.map.empty()) {
		return true;
	}
	auto &from_table = node.Cast<SelectNode>().from_table;
	return from_table && from_table->type != TableReferenceType::EMPTY_FROM;
}

bool IsLambdaParameter(const vector<identifier_set_t> &lambda_params, const ColumnRefExpression &column_ref) {
	return !column_ref.IsQualified() && LambdaExpression::IsLambdaParameter(lambda_params, column_ref.GetColumnName());
}

bool IsCaptured(const MacroArgumentScan &scan, const MacroParameterUse &parameter) {
	return absl::c_any_of(scan.names, [&](const Identifier &name) { return parameter.lambda_names.count(name) > 0; });
}

bool ContainsSubquery(const ParsedExpression &expr) {
	bool found = false;
	ParsedExpressionIterator::VisitExpressionClass(expr, ExpressionClass::SUBQUERY,
	                                               [&](const ParsedExpression &) { found = true; });
	return found;
}

bool ContainsBoundSubquery(const Expression &expr) {
	bool found = expr.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY;
	ExpressionIterator::EnumerateChildren(
	    expr, [&](const Expression &child) { found = found || ContainsBoundSubquery(child); });
	return found;
}

unique_ptr<TableRef> ValuesTable(const Identifier &alias, const vector<Identifier> &names,
                                 vector<unique_ptr<ParsedExpression>> values) {
	auto node = make_uniq<SelectNode>();
	node->from_table = make_uniq<EmptyTableRef>();
	node->select_list.reserve(values.size());
	for (idx_t i = 0; i < values.size(); i++) {
		values[i]->SetAlias(names[i]);
		node->select_list.push_back(std::move(values[i]));
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	return make_uniq<SubqueryRef>(std::move(statement), alias);
}

unique_ptr<ParsedExpression> InvokeLambda(vector<string> names, unique_ptr<ParsedExpression> body,
                                          vector<unique_ptr<ParsedExpression>> arguments) {
	auto alias = body->GetAlias();
	arguments.insert(arguments.begin(), make_uniq<LambdaExpression>(std::move(names), std::move(body)));
	auto result = FunctionExpression::Builtin("invoke", std::move(arguments));
	result->SetAlias(std::move(alias));
	return std::move(result);
}

unique_ptr<ParsedExpression> CallOverArgumentValues(const Identifier &alias, MacroCatalogEntry &function,
                                                    const MacroFunction &overload, idx_t positional,
                                                    DummyBinding &binding,
                                                    vector<unique_ptr<ParsedExpression>> &arguments) {
	vector<FunctionArgument> call_arguments;
	auto node = make_uniq<SelectNode>();
	node->from_table = ExpressionBinder::LiftArguments(alias, overload, positional, binding, arguments, call_arguments);
	node->select_list.push_back(
	    make_uniq<FunctionExpression>(function.GetQualifiedName(function.name), std::move(call_arguments)));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	auto subquery = make_uniq<SubqueryExpression>();
	subquery->GetSubqueryTypeMutable() = SubqueryType::SCALAR;
	subquery->SubqueryMutable() = std::move(statement);
	subquery->SetPerCall();
	return std::move(subquery);
}

bool HasExactResultType(const MacroFunction &macro) {
	if (macro.return_types.empty()) {
		return false;
	}
	return !TypeVisitor::Contains(macro.ResultType(), [&](const LogicalType &type) {
		switch (type.id()) {
		case LogicalTypeId::INVALID:
		case LogicalTypeId::SQLNULL:
		case LogicalTypeId::UNKNOWN:
		case LogicalTypeId::ANY:
		case LogicalTypeId::TEMPLATE:
		case LogicalTypeId::UNBOUND:
			return true;
		case LogicalTypeId::DECIMAL:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_SEC:
		case LogicalTypeId::TIMESTAMP_MS:
		case LogicalTypeId::TIMESTAMP_NS:
			return !macro.exact_return_type;
		default:
			return false;
		}
	});
}

bool IsLambdaParameterList(const LambdaExpression &lambda, DummyBinding &parameters,
                           vector<reference<const ParsedExpression>> &column_refs) {
	string error_message;
	column_refs = lambda.ExtractColumnRefExpressions(error_message);
	if (!error_message.empty()) {
		return false;
	}
	if (lambda.GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD) {
		return true;
	}
	for (auto &column_ref_expr : column_refs) {
		auto &column_ref = column_ref_expr.get().Cast<ColumnRefExpression>();
		if (!column_ref.IsQualified() && parameters.HasMatchingBinding(column_ref.GetColumnName())) {
			return false;
		}
	}
	return true;
}

bool NamesOnlyParameters(ParsedExpression &expr, DummyBinding &parameters, vector<identifier_set_t> &lambda_params,
                         bool &names_parameter) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		return true;
	case ExpressionClass::COLUMN_REF: {
		auto &column_ref = expr.Cast<ColumnRefExpression>();
		if (IsLambdaParameter(lambda_params, column_ref)) {
			return true;
		}
		const bool parameter = ParameterPosition(column_ref, parameters).IsValid();
		names_parameter |= parameter;
		return parameter;
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda = expr.Cast<LambdaExpression>();
		vector<reference<const ParsedExpression>> column_refs;
		if (!IsLambdaParameterList(lambda, parameters, column_refs)) {
			break;
		}
		lambda_params.emplace_back();
		for (auto &column_ref : column_refs) {
			lambda_params.back().insert(column_ref.get().Cast<ColumnRefExpression>().GetName());
		}
		const bool only = NamesOnlyParameters(*lambda.RightMutable(), parameters, lambda_params, names_parameter);
		lambda_params.pop_back();
		return only;
	}
	default:
		break;
	}
	bool only = true;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) {
		only = NamesOnlyParameters(child, parameters, lambda_params, names_parameter) && only;
	});
	return only;
}

vector<idx_t> ReferenceCounts(const MacroBodyUse &use) {
	vector<idx_t> counts;
	counts.reserve(use.parameters.size());
	for (auto &parameter : use.parameters) {
		counts.push_back(parameter.second.references);
	}
	return counts;
}

void PlaceReferences(MacroBodyUse &use, const vector<idx_t> &counts, bool aggregate_input) {
	idx_t position = 0;
	for (auto &parameter : use.parameters) {
		const auto added = parameter.second.references - counts[position++];
		if (added == 0) {
			continue;
		}
		if (aggregate_input) {
			parameter.second.aggregate_references += added;
		} else {
			parameter.second.mixed_levels = true;
		}
	}
}

void RepeatReferences(MacroBodyUse &use, const vector<idx_t> &counts) {
	idx_t position = 0;
	for (auto &parameter : use.parameters) {
		parameter.second.repeated |= parameter.second.references != counts[position++];
	}
}

bool RunsPerRow(MacroEvaluation evaluation) {
	return evaluation == MacroEvaluation::PER_ROW || evaluation == MacroEvaluation::PER_PRODUCED_ROW;
}

MacroEvaluation SetReturningEvaluation(idx_t set_returning_levels) {
	switch (set_returning_levels) {
	case 0:
		return MacroEvaluation::ONCE;
	case 1:
		return MacroEvaluation::PER_PRODUCED_ROW;
	default:
		return MacroEvaluation::PER_ROW;
	}
}

bool UnnestsSeveralLevels(const FunctionExpression &function) {
	return ExpressionBinder::IsUnnestFunction(function.FunctionName()) &&
	       absl::c_any_of(function.GetArguments(), [](const FunctionArgument &argument) {
		       return argument.HasName() && (argument.GetName() == "recursive" || argument.GetName() == "max_depth");
	       });
}

bool AggregatesOnlyParameters(ParsedExpression &expr, DummyBinding &parameters,
                              vector<identifier_set_t> &lambda_params) {
	bool names_parameter = false;
	return NamesOnlyParameters(expr, parameters, lambda_params, names_parameter) && names_parameter;
}

} // namespace

MacroScope &ExpressionBinder::GetMacroScope() {
	auto &scopes = binder.global_binder_state->macro_scopes;
	auto &names = binder.EntryRetriever().GetNameScope();
	for (idx_t i = scopes.size(); i > 0; i--) {
		auto &scope = *scopes[i - 1];
		if (scope.acting == binder.acting && scope.names == names) {
			return scope;
		}
	}
	scopes.push_back(make_uniq<MacroScope>());
	auto &scope = *scopes.back();
	scope.names = names;
	scope.acting = binder.acting;
	return scope;
}

MacroFunctionLookup ExpressionBinder::LookupMacroFunction(const FunctionExpression &function) {
	auto &name = function.FunctionName();
	if (IsUnnestFunction(name) || IsSelectListSetReturningFunction(name)) {
		return MacroFunctionLookup {MacroFunctionKind::SET_RETURNING, nullptr};
	}
	auto &qualified_name = function.GetQualifiedName();
	auto &functions = GetMacroScope().functions;
	auto cached = functions.find(qualified_name);
	if (cached != functions.end()) {
		return cached->second;
	}
	MacroFunctionLookup lookup;
	auto entry = GetCatalogEntry(AclMode::NoRights, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, qualified_name),
	                             OnEntryNotFound::RETURN_NULL);
	if (entry) {
		switch (entry->type) {
		case CatalogType::SCALAR_FUNCTION_ENTRY: {
			lookup.kind = MacroFunctionKind::FUNCTION;
			for (auto &overload : entry->Cast<ScalarFunctionCatalogEntry>().functions.functions) {
				if (overload->GetStability() == FunctionStability::VOLATILE) {
					lookup.kind = MacroFunctionKind::VOLATILE_FUNCTION;
				}
			}
			break;
		}
		case CatalogType::MACRO_ENTRY:
			lookup.kind = MacroFunctionKind::MACRO;
			lookup.macro = entry->Cast<ScalarMacroCatalogEntry>();
			break;
		case CatalogType::AGGREGATE_FUNCTION_ENTRY:
			lookup.kind = MacroFunctionKind::AGGREGATE;
			break;
		default:
			break;
		}
	}
	functions.emplace(qualified_name, lookup);
	return lookup;
}

MacroEvaluation ExpressionBinder::TableFunctionEvaluation(unique_ptr<ParsedExpression> &call,
                                                          DummyBinding &parameters) {
	auto entry = GetCatalogEntry(
	    AclMode::NoRights,
	    EntryLookupInfo(CatalogType::TABLE_FUNCTION_ENTRY, call->Cast<FunctionExpression>().GetQualifiedName()),
	    OnEntryNotFound::RETURN_NULL);
	if (entry && entry->type == CatalogType::TABLE_FUNCTION_ENTRY &&
	    absl::c_none_of(entry->Cast<TableFunctionCatalogEntry>().functions.functions,
	                    [](const shared_ptr<const TableFunction> &overload) { return overload->in_out_function; })) {
		return MacroEvaluation::AS_CONSTANT;
	}
	return ReadsOnlyParameters(call, parameters) ? MacroEvaluation::ONCE : MacroEvaluation::PER_ROW;
}

void ExpressionBinder::AnalyzeMacroQuery(QueryNode &node, MacroEvaluation evaluation,
                                         vector<identifier_set_t> &lambda_params, DummyBinding &parameters,
                                         MacroBodyUse &use) {
	if (evaluation == MacroEvaluation::ONCE &&
	    (ReadsRows(node) ||
	     absl::c_any_of(node.Cast<SelectNode>().select_list,
	                    [&](const unique_ptr<ParsedExpression> &item) { return HasSetReturningFunction(*item); }))) {
		evaluation = MacroEvaluation::PER_ROW;
	}
	reference_map_t<const ParsedExpression, MacroEvaluation> evaluations;
	if (evaluation != MacroEvaluation::AS_CONSTANT) {
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [](unique_ptr<ParsedExpression> &) {},
		    [&](TableRef &ref) {
			    if (ref.type == TableReferenceType::EXPRESSION_LIST) {
				    for (auto &row : ref.Cast<ExpressionListRef>().values) {
					    for (auto &value : row) {
						    if (ReadsOnlyParameters(value, parameters)) {
							    evaluations.emplace(*value, MacroEvaluation::ONCE);
						    }
					    }
				    }
			    } else if (ref.type == TableReferenceType::TABLE_FUNCTION) {
				    auto &call = ref.Cast<TableFunctionRef>().function;
				    evaluations.emplace(*call, TableFunctionEvaluation(call, parameters));
			    }
		    },
		    [&](QueryNode &child) {
			    if (child.ModifiesData()) {
				    evaluation = MacroEvaluation::AS_CONSTANT;
			    }
			    for (auto &modifier : child.modifiers) {
				    if (modifier->type != ResultModifierType::LIMIT_MODIFIER) {
					    continue;
				    }
				    auto &limit = modifier->Cast<LimitModifier>();
				    if (limit.limit) {
					    evaluations.emplace(*limit.limit, MacroEvaluation::AS_CONSTANT);
				    }
				    if (limit.offset) {
					    evaluations.emplace(*limit.offset, MacroEvaluation::AS_CONSTANT);
				    }
			    }
		    });
	}
	if (evaluation == MacroEvaluation::AS_CONSTANT) {
		evaluations.clear();
	}
	ParsedExpressionIterator::EnumerateQueryNodeChildren(node, [&](unique_ptr<ParsedExpression> &child) {
		auto entry = evaluations.find(*child);
		AnalyzeMacroBody(*child, false, false, true, entry == evaluations.end() ? evaluation : entry->second,
		                 lambda_params, parameters, use);
	});
}

void ExpressionBinder::AnalyzeMacroBody(ParsedExpression &expr, bool shareable, bool aggregated, bool in_subquery,
                                        MacroEvaluation evaluation, vector<identifier_set_t> &lambda_params,
                                        DummyBinding &parameters, MacroBodyUse &use) {
	auto analyze = [&](ParsedExpression &child, bool child_shareable, bool child_aggregated) {
		AnalyzeMacroBody(child, child_shareable, child_aggregated, in_subquery, evaluation, lambda_params, parameters,
		                 use);
	};
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &column_ref = expr.Cast<ColumnRefExpression>();
		auto position = ParameterPosition(column_ref, parameters);
		if (IsLambdaParameter(lambda_params, column_ref) || !position.IsValid()) {
			return;
		}
		auto parameter = use.parameters.find(column_ref.ColumnNames()[position.GetIndex()]);
		if (parameter == use.parameters.end()) {
			return;
		}
		parameter->second.references++;
		parameter->second.repeated |= RunsPerRow(evaluation) || !lambda_params.empty();
		parameter->second.needs_constant |= evaluation == MacroEvaluation::AS_CONSTANT;
		parameter->second.shareable &= shareable;
		parameter->second.aggregated |= aggregated;
		parameter->second.caller_aggregated |= aggregated && !in_subquery;
		parameter->second.caller_plain |= !aggregated || in_subquery;
		for (auto &names : lambda_params) {
			parameter->second.lambda_names.insert(names.begin(), names.end());
		}
		return;
	}
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		UnfoldParameterDotCall(function, parameters);
		auto lookup = LookupMacroFunction(function);
		vector<reference<const ScalarMacroFunction>> overloads;
		switch (lookup.kind) {
		case MacroFunctionKind::FUNCTION:
			break;
		case MacroFunctionKind::VOLATILE_FUNCTION:
			use.is_volatile = true;
			break;
		case MacroFunctionKind::MACRO:
			for (auto &overload : lookup.macro->macros) {
				auto &overload_def = overload->Cast<ScalarMacroFunction>();
				auto &overload_use = GetMacroBodyUse(overload_def, lookup.macro->name);
				use.is_volatile |= overload_use.is_volatile;
				use.lambda_body &= overload_use.lambda_body;
				use.level_independent &= overload_use.level_independent;
				use.subquery |= overload_use.subquery;
				const bool takes_named = absl::c_all_of(function.GetArguments(), [&](const FunctionArgument &argument) {
					return !argument.HasName() ||
					       absl::c_any_of(overload_def.parameters, [&](const unique_ptr<ParsedExpression> &parameter) {
						       return parameter->Cast<ColumnRefExpression>().GetColumnName() == argument.GetName();
					       });
				});
				if (function.GetArguments().size() <= overload_def.parameters.size() && takes_named) {
					overloads.push_back(overload_def);
				}
			}
			if (overloads.empty()) {
				shareable = false;
			}
			break;
		case MacroFunctionKind::AGGREGATE:
			aggregated = aggregated || AggregatesOnlyParameters(expr, parameters, lambda_params);
			use.lambda_body = false;
			use.level_independent = false;
			shareable = false;
			break;
		case MacroFunctionKind::SET_RETURNING:
		case MacroFunctionKind::OTHER:
			use.lambda_body = false;
			use.level_independent = false;
			shareable = false;
			break;
		}
		if (!in_subquery) {
			evaluation = ChildEvaluation(expr, evaluation);
		}
		const bool aggregate_call = !in_subquery && lookup.kind == MacroFunctionKind::AGGREGATE;
		const auto aggregate_counts = aggregate_call ? ReferenceCounts(use) : vector<idx_t>();
		idx_t position = 0;
		for (auto &argument : function.GetArgumentsMutable()) {
			auto &child = *argument.GetExpressionMutable();
			bool child_shareable = shareable;
			bool inner_aggregated = false;
			bool aggregate_input = true;
			bool row_input = true;
			const bool named = argument.HasName();
			for (auto &overload : overloads) {
				auto &inner_use = GetMacroBodyUse(overload.get(), lookup.macro->name);
				auto &parameter_name =
				    named ? argument.GetName()
				          : overload.get().parameters[position]->Cast<ColumnRefExpression>().GetColumnName();
				auto parameter = inner_use.parameters.find(parameter_name);
				const bool found = parameter != inner_use.parameters.end();
				child_shareable &= found && parameter->second.shareable;
				inner_aggregated |= found && parameter->second.aggregated;
				const bool placed = found && !parameter->second.mixed_levels;
				aggregate_input &= placed && parameter->second.aggregate_references == parameter->second.references;
				row_input &= placed && parameter->second.aggregate_references == 0;
			}
			if (!named) {
				position++;
			}
			const bool child_aggregated =
			    aggregated || (inner_aggregated && AggregatesOnlyParameters(child, parameters, lambda_params));
			auto analyze_argument = [&]() {
				if (child.GetExpressionClass() != ExpressionClass::LAMBDA) {
					analyze(child, child_shareable, child_aggregated);
					return;
				}
				auto &lambda = child.Cast<LambdaExpression>();
				vector<reference<const ParsedExpression>> column_refs;
				if (lookup.kind == MacroFunctionKind::AGGREGATE ||
				    !IsLambdaParameterList(lambda, parameters, column_refs)) {
					analyze(*lambda.LeftMutable(), child_shareable, child_aggregated);
					analyze(*lambda.RightMutable(), child_shareable, child_aggregated);
					return;
				}
				lambda_params.emplace_back();
				for (auto &column_ref : column_refs) {
					lambda_params.back().insert(column_ref.get().Cast<ColumnRefExpression>().GetName());
				}
				analyze(*lambda.RightMutable(), child_shareable, child_aggregated);
				lambda_params.pop_back();
			};
			if (in_subquery || lookup.kind != MacroFunctionKind::MACRO || (row_input && !overloads.empty())) {
				analyze_argument();
				continue;
			}
			const auto counts = ReferenceCounts(use);
			analyze_argument();
			PlaceReferences(use, counts, aggregate_input && !overloads.empty());
		}
		if (function.Filter()) {
			analyze(*function.FilterMutable(), false, aggregated);
		}
		if (function.OrderBy()) {
			for (auto &order : function.OrderByMutable()->orders) {
				analyze(*order.expression, false, aggregated);
			}
		}
		if (aggregate_call) {
			PlaceReferences(use, aggregate_counts, true);
		}
		return;
	}
	case ExpressionClass::SUBQUERY: {
		use.lambda_body = false;
		use.subquery = true;
		const auto level_independent = use.level_independent;
		const bool per_row = !in_subquery && RunsPerRow(evaluation);
		const auto counts = per_row ? ReferenceCounts(use) : vector<idx_t>();
		AnalyzeMacroQuery(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, evaluation, lambda_params,
		                  parameters, use);
		if (per_row) {
			RepeatReferences(use, counts);
		}
		use.level_independent = level_independent;
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](ParsedExpression &child) { analyze(child, false, aggregated); });
		return;
	}
	case ExpressionClass::WINDOW:
	case ExpressionClass::STAR:
		use.lambda_body = false;
		use.level_independent = false;
		if (!in_subquery) {
			evaluation = ChildEvaluation(expr, evaluation);
		}
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](ParsedExpression &child) { analyze(child, false, aggregated); });
		return;
	case ExpressionClass::BETWEEN: {
		auto &between = expr.Cast<BetweenExpression>();
		if (ComparesAsRow(between.Input())) {
			analyze(*between.InputMutable(), shareable, aggregated);
			if (between.IsSymmetric()) {
				analyze(*between.LowerBoundMutable(), shareable, aggregated);
				analyze(*between.UpperBoundMutable(), shareable, aggregated);
			}
		}
		break;
	}
	case ExpressionClass::CASE: {
		auto &case_expr = expr.Cast<CaseExpression>();
		if (case_expr.CaseOperand() && !case_expr.HasSingleComparison()) {
			analyze(*case_expr.CaseOperandMutable(), shareable, aggregated);
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](ParsedExpression &child) { analyze(child, shareable, aggregated); });
}

const MacroBodyUse &ExpressionBinder::GetMacroBodyUse(const ScalarMacroFunction &macro_def, const Identifier &name) {
	auto &uses = GetMacroScope().body_uses;
	auto cached = uses.find(&macro_def);
	if (cached != uses.end()) {
		return cached->second;
	}
	auto &use = uses[&macro_def];
	use.is_volatile = true;
	use.lambda_body = false;
	use.level_independent = false;

	vector<Identifier> names;
	names.reserve(macro_def.parameters.size());
	for (auto &parameter : macro_def.parameters) {
		names.push_back(parameter->Cast<ColumnRefExpression>().GetColumnName());
	}
	vector<LogicalType> types(names.size(), LogicalType::UNKNOWN);
	DummyBinding parameters(std::move(types), std::move(names), name.GetIdentifierName());
	auto analyze = [&](const ParsedExpression &expression) {
		MacroBodyUse result;
		for (auto &parameter : parameters.GetColumnNames()) {
			result.parameters[parameter];
		}
		auto body = expression.Copy();
		auto dummy_binder = Binder::CreateBinder(context);
		dummy_binder->macro_binding = &parameters;
		ExpressionBinder::QualifyColumnNames(*dummy_binder, body);
		result.set_returning_levels = SetReturningLevels(*body);
		vector<identifier_set_t> lambda_params;
		AnalyzeMacroBody(*body, true, false, false, SetReturningEvaluation(result.set_returning_levels), lambda_params,
		                 parameters, result);
		return result;
	};
	if (!macro_def.query_body) {
		auto select = SingleItemSelect(*macro_def.expression);
		if (select) {
			auto &item = *select->select_list[0];
			auto result = analyze(item);
			if (result.level_independent) {
				result.select_item = item;
				use = std::move(result);
				return use;
			}
		}
	}
	use = analyze(*macro_def.expression);
	return use;
}

void ExpressionBinder::ShareAliasReferences(unique_ptr<ParsedExpression> &expr, SelectBindState &bind_state) {
	if (bind_state.alias_map.key_eq().case_sensitive) {
		return;
	}
	vector<Identifier> names;
	ParsedExpressionIterator::VisitExpressionClass(
	    *expr, ExpressionClass::COLUMN_REF, [&](const ParsedExpression &child) {
		    auto &column_ref = child.Cast<ColumnRefExpression>();
		    auto &name = column_ref.GetColumnName();
		    if (!column_ref.IsQualified() && bind_state.alias_map.count(name) && !absl::c_linear_search(names, name)) {
			    names.push_back(name);
		    }
	    });
	if (names.empty()) {
		return;
	}
	DummyBinding aliases(vector<LogicalType>(names.size(), LogicalType::UNKNOWN), names, string());
	MacroBodyUse use;
	for (auto &name : names) {
		use.parameters[name];
	}
	vector<identifier_set_t> lambda_params;
	AnalyzeMacroBody(*expr, true, false, false, MacroEvaluation::ONCE, lambda_params, aliases, use);
	if (!use.lambda_body) {
		return;
	}
	vector<Identifier> shared;
	for (auto &name : names) {
		auto &parameter = use.parameters[name];
		if (parameter.references == 0 || parameter.EvaluatedOnce() || !parameter.shareable) {
			continue;
		}
		bool captured = false;
		auto &aliased = *bind_state.original_expressions[bind_state.alias_map.find(name)->second];
		ParsedExpressionIterator::VisitExpressionClass(
		    aliased, ExpressionClass::COLUMN_REF, [&](const ParsedExpression &child) {
			    auto &column_name = child.Cast<ColumnRefExpression>().GetColumnName();
			    captured |= parameter.lambda_names.count(column_name) > 0;
		    });
		if (!captured) {
			shared.push_back(name);
		}
	}
	if (shared.empty()) {
		return;
	}
	vector<string> parameter_names;
	vector<unique_ptr<ParsedExpression>> references;
	for (idx_t i = 0; i < shared.size(); i++) {
		parameter_names.push_back("0_alias_" + to_string(binder.global_binder_state->shared_macro_arguments++));
		references.push_back(make_uniq<ColumnRefExpression>(Identifier(parameter_names.back())));
	}
	DummyBinding binding(vector<LogicalType>(shared.size(), LogicalType::UNKNOWN), shared, string());
	binding.arguments = &references;
	auto outer_binding = macro_binding;
	macro_binding = &binding;
	ReplaceMacroParameters(expr, lambda_params);
	macro_binding = outer_binding;
	vector<unique_ptr<ParsedExpression>> arguments;
	for (auto &name : shared) {
		arguments.push_back(make_uniq<ColumnRefExpression>(name));
	}
	expr = InvokeLambda(std::move(parameter_names), std::move(expr), std::move(arguments));
}

BindResult ExpressionBinder::BindMacroArgumentType(unique_ptr<ParsedExpression> &argument, idx_t depth) {
	auto &probing = binder.global_binder_state->macro_type_probing;
	probing++;
	absl::Cleanup end_probe = [&probing] {
		probing--;
	};
	return Bind(argument, depth);
}

vector<bool> ExpressionBinder::MacroArgumentsBindInPlace(FunctionExpression &function,
                                                         ScalarMacroCatalogEntry &macro_func,
                                                         vector<std::optional<MacroArgumentScan>> &scans) {
	vector<bool> result;
	const bool typed = absl::c_any_of(macro_func.macros, [](const unique_ptr<MacroFunction> &macro) {
		return absl::c_any_of(macro->types,
		                      [](const LogicalType &type) { return type.id() != LogicalTypeId::UNKNOWN; });
	});
	if (!typed) {
		return result;
	}
	auto &arguments = function.GetArgumentsMutable();
	result.reserve(arguments.size());
	idx_t position = 0;
	for (idx_t i = 0; i < arguments.size(); i++) {
		auto &expression = *arguments[i].GetExpressionMutable();
		const bool named = arguments[i].HasName();
		bool in_place = true;
		for (auto &macro : macro_func.macros) {
			auto &macro_def = macro->Cast<ScalarMacroFunction>();
			Identifier parameter;
			if (named) {
				parameter = arguments[i].GetName();
			} else if (position < macro_def.parameters.size()) {
				parameter = macro_def.parameters[position]->Cast<ColumnRefExpression>().GetColumnName();
			} else {
				continue;
			}
			auto &use = GetMacroBodyUse(macro_def, macro_func.name);
			auto entry = use.parameters.find(parameter);
			if (entry == use.parameters.end()
			        ? named
			        : entry->second.caller_aggregated ||
			              (!entry->second.shareable && !macro_def.query_body && !use.subquery)) {
				in_place = false;
				break;
			}
		}
		if (in_place) {
			auto &scan = ScanMacroArgument(expression, scans[i]);
			in_place = !scan.blocked && !scan.set_returning && !scan.subquery;
		}
		if (!named) {
			position++;
		}
		result.push_back(in_place);
	}
	return result;
}

void ExpressionBinder::ReplaceMacroParametersInLambda(FunctionExpression &function,
                                                      vector<identifier_set_t> &lambda_params,
                                                      optional_ptr<MacroCall> call, bool in_query) {
	for (auto &child : function.GetArgumentsMutable()) {
		if (child.GetExpression().GetExpressionClass() != ExpressionClass::LAMBDA) {
			ReplaceMacroParameters(child.GetExpressionMutable(), lambda_params, call, in_query);
			continue;
		}

		// Special-handling for LHS lambda parameters.
		// We do not replace them, and we add them to the lambda_params vector.
		auto &lambda_expr = child.GetExpressionMutable()->Cast<LambdaExpression>();
		string error_message;
		auto column_ref_expressions = lambda_expr.ExtractColumnRefExpressions(error_message);

		// The LHS is not a valid lambda parameter list, or a single-arrow LHS
		// names a macro parameter: this arrow is a JSON extract, not a lambda.
		bool treat_as_json_extract = !error_message.empty();
		if (!treat_as_json_extract && lambda_expr.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
			for (const auto &column_ref_expr : column_ref_expressions) {
				const auto &column_ref = column_ref_expr.get().Cast<ColumnRefExpression>();
				if (!column_ref.IsQualified() && macro_binding->HasMatchingBinding(column_ref.GetColumnName())) {
					treat_as_json_extract = true;
					break;
				}
			}
		}
		if (treat_as_json_extract) {
			// Possibly a JSON function, replace both LHS and RHS.
			ReplaceMacroParameters(lambda_expr.LeftMutable(), lambda_params, call, in_query);
			ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params, call, in_query);
			continue;
		}

		// Push the lambda parameter names of this level.
		lambda_params.emplace_back();
		for (const auto &column_ref_expr : column_ref_expressions) {
			const auto &column_ref = column_ref_expr.get().Cast<ColumnRefExpression>();
			lambda_params.back().emplace(column_ref.GetName());
		}

		// Only replace in the RHS of the expression.
		ReplaceMacroParameters(lambda_expr.RightMutable(), lambda_params, call, in_query);

		lambda_params.pop_back();
	}
}

void ExpressionBinder::UnfoldParameterDotCall(FunctionExpression &function, DummyBinding &parameters) {
	auto &name = function.GetQualifiedName();
	if (name.Schema().empty() || !parameters.HasMatchingBinding(name.Schema())) {
		return;
	}
	vector<Identifier> column;
	if (!name.Catalog().empty()) {
		if (name.Catalog() != parameters.dummy_name) {
			return;
		}
		column.push_back(name.Catalog());
	}
	column.push_back(name.Schema());
	if (GetCatalogEntry(AclMode::NoRights, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, name),
	                    OnEntryNotFound::RETURN_NULL)) {
		return;
	}
	QualifiedName unqualified(name.Name());
	if (!GetCatalogEntry(AclMode::NoRights, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, unqualified),
	                     OnEntryNotFound::RETURN_NULL)) {
		return;
	}
	unique_ptr<ParsedExpression> parameter = make_uniq<ColumnRefExpression>(std::move(column));
	auto &arguments = function.GetArgumentsMutable();
	arguments.insert(arguments.begin(), std::move(parameter));
	function.SetQualifiedName(std::move(unqualified));
}

idx_t ExpressionBinder::MacroParameterReferenceFor(MacroCall &call, const ColumnRefExpression &colref, idx_t names) {
	auto index = macro_binding->GetBindingIndex(colref.ColumnNames()[names - 1]);
	if (call.references.empty()) {
		call.references.resize(2 * macro_binding->GetColumnNames().size());
	}
	auto &reference = call.references[index * 2 + names - 1];
	if (!reference.IsValid()) {
		auto argument = (*macro_binding->arguments)[index]->Copy();
		MaterializeMacroParameters(argument);
		auto &parameters = binder.global_binder_state->macro_parameters;
		reference = parameters.size();
		parameters.push_back(MacroParameterReference {std::move(argument), call.caller, names});
	}
	return reference.GetIndex();
}

void ExpressionBinder::MaterializeMacroParameters(unique_ptr<ParsedExpression> &expr) {
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		return;
	case ExpressionClass::COLUMN_REF: {
		auto &column = expr->Cast<ColumnRefExpression>();
		if (!column.MacroParameter().IsValid()) {
			return;
		}
		if (ResolveMacroParameter(column).found) {
			column.SetMacroParameter(optional_idx());
		} else {
			expr = MacroParameterArgument(column);
		}
		return;
	}
	default:
		ParsedExpressionIterator::EnumerateChildren(
		    *expr, [&](unique_ptr<ParsedExpression> &child) { MaterializeMacroParameters(child); });
		return;
	}
}

void ExpressionBinder::ReplaceMacroParameters(unique_ptr<ParsedExpression> &expr,
                                              vector<identifier_set_t> &lambda_params, optional_ptr<MacroCall> call,
                                              bool in_query) {
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		// If the expression is a column reference, we replace it with its argument.
		auto &col_ref = expr->Cast<ColumnRefExpression>();
		if (col_ref.MacroParameter().IsValid() || IsLambdaParameter(lambda_params, col_ref)) {
			return;
		}
		if (call && in_query) {
			auto position = ParameterPosition(col_ref, *macro_binding);
			if (position.IsValid()) {
				col_ref.SetMacroParameter(MacroParameterReferenceFor(*call, col_ref, position.GetIndex() + 1));
			}
			return;
		}

		bool bind_macro_parameter = false;
		if (col_ref.IsQualified()) {
			// the table qualifier is the component directly before the column name
			auto &names = col_ref.ColumnNames();
			if (names[names.size() - 2].StartsWith(DummyBinding::DUMMY_NAME)) {
				bind_macro_parameter = true;
			}
		} else {
			bind_macro_parameter = macro_binding->HasMatchingBinding(col_ref.GetColumnName());
		}

		if (bind_macro_parameter) {
			D_ASSERT(macro_binding->HasMatchingBinding(col_ref.GetColumnName()));
			auto &argument = (*macro_binding->arguments)[macro_binding->GetBindingIndex(col_ref.GetColumnName())];
			if (!argument) {
				return;
			}
			if (call && col_ref.IsQualified() && ComparesAsRow(*argument)) {
				col_ref.SetMacroParameter(MacroParameterReferenceFor(*call, col_ref, col_ref.ColumnNames().size()));
				return;
			}
			expr = macro_binding->ParamToArg(col_ref);
		}
		return;
	}
	case ExpressionClass::FUNCTION: {
		// Special-handling for lambdas, which are inside function expressions.
		auto &function = expr->Cast<FunctionExpression>();
		if (call && in_query) {
			UnfoldParameterDotCall(function, *macro_binding);
		}
		if (function.IsLambdaFunction() && LookupMacroFunction(function).kind != MacroFunctionKind::AGGREGATE) {
			return ReplaceMacroParametersInLambda(function, lambda_params, call, in_query);
		}
		break;
	}
	case ExpressionClass::SUBQUERY: {
		auto &sq = (expr->Cast<SubqueryExpression>()).Subquery();
		ParsedExpressionIterator::EnumerateQueryNodeChildren(*sq->node, [&](unique_ptr<ParsedExpression> &child) {
			ReplaceMacroParameters(child, lambda_params, call, true);
		});
		break;
	}
	default:
		break;
	}

	ParsedExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<ParsedExpression> &child) {
		ReplaceMacroParameters(child, lambda_params, call, in_query);
	});
}

// Find aggregate expression children
void ExpressionBinder::FindAggregateExprs(ParsedExpression &expr, vector<reference<FunctionExpression>> &exprs) {
	if (expr.GetExpressionType() == ExpressionType::FUNCTION) {
		auto &fn_expr = expr.Cast<FunctionExpression>();

		// Look up the function in the catalog, check to see if it is actually an aggregate function
		EntryLookupInfo fn_entry(CatalogType::AGGREGATE_FUNCTION_ENTRY, fn_expr.GetQualifiedName());
		auto entry = GetCatalogEntry(AclMode::NoRights, fn_entry, OnEntryNotFound::RETURN_NULL);

		if (entry && entry->type == CatalogType::AGGREGATE_FUNCTION_ENTRY) {
			exprs.push_back(fn_expr);
			return;
		}
	}

	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](ParsedExpression &child) { FindAggregateExprs(child, exprs); });
}

static bool ApplyWindowToMacroAggregate(unique_ptr<ParsedExpression> &expr, FunctionExpression &agg_fn_expr,
                                        unique_ptr<ParsedExpression> &window) {
	if (expr.get() != &agg_fn_expr) {
		for (auto &child : expr->ChildrenMutable()) {
			if (ApplyWindowToMacroAggregate(child, agg_fn_expr, window)) {
				return true;
			}
		}
		return false;
	}

	// Transfer the macro function attributes
	auto &window_expr = window->Cast<WindowExpression>();
	window_expr.SetQualifiedName(agg_fn_expr.GetQualifiedName());
	window_expr.GetArgumentsMutable().clear();
	for (auto &arg : agg_fn_expr.GetArgumentsMutable()) {
		window_expr.GetArgumentsMutable().push_back(std::move(arg));
	}
	if (!window_expr.Distinct()) {
		window_expr.DistinctMutable() = agg_fn_expr.Distinct();
	}
	if (window_expr.Filter() && agg_fn_expr.Filter()) {
		// Two FILTER clauses: combine
		window_expr.FilterMutable() =
		    make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(window_expr.FilterMutable()),
		                                     std::move(agg_fn_expr.FilterMutable()));
	} else if (agg_fn_expr.Filter()) {
		//	One FILTER from the MACRO
		window_expr.FilterMutable() = std::move(agg_fn_expr.FilterMutable());
	}
	if (agg_fn_expr.OrderBy()) {
		auto &body_orders = agg_fn_expr.OrderByMutable()->orders;
		auto &orders = window_expr.ArgOrdersMutable();
		orders.insert(orders.end(), std::make_move_iterator(body_orders.begin()),
		              std::make_move_iterator(body_orders.end()));
	}

	// Replace the aggregate expression with the new window expression
	expr = std::move(window);
	return true;
}

void ExpressionBinder::ScanMacroArgument(ParsedExpression &argument, MacroArgumentScan &scan) {
	switch (argument.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &column = argument.Cast<ColumnRefExpression>();
		if (column.MacroParameter().IsValid()) {
			ScanMacroArgument(
			    *binder.global_binder_state->macro_parameters[column.MacroParameter().GetIndex()].argument, scan);
		}
		auto bound = FindBoundArgument(column, binder.global_binder_state->bound_macro_arguments);
		if (bound && IsFoldedValue(*bound)) {
			return;
		}
		scan.constant = false;
		scan.is_volatile |= bound && bound->IsVolatile();
		scan.names.insert(column.ColumnNames()[0]);
		return;
	}
	case ExpressionClass::LAMBDA_REF:
	case ExpressionClass::POSITIONAL_REFERENCE:
		scan.constant = false;
		return;
	case ExpressionClass::PARAMETER:
		scan.constant = false;
		scan.has_parameter = true;
		return;
	case ExpressionClass::SUBQUERY: {
		scan.constant = false;
		scan.lambda_body = false;
		scan.subquery = true;
		auto &subquery = argument.Cast<SubqueryExpression>().SubqueryMutable();
		ParsedExpressionIterator::EnumerateQueryNodeChildren(*subquery->node, [&](unique_ptr<ParsedExpression> &child) {
			if (!scan.blocked) {
				ScanMacroArgument(*child, scan);
			}
		});
		break;
	}
	case ExpressionClass::WINDOW:
		scan.constant = false;
		scan.lambda_body = false;
		break;
	case ExpressionClass::STAR:
		scan.blocked = true;
		scan.lambda_body = false;
		return;
	case ExpressionClass::FUNCTION: {
		auto lookup = LookupMacroFunction(argument.Cast<FunctionExpression>());
		switch (lookup.kind) {
		case MacroFunctionKind::FUNCTION:
			break;
		case MacroFunctionKind::VOLATILE_FUNCTION:
			scan.constant = false;
			scan.is_volatile = true;
			break;
		case MacroFunctionKind::MACRO:
			for (auto &overload : lookup.macro->macros) {
				auto &overload_use = GetMacroBodyUse(overload->Cast<ScalarMacroFunction>(), lookup.macro->name);
				scan.is_volatile |= overload_use.is_volatile;
				scan.lambda_body &= overload_use.lambda_body;
				scan.subquery |= overload_use.subquery;
				scan.constant &= !overload_use.is_volatile && !overload_use.subquery;
			}
			break;
		case MacroFunctionKind::AGGREGATE:
			scan.constant = false;
			scan.lambda_body = false;
			break;
		case MacroFunctionKind::SET_RETURNING:
			scan.constant = false;
			scan.lambda_body = false;
			scan.set_returning = true;
			break;
		case MacroFunctionKind::OTHER:
			scan.blocked = true;
			scan.lambda_body = false;
			return;
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(argument, [&](ParsedExpression &child) {
		if (!scan.blocked) {
			ScanMacroArgument(child, scan);
		}
	});
}

const MacroArgumentScan &ExpressionBinder::ScanMacroArgument(ParsedExpression &argument,
                                                             std::optional<MacroArgumentScan> &scan) {
	if (!scan) {
		ScanMacroArgument(argument, scan.emplace());
	}
	return *scan;
}

bool ExpressionBinder::IsSetReturningFunction(const FunctionExpression &function) {
	auto lookup = LookupMacroFunction(function);
	if (lookup.kind == MacroFunctionKind::MACRO) {
		return absl::c_any_of(lookup.macro->macros, [&](const unique_ptr<MacroFunction> &overload) {
			return GetMacroBodyUse(overload->Cast<ScalarMacroFunction>(), lookup.macro->name).set_returning_levels > 0;
		});
	}
	auto &name = function.FunctionName();
	if (IsUnnestFunction(name) || IsSelectListSetReturningFunction(name)) {
		return true;
	}
	if (GetCatalogEntry(AclMode::NoRights,
	                    EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedName()),
	                    OnEntryNotFound::RETURN_NULL)) {
		return false;
	}
	return GetCatalogEntry(AclMode::NoRights,
	                       EntryLookupInfo(CatalogType::TABLE_FUNCTION_ENTRY, function.GetQualifiedName()),
	                       OnEntryNotFound::RETURN_NULL) != nullptr;
}

bool ExpressionBinder::HasSetReturningFunction(const ParsedExpression &expr) {
	return SetReturningLevels(expr) > 0;
}

idx_t ExpressionBinder::SetReturningLevels(const ParsedExpression &expr) {
	idx_t levels = 0;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto lookup = LookupMacroFunction(function);
		switch (lookup.kind) {
		case MacroFunctionKind::AGGREGATE:
			return 0;
		case MacroFunctionKind::MACRO:
			for (auto &overload : lookup.macro->macros) {
				auto &overload_use = GetMacroBodyUse(overload->Cast<ScalarMacroFunction>(), lookup.macro->name);
				levels = MaxValue(levels, overload_use.set_returning_levels);
			}
			break;
		case MacroFunctionKind::SET_RETURNING:
			levels = UnnestsSeveralLevels(function) ? 2 : 1;
			break;
		case MacroFunctionKind::OTHER:
			levels = IsSetReturningFunction(function) ? 1 : 0;
			break;
		case MacroFunctionKind::FUNCTION:
		case MacroFunctionKind::VOLATILE_FUNCTION:
			break;
		}
		break;
	}
	case ExpressionClass::WINDOW:
		return 0;
	case ExpressionClass::LAMBDA:
		if (expr.Cast<LambdaExpression>().GetLambdaSyntaxType() == LambdaSyntaxType::LAMBDA_KEYWORD) {
			return 0;
		}
		break;
	default:
		break;
	}
	idx_t argument_levels = 0;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		argument_levels = MaxValue(argument_levels, SetReturningLevels(child));
	});
	return levels + argument_levels;
}

bool ExpressionBinder::InlineSqlFunctionBody(ScalarMacroFunction &function) {
	if (!function.query_body) {
		return false;
	}
	auto select = SingleItemSelect(*function.expression);
	if (!select) {
		return false;
	}
	auto &item = select->select_list[0];
	bool blocked = false;
	for (auto expression_class : {ExpressionClass::WINDOW, ExpressionClass::STAR, ExpressionClass::SUBQUERY}) {
		ParsedExpressionIterator::VisitExpressionClass(*item, expression_class,
		                                               [&](const ParsedExpression &) { blocked = true; });
	}
	if (blocked || HasSetReturningFunction(*item)) {
		return false;
	}
	vector<reference<FunctionExpression>> aggregates;
	FindAggregateExprs(*item, aggregates);
	if (!aggregates.empty()) {
		return false;
	}
	auto result = std::move(item);
	result->ClearAlias();
	function.expression = std::move(result);
	function.query_body = false;
	function.inlined_select = true;
	return true;
}

bool ExpressionBinder::ReturnsAtMostOneRow(SelectNode &node, bool from_parameters_only) {
	if (absl::c_any_of(node.select_list,
	                   [&](const unique_ptr<ParsedExpression> &item) { return HasSetReturningFunction(*item); })) {
		return false;
	}
	if (from_parameters_only) {
		return true;
	}
	if (!node.groups.group_expressions.empty() || !node.groups.grouping_sets.empty() ||
	    node.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return false;
	}
	bool blocked = false;
	bool has_aggregate = false;
	for (auto &item : node.select_list) {
		ParsedExpressionIterator::VisitExpressionClass(*item, ExpressionClass::WINDOW,
		                                               [&](const ParsedExpression &) { blocked = true; });
		vector<reference<FunctionExpression>> aggregates;
		FindAggregateExprs(*item, aggregates);
		has_aggregate = has_aggregate || !aggregates.empty();
	}
	return has_aggregate && !blocked;
}

void ExpressionBinder::ExpandSqlFunctionBody(DummyBinding &binding, vector<unique_ptr<ParsedExpression>> &arguments,
                                             unique_ptr<ParsedExpression> &expr,
                                             optional_ptr<const ExpressionBinder> caller) {
	vector<bool> lifted(arguments.size(), true);
	for (idx_t i = 0; BindsValues() && i < arguments.size(); i++) {
		MacroArgumentScan scan;
		ScanMacroArgument(*arguments[i], scan);
		if (scan.blocked || !scan.constant) {
			continue;
		}
		auto parsed = arguments[i]->Copy();
		ErrorData error;
		auto bound = BindChild(parsed, 0, error);
		if (bound && FoldMacroValue(bound, MAX_ARGUMENT_LITERAL_SIZE)) {
			arguments[i] = RegisterMacroArgument(std::move(bound));
			lifted[i] = false;
		}
	}
	ExpandSubqueryArguments(binding, arguments, lifted, expr, true, caller);
}

bool ExpressionBinder::BindsValues() const {
	return binder.GetBindingMode() == BindingMode::STANDARD_BINDING || binder.GetBindingMode() == BindingMode::PREPARE;
}

vector<bool> ExpressionBinder::BindSubqueryBodyArguments(const MacroBodyUse &use, DummyBinding &binding,
                                                         vector<unique_ptr<ParsedExpression>> &arguments,
                                                         vector<std::optional<MacroArgumentScan>> &scans,
                                                         vector<unique_ptr<Expression>> &prebound, idx_t depth) {
	auto &names = binding.GetColumnNames();
	vector<bool> values(arguments.size(), false);
	for (idx_t i = 0; i < arguments.size(); i++) {
		auto parameter = use.parameters.find(names[i]);
		D_ASSERT(parameter != use.parameters.end());
		auto &argument = arguments[i];
		const auto argument_class = argument->GetExpressionClass();
		const bool aggregated = parameter->second.caller_aggregated;
		if (parameter->second.references == 0 || (aggregated && parameter->second.caller_plain) ||
		    (argument_class != ExpressionClass::COLUMN_REF && argument_class != ExpressionClass::FUNCTION &&
		     IsTrivialMacroArgument(*argument, *binder.global_binder_state))) {
			continue;
		}
		auto &scan = ScanMacroArgument(*argument, scans[i]);
		if (scan.blocked || scan.has_parameter) {
			continue;
		}
		const bool in_place =
		    parameter->second.needs_constant && (!scan.is_volatile || parameter->second.EvaluatedOnce());
		if (scan.subquery) {
			if (!in_place && ResolvesInScope(*argument)) {
				LiftCallerExpressions(argument, depth);
				values[i] = true;
			}
			continue;
		}
		unique_ptr<Expression> bound;
		if (prebound[i]) {
			bound = std::move(prebound[i]);
		} else {
			ErrorData error;
			bound = aggregated ? BindAggregateInput(*argument, depth, error)
			                   : BindSubqueryArgument(*argument, depth, error);
			if (!bound) {
				continue;
			}
		}
		if (ContainsBoundSubquery(*bound)) {
			values[i] = !in_place;
			continue;
		}
		FoldMacroValue(bound, MAX_ARGUMENT_LITERAL_SIZE);
		values[i] = !aggregated && bound->IsVolatile() && !parameter->second.EvaluatedOnce();
		argument = RegisterMacroArgument(std::move(bound));
	}
	if (use.set_returning_levels > 0) {
		values.assign(values.size(), false);
	}
	return values;
}

bool ExpressionBinder::FoldMacroValue(unique_ptr<Expression> &bound, idx_t max_size) {
	if (IsFoldedValue(*bound)) {
		return true;
	}
	Value value;
	if (!bound->IsFoldable() || !ExpressionExecutor::TryEvaluateFoldable(context, *bound, value, max_size)) {
		return false;
	}
	binder.TrackStability(bound->GetStability());
	const auto type = bound->GetReturnType();
	bound = BoundCastExpression::AddCastToType(binder, make_uniq<BoundConstantExpression>(std::move(value)), type);
	return true;
}

bool ExpressionBinder::IsScalarArgument(ParsedExpression &argument) {
	if (argument.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &column = argument.Cast<ColumnRefExpression>();
		if (column.MacroParameter().IsValid()) {
			auto &value = *binder.global_binder_state->macro_parameters[column.MacroParameter().GetIndex()].argument;
			return !value.HasParameter() && !ResolveMacroParameter(column).found && IsScalarArgument(value);
		}
		auto bound = FindBoundArgument(column, binder.global_binder_state->bound_macro_arguments);
		return bound && IsFoldedValue(*bound);
	}
	if (argument.IsScalar()) {
		return true;
	}
	bool has_children = false;
	bool scalar = argument.GetExpressionClass() != ExpressionClass::SUBQUERY;
	ParsedExpressionIterator::EnumerateChildren(argument, [&](ParsedExpression &child) {
		has_children = true;
		scalar = scalar && IsScalarArgument(child);
	});
	return has_children && scalar;
}

unique_ptr<ParsedExpression> ExpressionBinder::RegisterMacroArgument(unique_ptr<Expression> bound) {
	auto &bound_arguments = binder.global_binder_state->bound_macro_arguments;
	Identifier name("0_macro_bound_" + to_string(bound_arguments.size()));
	bound_arguments.emplace(name, BoundMacroArgument {std::move(bound), *this});
	return ColumnRefExpression::MacroArgument(std::move(name));
}

bool ExpressionBinder::ResolvesInScope(ParsedExpression &argument) {
	switch (argument.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		return true;
	case ExpressionClass::COLUMN_REF: {
		auto &column = argument.Cast<ColumnRefExpression>();
		return IsArgumentReference(column) || column.MacroParameter().IsValid() ||
		       ResolveColumn(column, 0, false).found;
	}
	default:
		break;
	}
	bool resolves = true;
	ParsedExpressionIterator::EnumerateChildren(
	    argument, [&](ParsedExpression &child) { resolves = resolves && ResolvesInScope(child); });
	return resolves;
}

void ExpressionBinder::LiftCallerExpressions(unique_ptr<ParsedExpression> &expr, idx_t depth) {
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		return;
	case ExpressionClass::WINDOW:
		break;
	case ExpressionClass::FUNCTION:
		if (LookupMacroFunction(expr->Cast<FunctionExpression>()).kind == MacroFunctionKind::SET_RETURNING) {
			break;
		}
		[[fallthrough]];
	default:
		if (!MatchesGroup(*expr)) {
			ParsedExpressionIterator::EnumerateChildren(
			    *expr, [&](unique_ptr<ParsedExpression> &child) { LiftCallerExpressions(child, depth); });
			return;
		}
		break;
	}
	ErrorData error;
	auto bound = BindSubqueryArgument(*expr, depth, error);
	if (!bound) {
		error.Throw();
	}
	expr = RegisterMacroArgument(std::move(bound));
}

unique_ptr<Expression> ExpressionBinder::BindSubqueryArgument(const ParsedExpression &argument, idx_t depth,
                                                              ErrorData &error) {
	const bool binding_argument = binding_subquery_argument;
	binding_subquery_argument = true;
	absl::Cleanup restore = [&] {
		binding_subquery_argument = binding_argument;
	};
	auto parsed = argument.Copy();
	return BindChild(parsed, depth, error);
}

unique_ptr<Expression> ExpressionBinder::BindAggregateInput(const ParsedExpression &input, idx_t depth,
                                                            ErrorData &error) {
	return BindSubqueryArgument(input, depth, error);
}

void ExpressionBinder::BindInCaller(unique_ptr<ParsedExpression> &expr, idx_t depth, bool aggregated) {
	if (!expr || BindsAnywhere(*expr)) {
		return;
	}
	ErrorData error;
	auto bound = aggregated ? BindAggregateInput(*expr, depth, error) : BindSubqueryArgument(*expr, depth, error);
	if (!bound) {
		error.Throw();
	}
	expr = RegisterMacroArgument(std::move(bound));
}

bool ExpressionBinder::BindsAnywhere(const ParsedExpression &argument) {
	switch (argument.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
		return IsArgumentReference(argument.Cast<ColumnRefExpression>());
	case ExpressionClass::CONSTANT:
	case ExpressionClass::PARAMETER:
	case ExpressionClass::LAMBDA_REF:
	case ExpressionClass::DEFAULT:
	case ExpressionClass::CAST:
	case ExpressionClass::COLLATE:
	case ExpressionClass::COMPARISON:
	case ExpressionClass::CONJUNCTION:
	case ExpressionClass::OPERATOR:
	case ExpressionClass::BETWEEN:
	case ExpressionClass::CASE:
		break;
	default:
		return false;
	}
	bool anywhere = true;
	ParsedExpressionIterator::EnumerateChildren(
	    argument, [&](const ParsedExpression &child) { anywhere = anywhere && BindsAnywhere(child); });
	return anywhere;
}

bool ExpressionBinder::BindAnywhere(const vector<unique_ptr<ParsedExpression>> &arguments) {
	return absl::c_all_of(arguments,
	                      [&](const unique_ptr<ParsedExpression> &argument) { return BindsAnywhere(*argument); });
}

void ExpressionBinder::FoldArguments(vector<unique_ptr<ParsedExpression>> &arguments) {
	for (auto &argument : arguments) {
		if (BindsAnywhere(*argument) || argument->HasParameter() || !IsScalarArgument(*argument)) {
			continue;
		}
		ErrorData error;
		auto bound = BindSubqueryArgument(*argument, 0, error);
		if (bound && FoldMacroValue(bound, MAX_ARGUMENT_LITERAL_SIZE)) {
			argument = RegisterMacroArgument(std::move(bound));
		}
	}
}

unique_ptr<TableRef> ExpressionBinder::LiftArguments(const Identifier &alias, const MacroFunction &overload,
                                                     idx_t positional, DummyBinding &binding,
                                                     vector<unique_ptr<ParsedExpression>> &arguments,
                                                     vector<FunctionArgument> &call_arguments) {
	auto &names = binding.GetColumnNames();
	vector<Identifier> value_names;
	vector<unique_ptr<ParsedExpression>> values;
	for (idx_t i = 0; i < arguments.size(); i++) {
		value_names.emplace_back("0_" + names[i].GetIdentifierName());
		auto value = std::move(arguments[i]);
		for (idx_t parameter = 0; parameter < overload.types.size(); parameter++) {
			if (overload.parameters[parameter]->Cast<ColumnRefExpression>().GetColumnName() == names[i] &&
			    overload.types[parameter].id() != LogicalTypeId::UNKNOWN) {
				value = make_uniq<CastExpression>(overload.types[parameter], std::move(value));
			}
		}
		values.push_back(std::move(value));
		auto column = ColumnRefExpression::MacroArgument(value_names.back(), alias);
		if (i < positional) {
			call_arguments.emplace_back(std::move(column));
		} else {
			call_arguments.emplace_back(names[i], std::move(column));
		}
	}
	return ValuesTable(alias, value_names, std::move(values));
}

unique_ptr<TableRef> ExpressionBinder::BindTableMacroArguments(QueryNode &body, DummyBinding &binding,
                                                               vector<unique_ptr<ParsedExpression>> &arguments) {
	auto &names = binding.GetColumnNames();
	MacroBodyUse use;
	for (auto &name : names) {
		use.parameters[name];
	}
	vector<identifier_set_t> lambda_params;
	AnalyzeMacroQuery(body, MacroEvaluation::ONCE, lambda_params, binding, use);
	const Identifier alias(DummyBinding::VALUES_NAME + to_string(binder.global_binder_state->shared_macro_arguments++));
	vector<Identifier> value_names;
	vector<unique_ptr<ParsedExpression>> values;
	for (idx_t i = 0; i < arguments.size(); i++) {
		auto &argument = arguments[i];
		auto &parameter = use.parameters[names[i]];
		if (parameter.references == 0 || parameter.EvaluatedOnce() || argument->HasParameter() ||
		    IsTrivialMacroArgument(*argument, *binder.global_binder_state)) {
			continue;
		}
		MacroArgumentScan scan;
		ScanMacroArgument(*argument, scan);
		if (scan.has_parameter || (parameter.references == 1 && !scan.is_volatile)) {
			continue;
		}
		auto parsed = argument->Copy();
		ErrorData error;
		auto bound = BindChild(parsed, 0, error);
		if (!bound) {
			continue;
		}
		if (FoldMacroValue(bound, MAX_ARGUMENT_LITERAL_SIZE)) {
			argument = RegisterMacroArgument(std::move(bound));
			continue;
		}
		if (parameter.needs_constant && !bound->IsVolatile()) {
			continue;
		}
		value_names.emplace_back("0_" + names[i].GetIdentifierName());
		values.push_back(std::move(argument));
		argument = ColumnRefExpression::MacroArgument(value_names.back(), alias);
	}
	if (values.empty()) {
		return nullptr;
	}
	return ValuesTable(alias, value_names, std::move(values));
}

unique_ptr<Expression> ExpressionBinder::BindMacroArgument(const BoundMacroArgument &argument) {
	auto result = argument.expression->Copy();
	for (idx_t scope = 1; scope < ScopeCount(); scope++) {
		if (&ScopeAt(scope) == argument.owner.get()) {
			D_ASSERT(!ContainsBoundSubquery(*result));
			result = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
			    std::move(result),
			    [&](const BoundColumnRefExpression &colref) { return colref.WithDepth(colref.Depth() + scope); });
			break;
		}
	}
	ExtractCorrelatedExpressions(binder, *result);
	return result;
}

void ExpressionBinder::ExpandSubqueryArguments(DummyBinding &binding, vector<unique_ptr<ParsedExpression>> &arguments,
                                               const vector<bool> &bound_once, unique_ptr<ParsedExpression> &expr,
                                               bool sql_function, optional_ptr<const ExpressionBinder> caller) {
	const Identifier alias(DummyBinding::VALUES_NAME + to_string(binder.global_binder_state->shared_macro_arguments++));
	auto &names = binding.GetColumnNames();
	vector<Identifier> value_names;
	vector<unique_ptr<ParsedExpression>> values;
	for (idx_t i = 0; i < arguments.size(); i++) {
		if (!bound_once[i]) {
			continue;
		}
		value_names.emplace_back("0_" + names[i].GetIdentifierName());
		values.push_back(std::move(arguments[i]));
		arguments[i] = ColumnRefExpression::MacroArgument(value_names.back(), alias);
	}
	macro_binding = &binding;
	vector<identifier_set_t> lambda_params;
	MacroCall call {caller, {}};
	ReplaceMacroParameters(expr, lambda_params, call);
	if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
		const auto subquery_type = expr->Cast<SubqueryExpression>().GetSubqueryType();
		if (subquery_type == SubqueryType::SCALAR || subquery_type == SubqueryType::EXISTS) {
			AddSqlFunctionParameters(expr, alias, value_names, std::move(values), sql_function);
			return;
		}
	}
	auto node = make_uniq<SelectNode>();
	node->select_list.push_back(std::move(expr));
	node->from_table = ValuesTable(alias, value_names, std::move(values));
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	auto subquery = make_uniq<SubqueryExpression>();
	subquery->GetSubqueryTypeMutable() = SubqueryType::SCALAR;
	subquery->SubqueryMutable() = std::move(statement);
	subquery->SetPerCall();
	expr = std::move(subquery);
}

void ExpressionBinder::AddSqlFunctionParameters(unique_ptr<ParsedExpression> &expr, const Identifier &alias,
                                                const vector<Identifier> &names,
                                                vector<unique_ptr<ParsedExpression>> arguments, bool sql_function) {
	auto has_limit = [](const QueryNode &query) {
		return absl::c_any_of(query.modifiers, [](const unique_ptr<ResultModifier> &modifier) {
			return modifier->type == ResultModifierType::LIMIT_MODIFIER ||
			       modifier->type == ResultModifierType::LEGACY_LIMIT_PERCENT_MODIFIER;
		});
	};
	auto add_limit = [](QueryNode &query) {
		auto limit = make_uniq<LimitModifier>();
		limit->limit = ConstantExpression::Integer(1);
		query.modifiers.push_back(std::move(limit));
	};
	auto wrap = [](unique_ptr<QueryNode> &query) -> SelectNode & {
		auto inner = make_uniq<SelectStatement>();
		inner->node = std::move(query);
		auto wrapper = make_uniq<SelectNode>();
		wrapper->select_list.push_back(make_uniq<StarExpression>());
		wrapper->from_table = make_uniq<SubqueryRef>(std::move(inner));
		auto &result = *wrapper;
		query = std::move(wrapper);
		return result;
	};
	auto &body = expr->Cast<SubqueryExpression>().SubqueryMutable()->node;
	bool first_row = !sql_function;
	if (body->type != QueryNodeType::SELECT_NODE) {
		if (sql_function && !has_limit(*body)) {
			add_limit(*body);
			first_row = true;
		}
		wrap(body);
	}
	auto &node = body->Cast<SelectNode>();
	const bool from_parameters_only = !node.from_table || node.from_table->type == TableReferenceType::EMPTY_FROM;
	if (!first_row && !ReturnsAtMostOneRow(node, from_parameters_only)) {
		if (has_limit(node)) {
			wrap(body);
		}
		add_limit(*body);
	}
	if (arguments.empty()) {
		return;
	}
	auto parameters_ref = ValuesTable(alias, names, std::move(arguments));
	auto exclude_parameters = [&](SelectNode &select) {
		for (auto &item : select.select_list) {
			if (item->GetExpressionClass() != ExpressionClass::STAR) {
				continue;
			}
			auto &star = item->Cast<StarExpression>();
			if (!star.RelationName().empty()) {
				continue;
			}
			for (auto &name : names) {
				star.ExcludeListMutable().insert(QualifiedColumnName(alias, name));
			}
		}
	};
	bool outside = MayAggregate(node);
	auto is_parameter = [&](const ColumnRefExpression &column) {
		auto &column_names = column.ColumnNames();
		return column_names.size() > 1 && column_names[column_names.size() - 2] == alias;
	};
	auto find_parameters = [&](unique_ptr<ParsedExpression> &child) {
		outside = outside || ReferencesColumn(child, [&](const ColumnRefExpression &column) {
			          if (!column.MacroParameter().IsValid()) {
				          return is_parameter(column);
			          }
			          auto &argument =
			              *binder.global_binder_state->macro_parameters[column.MacroParameter().GetIndex()].argument;
			          return argument.GetExpressionClass() == ExpressionClass::COLUMN_REF &&
			                 is_parameter(argument.Cast<ColumnRefExpression>());
		          });
	};
	for (auto &cte : node.cte_map.map) {
		ParsedExpressionIterator::EnumerateQueryNodeChildren(*cte.second->query_node, find_parameters);
	}
	if (!from_parameters_only) {
		ParsedExpressionIterator::EnumerateTableRefChildren(*node.from_table, find_parameters);
	}
	if (outside) {
		auto &wrapper = wrap(body);
		exclude_parameters(wrapper);
		auto join = make_uniq<JoinRef>(JoinRefType::CROSS);
		join->left = std::move(parameters_ref);
		join->right = std::move(wrapper.from_table);
		wrapper.from_table = std::move(join);
		return;
	}
	exclude_parameters(node);
	if (from_parameters_only) {
		node.from_table = std::move(parameters_ref);
		return;
	}
	auto join = make_uniq<JoinRef>(JoinRefType::CROSS);
	join->left = std::move(parameters_ref);
	join->right = std::move(node.from_table);
	node.from_table = std::move(join);
}

bool ExpressionBinder::MayAggregate(SelectNode &node) {
	if (!node.groups.group_expressions.empty() || !node.groups.grouping_sets.empty() || node.having ||
	    node.aggregate_handling != AggregateHandling::STANDARD_HANDLING) {
		return true;
	}
	bool found = false;
	std::function<void(ParsedExpression &)> visit = [&](ParsedExpression &expr) {
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::SUBQUERY:
			found = true;
			return;
		case ExpressionClass::FUNCTION: {
			auto lookup = LookupMacroFunction(expr.Cast<FunctionExpression>());
			if (lookup.kind == MacroFunctionKind::AGGREGATE || lookup.kind == MacroFunctionKind::SET_RETURNING ||
			    lookup.kind == MacroFunctionKind::OTHER) {
				found = true;
				return;
			}
			if (lookup.kind == MacroFunctionKind::MACRO) {
				for (auto &overload : lookup.macro->macros) {
					found =
					    found ||
					    !GetMacroBodyUse(overload->Cast<ScalarMacroFunction>(), lookup.macro->name).level_independent;
				}
			}
			break;
		}
		default:
			break;
		}
		if (!found) {
			ParsedExpressionIterator::EnumerateChildren(expr, visit);
		}
	};
	for (auto &item : node.select_list) {
		visit(*item);
	}
	if (node.qualify) {
		visit(*node.qualify);
	}
	ParsedExpressionIterator::EnumerateQueryNodeModifiers(node,
	                                                      [&](unique_ptr<ParsedExpression> &child) { visit(*child); });
	return found;
}

MacroEvaluation ExpressionBinder::ChildEvaluation(const ParsedExpression &expr, MacroEvaluation evaluation) {
	if (!RunsPerRow(evaluation)) {
		return evaluation;
	}
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::WINDOW:
		return MacroEvaluation::ONCE;
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		if (LookupMacroFunction(function).kind == MacroFunctionKind::AGGREGATE ||
		    (evaluation == MacroEvaluation::PER_PRODUCED_ROW && IsSetReturningFunction(function))) {
			return MacroEvaluation::ONCE;
		}
		return evaluation;
	}
	default:
		return evaluation;
	}
}

unique_ptr<Expression> ExpressionBinder::BindRowValue(const ParsedExpression &value, bool aggregate_input,
                                                      bool window_input, ErrorData &error) {
	return nullptr;
}

void ExpressionBinder::BindRowValues(unique_ptr<ParsedExpression> &expr, DummyBinding &binding,
                                     vector<std::optional<MacroArgumentScan>> &scans, const MacroBodyUse &use,
                                     MacroEvaluation evaluation, idx_t depth,
                                     optional_ptr<const ParsedExpression> window_aggregate) {
	if (depth > 0 || (lambda_bindings && !lambda_bindings->empty()) || inside_try ||
	    binder.global_binder_state->macro_type_probing > 0 || binder.IsBindingTrySubquery()) {
		return;
	}
	auto &names = binding.GetColumnNames();
	auto &arguments = *binding.arguments;
	const auto child_evaluation = ChildEvaluation(*expr, evaluation);
	vector<MacroBodyUse> child_uses;
	ParsedExpressionIterator::EnumerateChildren(*expr, [&](ParsedExpression &child) {
		if (child.GetExpressionClass() == ExpressionClass::SUBQUERY ||
		    child.GetExpressionClass() == ExpressionClass::LAMBDA) {
			return;
		}
		child_uses.emplace_back();
		auto &child_use = child_uses.back();
		for (auto &name : names) {
			child_use.parameters[name];
		}
		vector<identifier_set_t> lambda_params;
		AnalyzeMacroBody(child, true, false, false, child_evaluation, lambda_params, binding, child_use);
	});
	bool window_input = window_aggregate;
	ParsedExpressionIterator::VisitExpressionClass(*expr, ExpressionClass::WINDOW,
	                                               [&](const ParsedExpression &) { window_input = true; });
	vector<unique_ptr<ParsedExpression>> values(names.size());
	bool bound = false;
	for (idx_t i = 0; i < names.size(); i++) {
		auto &parameter = use.parameters.find(names[i])->second;
		if (parameter.references == 0 || parameter.EvaluatedOnce() || parameter.mixed_levels ||
		    IsTrivialMacroArgument(*arguments[i], *binder.global_binder_state)) {
			continue;
		}
		auto &scan = ScanMacroArgument(*arguments[i], scans[i]);
		if (!scan.is_volatile || !scan.lambda_body || scan.has_parameter || scan.blocked || scan.set_returning ||
		    scan.subquery) {
			continue;
		}
		const bool aggregate_input = !window_aggregate && parameter.aggregate_references > 0;
		if (aggregate_input && parameter.aggregate_references != parameter.references) {
			continue;
		}
		if (window_aggregate && parameter.aggregate_references > 0 && expr.get() != window_aggregate.get()) {
			continue;
		}
		if (absl::c_any_of(child_uses, [&](const MacroBodyUse &child_use) {
			    auto &child_parameter = child_use.parameters.find(names[i])->second;
			    return child_parameter.references == parameter.references && !child_parameter.EvaluatedOnce();
		    })) {
			continue;
		}
		ErrorData error;
		auto value = BindRowValue(*arguments[i], aggregate_input, window_input, error);
		if (!value) {
			continue;
		}
		values[i] = RegisterMacroArgument(std::move(value));
		bound = true;
	}
	if (!bound) {
		return;
	}
	auto outer_binding = macro_binding;
	binding.arguments = &values;
	macro_binding = &binding;
	vector<identifier_set_t> lambda_params;
	ReplaceMacroParameters(expr, lambda_params);
	macro_binding = outer_binding;
	binding.arguments = &arguments;
}

void ExpressionBinder::ShareVolatileArguments(unique_ptr<ParsedExpression> &expr, DummyBinding &binding,
                                              vector<std::optional<MacroArgumentScan>> &scans,
                                              MacroEvaluation evaluation, idx_t depth,
                                              optional_ptr<const ParsedExpression> window_aggregate) {
	if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY ||
	    expr->GetExpressionClass() == ExpressionClass::LAMBDA) {
		return;
	}
	auto &names = binding.GetColumnNames();
	auto &arguments = *binding.arguments;
	MacroBodyUse use;
	for (auto &name : names) {
		use.parameters[name];
	}
	vector<identifier_set_t> lambda_params;
	AnalyzeMacroBody(*expr, true, false, false, evaluation, lambda_params, binding, use);
	bool repeated = false;
	bool can_share = use.lambda_body && evaluation == MacroEvaluation::ONCE;
	vector<idx_t> shared_positions;
	for (idx_t i = 0; i < names.size(); i++) {
		auto &parameter = use.parameters[names[i]];
		if (parameter.references == 0 || IsTrivialMacroArgument(*arguments[i], *binder.global_binder_state)) {
			continue;
		}
		auto &scan = ScanMacroArgument(*arguments[i], scans[i]);
		const bool share = scan.is_volatile && !parameter.EvaluatedOnce();
		if (!share && scan.lambda_body) {
			continue;
		}
		repeated |= share;
		can_share =
		    can_share && parameter.shareable && !scan.blocked && !scan.set_returning && !IsCaptured(scan, parameter);
		shared_positions.push_back(i);
	}
	if (!repeated) {
		return;
	}
	if (!can_share) {
		BindRowValues(expr, binding, scans, use, evaluation, depth, window_aggregate);
		const auto child_evaluation = ChildEvaluation(*expr, evaluation);
		ParsedExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<ParsedExpression> &child) {
			ShareVolatileArguments(child, binding, scans, child_evaluation, depth, window_aggregate);
		});
		return;
	}
	vector<string> shared_names;
	vector<unique_ptr<ParsedExpression>> shared_arguments;
	vector<unique_ptr<ParsedExpression>> references(names.size());
	for (auto i : shared_positions) {
		shared_names.push_back("0_macro_input_" + to_string(binder.global_binder_state->shared_macro_arguments++));
		shared_arguments.push_back(make_uniq<ColumnRefExpression>(names[i], binding.GetBindingAlias()));
		references[i] = make_uniq<ColumnRefExpression>(Identifier(shared_names.back()));
	}
	auto outer_binding = macro_binding;
	binding.arguments = &references;
	macro_binding = &binding;
	ReplaceMacroParameters(expr, lambda_params);
	macro_binding = outer_binding;
	binding.arguments = &arguments;
	expr = InvokeLambda(std::move(shared_names), std::move(expr), std::move(shared_arguments));
}

ScalarMacroFunction &ExpressionBinder::UnfoldMacroExpression(FunctionExpression &function,
                                                             ScalarMacroCatalogEntry &macro_func,
                                                             unique_ptr<ParsedExpression> &expr, idx_t depth,
                                                             vector<unique_ptr<Expression>> &shared_arguments,
                                                             bool &probed, optional_ptr<const RoleAccess> &body_role,
                                                             bool &body_search_path) {
	for (auto &argument : function.GetArgumentsMutable()) {
		ResolvePositionalReferences(argument.GetExpressionMutable(), binder.bind_context);
	}
	// validate the arguments and separate positional and default arguments
	vector<unique_ptr<ParsedExpression>> positional_arguments;
	InsertionOrderPreservingMap<unique_ptr<ParsedExpression>, Identifier, identifier_map_t<idx_t>> named_arguments;
	const bool binds_values = BindsValues();
	const bool can_bind_arguments = expr->GetExpressionClass() != ExpressionClass::WINDOW && binds_values;
	MacroBoundArguments bound_arguments;
	vector<std::optional<MacroArgumentScan>> scans(function.GetArguments().size());
	if (can_bind_arguments) {
		bound_arguments.bind_in_place = MacroArgumentsBindInPlace(function, macro_func, scans);
	}
	const bool binding_argument = binding_subquery_argument;
	binding_subquery_argument =
	    binding_argument ||
	    (can_bind_arguments && absl::c_any_of(macro_func.macros, [&](const unique_ptr<MacroFunction> &macro) {
		     auto &overload = macro->Cast<ScalarMacroFunction>();
		     return overload.query_body || GetMacroBodyUse(overload, macro_func.name).subquery;
	     }));
	absl::Cleanup restore_binding_argument = [&] {
		binding_subquery_argument = binding_argument;
	};
	auto bind_result = MacroFunction::BindMacroFunction(
	    binder, macro_func, function, positional_arguments, named_arguments, depth, lambda_bindings,
	    can_bind_arguments ? this : nullptr, can_bind_arguments ? &bound_arguments : nullptr);
	std::move(restore_binding_argument).Invoke();
	if (!bind_result.error.empty()) {
		throw BinderException(*expr, bind_result.error);
	}
	auto &macro_def = macro_func.macros[bind_result.function_idx.GetIndex()]->Cast<ScalarMacroFunction>();
	if (macro_def.is_procedure) {
		throw BinderException(function, "%s() is a procedure\nHINT: To call a procedure, use CALL.",
		                      function.FunctionName().GetIdentifierName());
	}
	const bool owned = PermissionsOf(macro_func).owner != 0;
	binder.Execute(macro_func, macro_def);
	const auto owner = owned && macro_def.security_definer
	                       ? optional_idx(macro_func.OverloadPermissions(macro_def).owner)
	                       : optional_idx();
	if (binder.global_binder_state->macro_type_probing && expr->GetExpressionClass() != ExpressionClass::WINDOW &&
	    HasExactResultType(macro_def)) {
		probed = true;
		return macro_def;
	}

	vector<unique_ptr<Expression>> prebound = std::move(bound_arguments.positional);
	prebound.resize(positional_arguments.size());
	for (auto &named : named_arguments) {
		auto bound = bound_arguments.named.find(named.first);
		prebound.push_back(bound == bound_arguments.named.end() ? nullptr : std::move(bound->second));
	}
	auto new_macro_binding =
	    MacroFunction::CreateDummyBinding(macro_def, macro_func.name, positional_arguments, named_arguments);
	scans.resize(positional_arguments.size());

	const auto query_location = function.GetQueryLocation();
	const bool is_window = expr->GetExpressionClass() == ExpressionClass::WINDOW;
	const bool own_search_path = binder.OwnsSearchPath(macro_def.config, macro_func.ParentCatalog(), owner);
	if (is_window && (owner.IsValid() || own_search_path)) {
		auto &window = expr->Cast<WindowExpression>();
		for (auto &argument : positional_arguments) {
			BindInCaller(argument, depth, false);
		}
		for (auto &partition : window.PartitionsMutable()) {
			BindInCaller(partition, depth, false);
		}
		for (auto &order : window.OrderByMutable()) {
			BindInCaller(order.expression, depth, false);
		}
		for (auto &order : window.ArgOrdersMutable()) {
			BindInCaller(order.expression, depth, false);
		}
		BindInCaller(window.FilterMutable(), depth, false);
		BindInCaller(window.StartExprMutable(), depth, false);
		BindInCaller(window.EndExprMutable(), depth, false);
		body_role = owner.IsValid() ? &binder.FunctionBodyRole(owner, macro_func) : nullptr;
		body_search_path = own_search_path;
	}
	const bool distinct = !is_window && function.Distinct();
	optional_ptr<const MacroBodyUse> use;
	if (!is_window && binds_values) {
		use = GetMacroBodyUse(macro_def, macro_func.name);
	}
	bool inline_body = use && use->select_item;
	for (idx_t i = 0; inline_body && i < positional_arguments.size(); i++) {
		auto &scan = ScanMacroArgument(*positional_arguments[i], scans[i]);
		inline_body = !scan.blocked && !scan.set_returning;
	}
	auto macro_body = inline_body ? use->select_item->Copy() : macro_def.expression->Copy();
	unique_ptr<ParsedExpression> filter;
	unique_ptr<OrderModifier> order_by;
	// Select the aggregate from the original body. Qualification can move its owning slot.
	vector<reference<FunctionExpression>> aggregate_exprs;
	if (is_window) {
		FindAggregateExprs(*macro_body, aggregate_exprs);
		if (aggregate_exprs.size() != 1) {
			throw BinderException("Window function macro bodies must contain exactly one aggregate function");
		}
	} else {
		filter = std::move(function.FilterMutable());
		order_by = std::move(function.OrderByMutable());
		if (inline_body) {
			macro_body->ClearAlias();
		}
		ParsedExpressionIterator::VisitExpressionClassMutable(
		    *macro_body, ExpressionClass::SUBQUERY,
		    [](ParsedExpression &subquery) { subquery.Cast<SubqueryExpression>().SetPerCall(); });
	}
	const bool ordered = order_by && !order_by->orders.empty();
	const bool call_modifiers = distinct || filter || ordered;
	auto modifiers_error = [&]() {
		return InvalidInputException("Function %s is a %s. \"DISTINCT\", \"FILTER\", and \"ORDER BY\" are only "
		                             "applicable to window and aggregate functions.",
		                             function.FunctionName(), CatalogTypeToString(CatalogType::MACRO_ENTRY));
	};

	// qualify only the macro parameters with a new empty binder that only knows the macro binding
	auto dummy_binder = Binder::CreateBinder(context);
	dummy_binder->macro_binding = new_macro_binding.get();
	ExpressionBinder::QualifyColumnNames(*dummy_binder, macro_body);

	if ((owner.IsValid() || own_search_path) && call_modifiers) {
		if (!use) {
			throw modifiers_error();
		}
		auto &names = new_macro_binding->GetColumnNames();
		for (idx_t i = 0; i < positional_arguments.size(); i++) {
			auto parameter = use->parameters.find(names[i]);
			const bool aggregated = parameter != use->parameters.end() && parameter->second.caller_aggregated;
			if (aggregated && parameter->second.caller_plain) {
				throw modifiers_error();
			}
			BindInCaller(positional_arguments[i], depth, aggregated);
		}
		BindInCaller(filter, depth, true);
		for (idx_t i = 0; ordered && i < order_by->orders.size(); i++) {
			BindInCaller(order_by->orders[i].expression, depth, true);
		}
		body_role = owner.IsValid() ? &binder.FunctionBodyRole(owner, macro_func) : nullptr;
		body_search_path = own_search_path;
	}
	optional_ptr<const RoleAccess> role;
	if (owned && use && !call_modifiers && !duckdb::Role(context).IsSystem()) {
		role = &binder.FunctionBodyRole(owner, macro_func);
		if (role.get() == &binder.ActsAs() && role.get() == &binder.Role() && !(owner.IsValid() && use->is_volatile)) {
			role = nullptr;
		}
	}

	vector<string> shared_names;
	vector<unique_ptr<ParsedExpression>> shared_parsed;
	if (use && !call_modifiers &&
	    (role || own_search_path || macro_def.query_body || use->subquery || ContainsSubquery(*macro_body))) {
		auto values = BindSubqueryBodyArguments(*use, *new_macro_binding, positional_arguments, scans, prebound, depth);
		if ((role || own_search_path) && !BindAnywhere(positional_arguments)) {
			const Identifier alias(DummyBinding::VALUES_NAME +
			                       to_string(binder.global_binder_state->shared_macro_arguments++));
			expr = CallOverArgumentValues(alias, macro_func, macro_def,
			                              positional_arguments.size() - named_arguments.size(), *new_macro_binding,
			                              positional_arguments);
			return macro_def;
		}
		body_role = role;
		body_search_path = own_search_path;
		if (macro_def.query_body || absl::c_linear_search(values, true)) {
			ExpandSubqueryArguments(*new_macro_binding, positional_arguments, values, macro_body, macro_def.query_body,
			                        this);
			expr = std::move(macro_body);
			return macro_def;
		}
	} else if (use) {
		const bool can_share = (!use->select_item || inline_body) && use->lambda_body;
		auto &names = new_macro_binding->GetColumnNames();
		vector<idx_t> shared_positions;
		for (idx_t i = 0; i < positional_arguments.size(); i++) {
			auto &argument = positional_arguments[i];
			auto parameter = use->parameters.find(names[i]);
			D_ASSERT(parameter != use->parameters.end());
			const bool prebound_argument = i < prebound.size() && prebound[i];
			if (parameter->second.references == 0 || (parameter->second.EvaluatedOnce() && !prebound_argument) ||
			    IsTrivialMacroArgument(*argument, *binder.global_binder_state)) {
				continue;
			}
			auto &scan = ScanMacroArgument(*argument, scans[i]);
			if (scan.blocked || scan.set_returning) {
				continue;
			}
			const bool shareable = parameter->second.shareable && !IsCaptured(scan, parameter->second);
			const bool share = can_share && shareable;
			if (!share && !scan.constant && !prebound_argument) {
				continue;
			}
			auto parsed = argument->Copy();
			ErrorData error;
			unique_ptr<Expression> bound;
			if (prebound_argument) {
				bound = std::move(prebound[i]);
				ExtractCorrelatedExpressions(binder, *bound);
			} else {
				bound = BindChild(parsed, depth, error);
			}
			if (!bound || (scan.has_parameter && bound->GetReturnType().id() == LogicalTypeId::UNKNOWN)) {
				continue;
			}
			if (FoldMacroValue(bound, MAX_ARGUMENT_LITERAL_SIZE)) {
				argument = RegisterMacroArgument(std::move(bound));
				continue;
			}
			if (!share) {
				if (prebound_argument && (!use->select_item || inline_body) && shareable && scan.lambda_body) {
					argument = RegisterMacroArgument(std::move(bound));
				}
				continue;
			}
			shared_positions.push_back(i);
			shared_parsed.push_back(std::move(parsed));
			shared_arguments.push_back(std::move(bound));
		}
		for (idx_t i = 0; i < positional_arguments.size() && !shared_positions.empty(); i++) {
			auto parameter = use->parameters.find(names[i]);
			D_ASSERT(parameter != use->parameters.end());
			auto &argument = positional_arguments[i];
			if (parameter->second.references == 0 || IsTrivialMacroArgument(*argument, *binder.global_binder_state) ||
			    absl::c_linear_search(shared_positions, i)) {
				continue;
			}
			auto &scan = ScanMacroArgument(*argument, scans[i]);
			if (scan.lambda_body) {
				continue;
			}
			unique_ptr<Expression> bound;
			auto parsed = argument->Copy();
			if (!scan.blocked && !scan.set_returning && parameter->second.shareable &&
			    !IsCaptured(scan, parameter->second)) {
				ErrorData error;
				bound = BindChild(parsed, depth, error);
			}
			if (!bound) {
				shared_positions.clear();
				shared_parsed.clear();
				shared_arguments.clear();
				break;
			}
			shared_positions.push_back(i);
			shared_parsed.push_back(std::move(parsed));
			shared_arguments.push_back(std::move(bound));
		}
		const auto lambda_depth = lambda_bindings ? lambda_bindings->size() : 0;
		for (auto i : shared_positions) {
			auto name = "0_macro_argument_" + to_string(lambda_depth) + "_" + to_string(shared_names.size());
			positional_arguments[i] = make_uniq<ColumnRefExpression>(Identifier(name));
			shared_names.push_back(std::move(name));
		}
	}

	if (macro_def.query_body && !is_window) {
		if (call_modifiers) {
			throw modifiers_error();
		}
		D_ASSERT(shared_names.empty());
		ExpandSqlFunctionBody(*new_macro_binding, positional_arguments, macro_body, this);
		expr = std::move(macro_body);
		return macro_def;
	}

	if (binds_values) {
		auto &body_use = GetMacroBodyUse(macro_def, macro_func.name);
		auto &names = new_macro_binding->GetColumnNames();
		for (idx_t i = 0; i < positional_arguments.size(); i++) {
			auto &parameter = body_use.parameters.find(names[i])->second;
			if (parameter.references > 0 && !parameter.EvaluatedOnce() &&
			    !IsTrivialMacroArgument(*positional_arguments[i], *binder.global_binder_state) &&
			    ScanMacroArgument(*positional_arguments[i], scans[i]).is_volatile) {
				optional_ptr<const ParsedExpression> window_aggregate;
				if (is_window) {
					window_aggregate = aggregate_exprs[0].get();
				}
				ShareVolatileArguments(macro_body, *new_macro_binding, scans,
				                       SetReturningEvaluation(body_use.set_returning_levels), depth, window_aggregate);
				break;
			}
		}
	}

	// Substitute before attaching the window so its clauses retain the caller's scope.
	macro_binding = new_macro_binding.get();
	vector<identifier_set_t> lambda_params;
	MacroCall call {this, {}};
	ReplaceMacroParameters(macro_body, lambda_params, call);
	if (is_window) {
		if (!ApplyWindowToMacroAggregate(macro_body, aggregate_exprs[0], expr)) {
			throw InternalException("Window macro aggregate missing after parameter substitution");
		}
		expr = std::move(macro_body);
		return macro_def;
	}
	if (call_modifiers) {
		vector<reference<FunctionExpression>> aggregates;
		FindAggregateExprs(*macro_body, aggregates);
		if (aggregates.empty() || (distinct && aggregates.size() != 1)) {
			throw modifiers_error();
		}
		for (auto &aggregate : aggregates) {
			auto &target = aggregate.get();
			target.DistinctMutable() = target.Distinct() || distinct;
			if (filter) {
				auto combined = filter->Copy();
				if (target.Filter()) {
					combined = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
					                                            std::move(target.FilterMutable()), std::move(combined));
				}
				target.FilterMutable() = std::move(combined);
			}
			if (ordered) {
				auto prefix = order_by->Copy();
				auto &call_orders = prefix->Cast<OrderModifier>().orders;
				auto &orders = target.OrderByMutable()->orders;
				orders.insert(orders.begin(), std::make_move_iterator(call_orders.begin()),
				              std::make_move_iterator(call_orders.end()));
			}
		}
	}
	if (shared_names.empty()) {
		expr = std::move(macro_body);
		return macro_def;
	}
	binder.global_binder_state->shared_macro_arguments += shared_names.size();
	expr = InvokeLambda(std::move(shared_names), std::move(macro_body), std::move(shared_parsed));
	expr->SetQueryLocation(query_location);
	return macro_def;
}

BindResult ExpressionBinder::BindMacro(FunctionExpression &function, ScalarMacroCatalogEntry &macro_func, idx_t depth,
                                       unique_ptr<ParsedExpression> &expr) {
	// expanding nested macros can take a long time, allow the query to be interrupted
	context.FastInterruptCheck();

	const bool constant_candidate = function.GetArguments().empty() &&
	                                expr->GetExpressionClass() == ExpressionClass::FUNCTION && !function.Distinct() &&
	                                !function.Filter() && (!function.OrderBy() || function.OrderBy()->orders.empty()) &&
	                                (binder.acting.unchecked || !binder.acting.current_user);
	auto &constants = GetMacroScope().constants;
	auto &properties = binder.GetStatementProperties();
	const bool statement_requires_rebind = properties.always_require_rebind;
	const auto statement_stability = properties.function_stability;
	absl::Cleanup restore_properties = [&] {
		properties.always_require_rebind |= statement_requires_rebind;
		properties.function_stability = LeastStable(properties.function_stability, statement_stability);
	};
	if (constant_candidate) {
		auto constant = constants.find(&macro_func);
		if (constant != constants.end()) {
			properties.always_require_rebind |= constant->second.requires_rebind;
			properties.function_stability = LeastStable(properties.function_stability, constant->second.stability);
			return BindResult(constant->second.expression->Copy());
		}
		properties.always_require_rebind = false;
		properties.function_stability = FunctionStability::CONSISTENT;
	}

	// unfold the macro expression
	vector<unique_ptr<Expression>> shared_arguments;
	bool probed = false;
	optional_ptr<const RoleAccess> body_role;
	bool body_search_path = false;
	auto &macro_def =
	    UnfoldMacroExpression(function, macro_func, expr, depth, shared_arguments, probed, body_role, body_search_path);
	if (probed) {
		return BindResult(make_uniq<BoundReferenceExpression>(macro_def.ResultType(), 0));
	}
	BinderScope body(binder);
	binder.binds_function_body = body_role || body_search_path;
	if (body_role) {
		binder.global_binder_state->inlines_definer_body |=
		    macro_def.security_definer && body_role.get() != &duckdb::Role(context);
		binder.BindAsFunctionBody(*body_role);
		binder.acting.security_definer |= macro_def.security_definer;
	}
	if (body_search_path) {
		body.UseFunctionSearchPath(macro_def.config, macro_func.ParentCatalog());
	}
	BindResult result;
	if (shared_arguments.empty()) {
		// bind the unfolded macro
		auto outer_lambda_bindings = lambda_bindings;
		absl::Cleanup restore_lambda_bindings = [&] {
			lambda_bindings = outer_lambda_bindings;
		};
		if (constant_candidate) {
			lambda_bindings = nullptr;
		}
		result = Bind(expr, depth);
	} else {
		auto &invoke = expr->Cast<FunctionExpression>();
		auto &invoke_entry =
		    binder
		        .GetBuiltinEntry(EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, invoke.GetQualifiedName()),
		                         OnEntryNotFound::THROW_EXCEPTION)
		        ->Cast<ScalarFunctionCatalogEntry>();
		vector<unique_ptr<Expression>> children;
		vector<LogicalType> child_types;
		children.reserve(shared_arguments.size() + 1);
		child_types.reserve(shared_arguments.size() + 1);
		children.push_back(nullptr);
		child_types.push_back(LogicalType::LAMBDA);
		for (auto &argument : shared_arguments) {
			child_types.push_back(argument->GetReturnType());
			children.push_back(std::move(argument));
		}
		auto &lambda = invoke.GetArgumentsMutable()[0].GetExpressionMutable()->Cast<LambdaExpression>();
		result =
		    BindLambdaFunction(invoke, invoke_entry, lambda, 0, std::move(children), std::move(child_types), depth);
	}
	if (result.HasError()) {
		return result;
	}
	if (body_role && macro_def.security_definer) {
		ExpressionIterator::EnumerateExpression(result.expression, [&](unique_ptr<Expression> &child) {
			if (child->GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
				auto &plan = child->Cast<BoundSubqueryExpression>().SubqueryMutable().plan;
				plan = make_uniq<LogicalSecureView>(macro_func.name.GetIdentifierName(), std::move(plan));
			}
		});
	}
	// enforce a declared RETURNS type by casting the member's result to it
	if (!macro_def.return_types.empty()) {
		const auto type = result.expression->GetReturnType();
		const auto declared = macro_def.ResultType();
		const auto &target = macro_def.ResultCastType(type, declared);
		if (target != type || result.expression->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			result.expression = BoundCastExpression::AddCastToType(binder, std::move(result.expression), target);
		}
	}
	if (constant_candidate && FoldMacroValue(result.expression, ExpressionExecutor::MAX_FOLDED_VALUE_SIZE)) {
		constants.emplace(&macro_func, ConstantMacro {result.expression->Copy(), properties.always_require_rebind,
		                                              properties.function_stability});
	}
	return result;
}

} // namespace duckdb
