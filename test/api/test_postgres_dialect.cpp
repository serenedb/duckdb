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

TEST_CASE("Row constructors and the default collation bind as in PostgreSQL", "[api][dialect]") {
	DBConfig config;
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'dialect' AS pg (TYPE postgres_dialect)"));
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE points(id INTEGER, x INTEGER, y INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO points VALUES (1, 1, 1), (2, 1, NULL)"));
	auto require = [&](const string &expression, const vector<Value> &expected) {
		INFO(expression);
		auto result = con.Query("SELECT " + expression + " FROM points ORDER BY id");
		REQUIRE(CHECK_COLUMN(result, 0, expected));
	};

	SECTION("a row that a macro takes is a value") {
		REQUIRE_NO_FAIL(con.Query("CREATE MACRO is_open(r) AS r = ROW(1, NULL::INTEGER)"));
		REQUIRE_NO_FAIL(con.Query("CREATE MACRO within_bounds(r) AS r BETWEEN ROW(1, 1) AND ROW(5, 5)"));
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE calls"));
		require("ROW(x, y) = ROW(1, NULL::INTEGER)", {Value(), Value()});
		require("is_open(ROW(x, y))", {false, true});
		require("within_bounds(ROW(nextval('calls'), 1))", {true, true});
		require("nextval('calls')", {3, 4});
	}
	SECTION("exported SQL compares rows as values where the query does") {
		REQUIRE_NO_FAIL(con.Query("SET debug_verify_statement = 'explain_sql_strict'"));
		require("CASE ROW(x, y) WHEN ROW(1, NULL::INTEGER) THEN true ELSE false END", {false, true});
		require("ROW(ROW(x, y)) = ROW(ROW(1, NULL::INTEGER))", {false, true});
		require("ROW(ROW(y, 'POINT (1 2)'::GEOMETRY('OGC:CRS84'))) = "
		        "ROW(ROW(NULL::INTEGER, 'POINT (1 2)'::GEOMETRY('OGC:CRS84')))",
		        {false, true});
		require("ROW(ROW(y, ROW())) = ROW(ROW(CASE WHEN id = 1 THEN 1 END, ROW()))", {true, true});
		require("ROW(ROW(y, ROW())) <= ROW(ROW(CASE WHEN id = 1 THEN 1 END, ROW()))", {true, true});
	}
	SECTION("COLLATE \"default\" is the default collation of the session") {
		REQUIRE_NO_FAIL(con.Query("SET default_collation = 'nocase'"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE people(name VARCHAR COLLATE \"default\")"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO people VALUES ('b'), ('A'), ('C')"));
		auto result = con.Query("SELECT count(*) FROM people WHERE name = 'c'");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
		for (auto &key : {"name", "n", "1"}) {
			INFO(key);
			result = con.Query("SELECT name AS n FROM people ORDER BY " + string(key) + " COLLATE \"default\"");
			REQUIRE(CHECK_COLUMN(result, 0, {"A", "b", "C"}));
		}
	}
}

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
