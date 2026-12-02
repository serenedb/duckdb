#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/enums/sql_compatibility.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

class PostgresDialectCatalog : public DuckCatalog {
public:
	explicit PostgresDialectCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

	SqlCompatibility Compatibility() const override {
		return SqlCompatibility::POSTGRES;
	}
};

struct PostgresDialectStorageExtension : StorageExtension {
	PostgresDialectStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, PostgresDialectCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("Patterns and divisions in both SQL dialects", "[api][dialect]") {
	DBConfig config;
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'dialect' AS pg (TYPE postgres_dialect)"));

	string catalog = "memory";
	auto division_error = ExceptionType::INVALID_INPUT;
	SECTION("DuckDB") {
	}
	SECTION("PostgreSQL") {
		catalog = "pg";
		division_error = ExceptionType::DIVIDE_BY_ZERO;
	}
	REQUIRE_NO_FAIL(con.Query("USE " + catalog));

	const vector<pair<string, bool>> matches {
	    {R"('a%' LIKE ANY (ARRAY['a\%']))", true},
	    {R"('ab' LIKE ANY (ARRAY['a\%']))", false},
	    {R"('ab' LIKE ANY (ARRAY['a\%', 'a%']))", true},
	    {R"('a\b' LIKE ANY (ARRAY['a\\b']))", true},
	    {R"('a%' NOT LIKE ANY (ARRAY['a\%']))", false},
	    {R"('ab' NOT LIKE ANY (ARRAY['a\%']))", true},
	    {R"('a_' LIKE ALL (ARRAY['a\_', 'a_']))", true},
	    {R"('ab' LIKE ALL (ARRAY['a\_', 'a_']))", false},
	    {R"('ab' NOT LIKE ALL (ARRAY['a\_', 'a\%']))", true},
	    {R"('A%' ILIKE ANY (ARRAY['a\%']))", true},
	    {R"('AB' ILIKE ANY (ARRAY['a\%']))", false},
	    {R"('AB' NOT ILIKE ANY (ARRAY['a\%']))", true},
	    {R"('A_' ILIKE ALL (ARRAY['a\_', 'a_']))", true},
	    {R"('A%' NOT ILIKE ALL (ARRAY['a\_', 'a\%']))", false},
	};
	for (auto &match : matches) {
		INFO(match.first);
		auto result = con.Query("SELECT " + match.first);
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BOOLEAN(match.second)}));
	}
	auto result = con.Query(R"(SELECT s LIKE ANY (ARRAY['x', p]), s ILIKE ALL (ARRAY[p, '__'])
	                           FROM (VALUES ('a%', 'a\%'), ('ab', 'a\%'), ('A%', 'a\%')) t(s, p))");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BOOLEAN(true), Value::BOOLEAN(false), Value::BOOLEAN(false)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::BOOLEAN(true), Value::BOOLEAN(false), Value::BOOLEAN(true)}));

	const vector<string> divisions {
	    "1 % 0",
	    "decimal_division(1.00, 0.00)",
	    "decimal_division(1::DECIMAL(40,0), 0::DECIMAL(40,0))",
	};
	for (auto &division : divisions) {
		INFO(division);
		auto failed = con.Query("SELECT " + division);
		REQUIRE_FAIL(failed);
		REQUIRE(failed->GetErrorType() == division_error);
		REQUIRE(StringUtil::Contains(failed->GetError(), "Division by zero in expression"));
	}
}
