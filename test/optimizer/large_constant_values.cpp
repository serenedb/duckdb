#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
static const Expression &ProjectedExpression(const LogicalOperator &plan) {
	reference<const LogicalOperator> op = plan;
	while (op.get().type != LogicalOperatorType::LOGICAL_PROJECTION) {
		REQUIRE(op.get().children.size() == 1);
		op = *op.get().children[0];
	}
	auto &projection = op.get().Cast<LogicalProjection>();
	REQUIRE(projection.expressions.size() == 1);
	return *projection.expressions[0];
}

static bool HasConstantChild(const Expression &expr, const Value &value) {
	for (auto &child : expr.Cast<BoundFunctionExpression>().GetChildren()) {
		if (child->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
		    child->Cast<BoundConstantExpression>().GetValue() == value) {
			return true;
		}
	}
	return false;
}

TEST_CASE("Constant expressions with large results are not folded into values", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i AS x FROM range(10) r(i)"));
	con.BeginTransaction();

	auto plan = TestExtractPlan(con, "SELECT list_reverse(range(3)) FROM t");
	REQUIRE(ProjectedExpression(*plan).GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);

	plan = TestExtractPlan(con, "SELECT range(1024)::BIGINT[1024] FROM t");
	REQUIRE(ProjectedExpression(*plan).GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);

	plan = TestExtractPlan(con, "SELECT list_reverse(range(1000000)) FROM t");
	auto &large = ProjectedExpression(*plan);
	REQUIRE(large.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
	REQUIRE(large.Cast<BoundFunctionExpression>().GetChildren()[0]->GetExpressionClass() ==
	        ExpressionClass::BOUND_FUNCTION);

	plan = TestExtractPlan(con, "SELECT x + len(list_reverse(range(1000000))) FROM t");
	auto &sum = ProjectedExpression(*plan);
	REQUIRE(sum.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
	REQUIRE(HasConstantChild(sum, Value::BIGINT(1000000)));
	con.Rollback();

	auto result = con.Query("SELECT sum(list_reverse(range(1000000))[x + 1]) FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::HUGEINT(9999945)}));
	result = con.Query("SELECT len(list_resize([1], 10000000)), length(repeat('ab', 5000000))");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(10000000)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::BIGINT(10000000)}));
}

static const Expression &LenArgument(const Expression &sum, idx_t i) {
	auto &len = sum.Cast<BoundFunctionExpression>().GetChildren()[i]->Cast<BoundFunctionExpression>();
	return *len.GetChildren()[0];
}

static idx_t RangeCalls(const Expression &expr) {
	idx_t count = expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	              expr.Cast<BoundFunctionExpression>().Function().GetName() == "range";
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { count += RangeCalls(child); });
	return count;
}

TEST_CASE("A repeated constant macro argument becomes a literal only when it is small", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO twice_len(l) AS len(l) + len(l)"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO either_len(c, l) AS CASE WHEN c THEN len(l) ELSE -len(l) END"));
	REQUIRE_NO_FAIL(con.Query("PRAGMA disable_optimizer"));
	con.BeginTransaction();

	auto plan = TestExtractPlan(con, "SELECT twice_len(range(3))");
	auto &small = ProjectedExpression(*plan);
	REQUIRE(LenArgument(small, 0).GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);
	REQUIRE(LenArgument(small, 1).GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);

	for (auto count : {10000, 1000000}) {
		plan = TestExtractPlan(con, StringUtil::Format("SELECT twice_len(range(%d))", count));
		REQUIRE(RangeCalls(ProjectedExpression(*plan)) == 1);
		plan = TestExtractPlan(con, StringUtil::Format("SELECT either_len(true, range(%d))", count));
		REQUIRE(RangeCalls(ProjectedExpression(*plan)) > 0);
	}
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("PRAGMA enable_optimizer"));

	auto result = con.Query("SELECT twice_len(range(1000000)), either_len(false, range(10000))");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(2000000)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::BIGINT(-10000)}));
}
