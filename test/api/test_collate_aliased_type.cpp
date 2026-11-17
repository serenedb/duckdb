#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

using namespace duckdb;

TEST_CASE("A collation applied to a column of an aliased VARCHAR type keeps the type", "[api][collate]") {
	DuckDB db(nullptr);
	ExtensionLoader loader(*db.instance, "collate_aliased_type");
	loader.RegisterType("label", LogicalType(LogicalTypeId::VARCHAR).WithAlias("label"));
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (l label)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES ('b'), ('a'), ('A')"));

	auto result = con.Query("SELECT l COLLATE nocase AS c FROM t ORDER BY c, l");
	REQUIRE(CHECK_COLUMN(result, 0, {"A", "a", "b"}));

	result = con.Query("SELECT l FROM t ORDER BY l COLLATE nocase DESC, l LIMIT 1");
	REQUIRE(CHECK_COLUMN(result, 0, {"b"}));

	result = con.Query("SELECT typeof(l COLLATE nocase) FROM t LIMIT 1");
	REQUIRE(CHECK_COLUMN(result, 0, {"label"}));
}
