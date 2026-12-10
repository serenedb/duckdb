#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

using namespace duckdb;

static void Reveal(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, bool>(args.data[0], result, args.size(), [](string_t input) {
		if (input.GetString() != "visible") {
			throw InvalidInputException("revealed %s", input.GetString());
		}
		return true;
	});
}

TEST_CASE("A secure view runs a function not marked leakproof only on the rows it returns",
          "[optimizer][secure_view]") {
	DuckDB db(nullptr);
	ExtensionLoader loader(*db.instance, "secure_view_leakproof");
	loader.RegisterFunction(ScalarFunction("reveal", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, Reveal));
	ScalarFunction leakproof("reveal_leakproof", {LogicalType::VARCHAR}, LogicalType::BOOLEAN, Reveal);
	leakproof.SetLeakproof();
	loader.RegisterFunction(leakproof);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE secrets AS SELECT * FROM (VALUES (1, 'visible'), (2, 'top_secret')) t(id, s)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE allowed AS SELECT 1 AS id"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE SECURE VIEW joined AS SELECT s.id, s.s FROM secrets s JOIN allowed a ON s.id = a.id"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'join_filter_pushdown'"));

	auto result = con.Query("SELECT id FROM joined WHERE reveal(s)");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	result = con.Query("SELECT id FROM joined WHERE NOT reveal(s) IS NULL AND id = 1");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));

	result = con.Query("SELECT id FROM joined WHERE reveal_leakproof(s)");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "top_secret"));
}
