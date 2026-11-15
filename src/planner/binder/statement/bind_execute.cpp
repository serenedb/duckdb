#include "duckdb/planner/binder.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/parser/statement/execute_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/expression_binder/constant_binder.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb {

static bool OnlyPositionalParameters(const identifier_map_t<idx_t> &parameters) {
	for (auto &entry : parameters) {
		for (auto c : entry.first.GetIdentifierName()) {
			if (!StringUtil::CharacterIsDigit(c)) {
				return false;
			}
		}
	}
	return true;
}

static bool ResultTypesAreFixed(const PreparedStatementData &prepared,
                                const identifier_map_t<BoundParameterData> &values) {
	if (!prepared.properties.bound_all_parameters) {
		return false;
	}
	for (auto &entry : prepared.value_map) {
		auto value = values.find(entry.first);
		if (value != values.end() && value->second.GetValue().type() != entry.second->return_type) {
			return false;
		}
	}
	return true;
}

static void VerifyResultTypes(const PreparedExecution &execution, const PreparedStatementData &replanned) {
	auto &stored = *execution.prepared;
	if (replanned.types != stored.types && !ClientContext::IsPreparedStatementHandle(execution.name) &&
	    ResultTypesAreFixed(stored, execution.bind_values)) {
		throw NotImplementedException("cached plan must not change result type");
	}
}

PreparedExecution Binder::ResolveExecute(ExecuteStatement &stmt) {
	auto parameter_count = stmt.named_param_map.size();

	// bind the prepared statement
	auto &client_data = ClientData::Get(context);

	auto entry = client_data.prepared_statements.find(stmt.name);
	if (entry == client_data.prepared_statements.end()) {
		throw BinderException::MissingPreparedStatement(stmt.name);
	}

	// check if we need to rebind the prepared statement
	// this happens if the catalog changes, since in this case e.g. tables we relied on may have been deleted
	auto prepared = entry->second;
	auto &named_param_map = prepared->unbound_statement->named_param_map;
	const auto provided = stmt.bound_values.empty() ? stmt.named_values.size() : stmt.bound_values.size();
	if (provided != named_param_map.size() && OnlyPositionalParameters(named_param_map)) {
		throw ParserException("wrong number of parameters for prepared statement \"%s\"",
		                      stmt.name.GetIdentifierName());
	}

	// values that were supplied pre-typed do not go through the literal binding below
	identifier_map_t<BoundParameterData> bind_values = stmt.bound_values;
	if (stmt.bound_values.empty()) {
		PreparedStatement::VerifyParameters(stmt.named_values, named_param_map, &context);
	} else {
		PreparedStatement::VerifyParameters(stmt.bound_values, named_param_map, &context);
	}

	auto &mapped_named_values = stmt.named_values;
	// bind any supplied parameters
	auto constant_binder = Binder::CreateBinder(context);
	constant_binder->SetCanContainNulls(true);
	for (auto &pair : mapped_named_values) {
		bool is_literal = pair.second->GetExpressionType() == ExpressionType::VALUE_CONSTANT;

		ConstantBinder cbinder(*constant_binder, context, "EXECUTE statement");
		auto bound_expr = cbinder.Bind(pair.second);
		BoundParameterData parameter_data;
		if (is_literal) {
			auto &constant = bound_expr->Cast<BoundConstantExpression>();
			LogicalType return_type;
			if (constant.GetReturnType() == LogicalTypeId::VARCHAR &&
			    StringType::GetCollation(constant.GetReturnType()).empty()) {
				return_type = LogicalTypeId::STRING_LITERAL;
			} else if (constant.GetReturnType().IsIntegral()) {
				return_type = LogicalType::INTEGER_LITERAL(constant.GetValue());
			} else {
				return_type = constant.GetValue().type();
			}
			parameter_data = BoundParameterData(constant.GetValue(), std::move(return_type));
		} else {
			auto value = ExpressionExecutor::EvaluateScalar(context, *bound_expr, true);
			auto value_type = value.type();
			parameter_data = BoundParameterData(std::move(value), std::move(value_type));
		}
		bind_values[pair.first] = std::move(parameter_data);
	}
	for (auto &hint : prepared->parameter_type_hints) {
		auto value = bind_values.find(hint.first);
		if (value == bind_values.end() || value->second.return_type == hint.second) {
			continue;
		}
		auto cast = BoundCastExpression::AddCastToType(
		    context, make_uniq<BoundConstantExpression>(value->second.GetValue()), hint.second);
		value->second = BoundParameterData(ExpressionExecutor::EvaluateScalar(context, *cast), hint.second);
	}
	prepared->PopulateMissingParameterValues(context, bind_values);
	RebindQueryInfo rebind = RebindQueryInfo::DO_NOT_REBIND;
	if (prepared->RequireRebind(context, bind_values)) {
		rebind = RebindQueryInfo::ATTEMPT_TO_REBIND;
	}
	for (auto &state : context.GetContext().GetRegisteredState().States()) {
		BindPreparedStatementCallbackInfo info {*prepared, bind_values};
		auto new_rebind = state->OnRebindPreparedStatement(context, info, rebind);
		if (new_rebind == RebindQueryInfo::ATTEMPT_TO_REBIND) {
			rebind = RebindQueryInfo::ATTEMPT_TO_REBIND;
		}
	}
	PreparedExecution result;
	result.name = stmt.name;
	result.prepared = std::move(prepared);
	result.bind_values = std::move(bind_values);
	result.rebind = rebind == RebindQueryInfo::ATTEMPT_TO_REBIND;
	result.parameter_count = parameter_count;
	return result;
}

unique_ptr<LogicalOperator> Binder::BindGenericExecute(PreparedExecution &execution) {
	Planner generic_planner(context);
	generic_planner.parameter_type_hints = execution.prepared->parameter_type_hints;
	auto replanned = generic_planner.PrepareSQLStatement(execution.prepared->unbound_statement->Copy());
	if (!replanned->properties.bound_all_parameters) {
		return nullptr;
	}
	VerifyResultTypes(execution, *replanned);
	replanned->parameter_type_hints = execution.prepared->parameter_type_hints;
	replanned->prepare_time = execution.prepared->prepare_time;
	global_binder_state->bound_tables = generic_planner.binder->global_binder_state->bound_tables;
	execution.prepared = std::move(replanned);
	return std::move(generic_planner.plan);
}

BoundStatement Binder::BindExecute(PreparedExecution &execution) {
	// plan the prepared statement again with the supplied parameter values
	Planner prepared_planner(context);
	prepared_planner.parameter_data = execution.bind_values;
	prepared_planner.parameter_type_hints = execution.prepared->parameter_type_hints;
	auto prepared = prepared_planner.PrepareSQLStatement(execution.prepared->unbound_statement->Copy());
	D_ASSERT(prepared->properties.bound_all_parameters);
	VerifyResultTypes(execution, *prepared);
	global_binder_state->bound_tables = prepared_planner.binder->global_binder_state->bound_tables;

	// copy the properties of the prepared statement into the planner
	auto &properties = GetStatementProperties();
	properties = prepared->properties;
	properties.parameter_count = execution.parameter_count;

	prepared->Bind(context, execution.bind_values);

	BoundStatement result;
	result.names = prepared->names;
	result.types = prepared->types;
	result.plan = std::move(prepared_planner.plan);
	return result;
}

BoundStatement Binder::Bind(ExecuteStatement &stmt) {
	auto execution = ResolveExecute(stmt);
	return BindExecute(execution);
}

} // namespace duckdb
