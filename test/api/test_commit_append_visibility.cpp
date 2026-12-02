#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/fault_points.hpp"
#include "duckdb/main/settings.hpp"

#include <absl/cleanup/cleanup.h>
#include <chrono>
#include <future>
#include <thread>

using namespace duckdb;

#ifdef SDB_FAULT_INJECTION
namespace {

constexpr idx_t ROW_COUNT = 200000;

idx_t ScalarValue(Connection &con, const string &query) {
	auto result = con.Query(query);
	REQUIRE_NO_FAIL(*result);
	return result->Collection().GetValue(0, 0).GetValue<idx_t>();
}

} // namespace

TEST_CASE("Rows a parallel insert appends stay invisible to other transactions until it commits", "[api]") {
	auto path = TestCreatePath("commit_append_visibility.db");
	DeleteDatabase(path);
	DBConfig config;
	Settings::Set<ThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(4));
	DuckDB db(path, &config);

	Connection setup(db);
	REQUIRE_NO_FAIL(setup.Query("SET checkpoint_threshold='1TB'"));
	REQUIRE_NO_FAIL(setup.Query("PRAGMA disable_checkpoint_on_shutdown"));
	REQUIRE_NO_FAIL(setup.Query("CREATE TABLE t(i INTEGER PRIMARY KEY)"));

	REQUIRE(FaultPoints::Arm("commit_appended"));
	auto writer = std::async(std::launch::async, [&db]() {
		Connection con(db);
		return !con.Query("INSERT INTO t SELECT * FROM range(" + to_string(ROW_COUNT) + ")")->HasError();
	});
	absl::Cleanup release = [] {
		FaultPoints::Clear();
	};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (!FaultPoints::Armed("commit_appended:parked") && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	REQUIRE(FaultPoints::Armed("commit_appended:parked"));

	Connection reader(db);
	REQUIRE(ScalarValue(reader, "SELECT count(*) FROM t") == 0);
	REQUIRE(ScalarValue(reader, "SELECT count(*) FROM t WHERE i = 7") == 0);

	REQUIRE(FaultPoints::Arm("commit_appended:release"));
	REQUIRE(writer.get());
	REQUIRE(ScalarValue(reader, "SELECT count(*) FROM t") == ROW_COUNT);
	REQUIRE(ScalarValue(reader, "SELECT count(*) FROM t WHERE i = 7") == 1);
}
#endif
