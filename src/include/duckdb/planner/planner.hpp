//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/planner.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"

namespace duckdb {
class ClientContext;

//! FULL plans for execution; BIND_ONLY stops after the bind, which already decides names, types, parameters and
//! properties
enum class PlanningMode : uint8_t { FULL, BIND_ONLY };

//! The planner creates a logical query plan from the parsed SQL statements
//! using the Binder and LogicalPlanGenerator.
class Planner {
	friend class Binder;

public:
	explicit Planner(ClientContext &context, PlanningMode mode = PlanningMode::FULL);

public:
	unique_ptr<LogicalOperator> plan;
	vector<Identifier> names;
	vector<LogicalType> types;
	identifier_map_t<BoundParameterData> parameter_data;
	// per-identifier type hints for parameter binding (e.g. PG OIDs
	// from the Parse message). Type-only -- does not constant-fold.
	case_insensitive_map_t<LogicalType> parameter_type_hints;

	shared_ptr<Binder> binder;
	ClientContext &context;
	const PlanningMode mode;

	StatementProperties properties;
	bound_parameter_map_t value_map;

	//! Whether a top-level EXECUTE, or the EXPLAIN of one, may re-use the physical plan of its prepared statement
	bool reuse_prepared_plans = false;
	//! The prepared statement whose physical plan is re-used - set instead of plan, or beside the plan of its EXPLAIN
	shared_ptr<PreparedStatementData> reused_statement;
	vector<ExecutedStatement> executed_statements;

public:
	void CreatePlan(unique_ptr<SQLStatement> statement);
	//! Apply the execution planner's optimizer policy, including mandatory rewrites.
	void Optimize();
	static void VerifyPlan(ClientContext &context, unique_ptr<LogicalOperator> &op,
	                       optional_ptr<bound_parameter_map_t> map = nullptr);

private:
	void CreatePlan(SQLStatement &statement);
	void CreateExecutePlan(SQLStatement &statement);
	bool EnsureCurrentPlan(PreparedExecution &execution);
	shared_ptr<PreparedStatementData> PrepareSQLStatement(unique_ptr<SQLStatement> statement);
};
} // namespace duckdb
