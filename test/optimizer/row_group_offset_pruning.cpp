#include "catch.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

TEST_CASE("OFFSET pruning skips the row groups the plan named when a commit changes them before execution",
          "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection writer(db);
	REQUIRE_NO_FAIL(con.Query("SET GLOBAL threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET async_threads=0"));
	REQUIRE_NO_FAIL(
	    con.Query("ATTACH '" + TestCreatePath("row_group_offset_pruning.db") + "' AS d (ROW_GROUP_SIZE 2048)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE d.a AS SELECT range AS x FROM range(3000)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE d.b AS SELECT range AS x FROM range(3000)"));

	auto ascending = con.Submit("SELECT x FROM d.a ORDER BY x LIMIT 1 OFFSET 2100");
	REQUIRE(!ascending->HasError());
	REQUIRE_NO_FAIL(writer.Query("INSERT INTO d.a VALUES (-5)"));
	ascending->Complete();
	REQUIRE(CHECK_COLUMN(ascending, 0, {2100}));

	auto descending = con.Submit("SELECT x FROM d.b ORDER BY x DESC LIMIT 1 OFFSET 1000");
	REQUIRE(!descending->HasError());
	REQUIRE_NO_FAIL(writer.Query("INSERT INTO d.b SELECT range + 5000 FROM range(3000)"));
	descending->Complete();
	REQUIRE(CHECK_COLUMN(descending, 0, {1999}));
}

TEST_CASE("OFFSET pruning skips the row groups the plan named when a checkpoint would vacuum them before execution",
          "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection writer(db);
	REQUIRE_NO_FAIL(con.Query("SET GLOBAL threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET async_threads=0"));
	REQUIRE_NO_FAIL(
	    con.Query("ATTACH '" + TestCreatePath("row_group_offset_pruning_vacuum.db") + "' AS d (ROW_GROUP_SIZE 2048)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE d.t AS SELECT range AS x FROM range(6144)"));
	REQUIRE_NO_FAIL(con.Query("DELETE FROM d.t WHERE x >= 2048 AND x % 2 = 0"));

	auto result = con.Submit("SELECT x FROM d.t ORDER BY x LIMIT 1 OFFSET 3100");
	REQUIRE(!result->HasError());
	REQUIRE_NO_FAIL(writer.Query("CHECKPOINT d"));
	result->Complete();
	REQUIRE(CHECK_COLUMN(result, 0, {4153}));

	REQUIRE_NO_FAIL(con.Query("DELETE FROM d.t WHERE x = 1"));
	REQUIRE_NO_FAIL(writer.Query("CHECKPOINT d"));
	auto row_groups = con.Query("SELECT count(DISTINCT row_group_id) FROM pragma_storage_info('d.t')");
	REQUIRE(CHECK_COLUMN(row_groups, 0, {2}));
	auto after = con.Query("SELECT x FROM d.t ORDER BY x LIMIT 1 OFFSET 3100");
	REQUIRE(CHECK_COLUMN(after, 0, {4155}));
}
