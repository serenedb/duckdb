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
