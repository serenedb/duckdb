#include "catch.hpp"
#include "result_wait_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"

#include "duckdb/common/mutex.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/common/time_point.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"

using namespace duckdb;

#ifndef DUCKDB_NO_THREADS

static void WaitForever(ClientContext &context, atomic<bool> &waits) {
	lock_guard<mutex> guard(ClientContext::AwaitMutex());
	waits = true;
	context.Await([] { return false; });
}

TEST_CASE("A task that waits ends when another pipeline of its query fails", "[api][executor]") {
	DBConfig config;
	Settings::Set<ThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(2));
	DuckDB db(nullptr, &config);
	atomic<bool> waits {false};
	ExtensionLoader loader(*db.instance, "client_await");
	loader.RegisterFunction(ScalarFunction(
	    "wait_forever", {LogicalType::BIGINT}, LogicalType::BIGINT,
	    [&waits](DataChunk &, ExpressionState &state, Vector &) { WaitForever(state.GetClientContext(), waits); }));
	ScalarFunction fail_after_wait("fail_after_wait", {LogicalType::BIGINT}, LogicalType::BIGINT,
	                               [&waits](DataChunk &, ExpressionState &, Vector &) {
		                               Deadline deadline;
		                               while (!waits && !deadline.Passed()) {
			                               ThreadUtil::SleepMs(1);
		                               }
		                               throw InvalidInputException("the other pipeline failed");
	                               });
	fail_after_wait.SetFallible();
	loader.RegisterFunction(fail_after_wait);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i FROM range(10) t(i)"));
	REQUIRE_NO_FAIL(con.Query("SET max_execution_time = 90000"));
	REQUIRE_NO_FAIL(con.Query("SET preserve_insertion_order = false"));
	Deadline deadline;
	auto result = con.Query("SELECT wait_forever(i) FROM t UNION ALL SELECT fail_after_wait(i) FROM t");
	REQUIRE_FAIL(result);
	REQUIRE(result->GetErrorType() == ExceptionType::INVALID_INPUT);
	REQUIRE(StringUtil::Contains(result->GetError(), "the other pipeline failed"));
	REQUIRE(!deadline.Passed());
}

TEST_CASE("A connection that waits ends at the deadline of the query it works for", "[api][executor]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto inner = Connection::CreateInternal(*con.context);
	con.context->query_deadline =
	    NumericCast<idx_t>(TimePoint::Now() + TimePoint::FromNanos(50 * Interval::NANOS_PER_MSEC));
	atomic<bool> waits {false};
	REQUIRE_THROWS_MATCHES(WaitForever(*inner.context, waits), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("maximum execution time")));
	REQUIRE(waits.load());
}

#endif
