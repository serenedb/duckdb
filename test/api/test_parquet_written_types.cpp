#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

using namespace duckdb;

static bool AddressToVarchar(Vector &source, Vector &result, idx_t count, CastParameters &) {
	auto &address = StructVector::GetEntries(source)[1];
	UnaryExecutor::Execute<hugeint_t, string_t>(address, result, count, [&](const hugeint_t &value) {
		return StringVector::AddString(result, "#" + value.ToString());
	});
	return true;
}

TEST_CASE("Parquet files hold types with an own text as that text", "[api][parquet]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("parquet")) {
		return;
	}
	ExtensionLoader loader(*db.instance, "parquet_written_types");
	const auto storage = LogicalType::STRUCT({{"family", LogicalType::UTINYINT}, {"number", LogicalType::HUGEINT}});
	const auto address = storage.WithAlias("address");
	loader.RegisterType("address", address);
	loader.RegisterType("plain_address", storage.WithAlias("plain_address"));
	loader.RegisterType("big", LogicalType(LogicalType::HUGEINT).WithAlias("big"));
	loader.RegisterCastFunction(address, LogicalType::VARCHAR, BoundCastInfo(AddressToVarchar));
	Connection con(db);

	const auto path = TestCreatePath("written_types.parquet");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT v::address AS own, [v::address] AS list, {'a': v::address, 'b': 1} AS "
	                          "field, v::plain_address AS plain, 5::big AS number "
	                          "FROM (SELECT {'family': 4, 'number': i} AS v FROM range(2) t(i))) TO '" +
	                          path + "'"));
	auto result = con.Query("SELECT typeof(own), typeof(list), typeof(field), typeof(plain), typeof(number) FROM '" +
	                        path + "' LIMIT 1");
	REQUIRE(CHECK_COLUMN(result, 0, {"VARCHAR"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"VARCHAR[]"}));
	REQUIRE(CHECK_COLUMN(result, 2, {"STRUCT(a VARCHAR, b INTEGER)"}));
	REQUIRE(CHECK_COLUMN(result, 3, {"STRUCT(\"family\" UTINYINT, number DECIMAL(39,0))"}));
	REQUIRE(CHECK_COLUMN(result, 4, {"DECIMAL(39,0)"}));
	result = con.Query("SELECT own, list[1], field.a FROM '" + path + "' ORDER BY own");
	REQUIRE(CHECK_COLUMN(result, 0, {"#0", "#1"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"#0", "#1"}));
	REQUIRE(CHECK_COLUMN(result, 2, {"#0", "#1"}));
}
