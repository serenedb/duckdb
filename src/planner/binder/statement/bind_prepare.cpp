#include "duckdb/planner/binder.hpp"
#include "duckdb/function/macro_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_prepare.hpp"

namespace duckdb {

unique_ptr<LogicalPrepare> Binder::BindPrepare(const Identifier &name, unique_ptr<SQLStatement> statement,
                                               case_insensitive_map_t<LogicalType> parameter_type_hints) {
	Planner prepared_planner(context);
	prepared_planner.reuse_prepared_plans = true;
	prepared_planner.parameter_type_hints = parameter_type_hints;
	auto prepared_data = prepared_planner.PrepareSQLStatement(std::move(statement));
	prepared_data->parameter_type_hints = std::move(parameter_type_hints);
	global_binder_state->bound_tables = prepared_planner.binder->global_binder_state->bound_tables;

	auto &properties = prepared_data->properties;
	if (properties.always_require_rebind || properties.executes_prepared_statement) {
		// we always need to rebind - don't keep the plan around
		prepared_planner.plan.reset();
	}
	return make_uniq<LogicalPrepare>(name, std::move(prepared_data), std::move(prepared_planner.plan));
}

BoundStatement Binder::Bind(PrepareStatement &stmt) {
	const bool declared = !ClientContext::IsPreparedStatementHandle(stmt.name);
	for (auto &entry : stmt.parameter_type_hints) {
		BindLogicalType(entry.second);
		if (declared) {
			entry.second = MacroFunction::WithoutTypmod(entry.second, context);
		}
	}
	stmt.statement->query = stmt.query;
	auto prepare = BindPrepare(stmt.name, std::move(stmt.statement), std::move(stmt.parameter_type_hints));
	// we can always prepare, even if the transaction has been invalidated
	// this is required because most clients ALWAYS invoke prepared statements
	auto &properties = GetStatementProperties();
	properties.requires_valid_transaction = false;
	properties.bound_all_parameters = true;
	properties.parameter_count = 0;
	properties.return_type = StatementReturnType::NOTHING;

	BoundStatement result;
	result.names = {"Success"};
	result.types = {LogicalType::BOOLEAN};
	result.plan = std::move(prepare);
	return result;
}

} // namespace duckdb
