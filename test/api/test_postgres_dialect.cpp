#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_roles.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/enums/sql_compatibility.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

struct SequenceLog : StorageExtensionInfo {
	duckdb::mutex lock;
	unordered_map<string, vector<SequenceValue>> records;

	vector<SequenceValue> Records(const string &sequence) {
		duckdb::lock_guard<duckdb::mutex> guard(lock);
		return records[sequence];
	}
};

class PostgresDialectCatalog : public DuckCatalog {
public:
	PostgresDialectCatalog(AttachedDatabase &db, SequenceLog &log_p) : DuckCatalog(db), log(log_p) {
	}

	SqlCompatibility Compatibility() const override {
		return SqlCompatibility::POSTGRES;
	}
	bool LogsSequences() const override {
		return true;
	}
	void LogSequenceValue(const SequenceValue &value) override {
		duckdb::lock_guard<duckdb::mutex> guard(log.lock);
		log.records[value.entry->name.GetIdentifierName()].push_back(value);
	}

private:
	SequenceLog &log;
};

struct PostgresDialectStorageExtension : StorageExtension {
	explicit PostgresDialectStorageExtension(shared_ptr<SequenceLog> log = make_shared_ptr<SequenceLog>()) {
		storage_info = std::move(log);
		attach = [](optional_ptr<StorageExtensionInfo> log, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, PostgresDialectCatalog>(db, static_cast<SequenceLog &>(*log));
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

static unique_ptr<DuckDB> DialectDatabase(void (*configure)(DBConfig &) = nullptr) {
	DBConfig config;
	if (configure) {
		configure(config);
	}
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>());
	auto db = make_uniq<DuckDB>(nullptr, &config);
	REQUIRE_NO_FAIL(Connection(*db).Query("ATTACH 'dialect' AS pg (TYPE postgres_dialect)"));
	return db;
}

static void RequireError(Connection &con, const string &query, const string &message) {
	INFO(query);
	auto result = con.Query(query);
	REQUIRE_FAIL(result);
	INFO(result->GetError());
	REQUIRE(StringUtil::Contains(result->GetError(), message));
}

static string Rows(Connection &con, const string &query) {
	auto result = con.Query(query);
	if (result->HasError()) {
		return result->GetError();
	}
	string rows;
	for (idx_t col = 0; col < result->ColumnCount(); col++) {
		rows += (col > 0 ? "," : "") + result->ColumnName(col).GetIdentifierName();
	}
	for (idx_t row = 0; row < result->RowCount(); row++) {
		for (idx_t col = 0; col < result->ColumnCount(); col++) {
			rows += (col > 0 ? "," : " | ") + result->Collection().GetValue(col, row).ToString();
		}
	}
	return rows;
}

TEST_CASE("Columns that differ only in case", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE t(a INT, "A" INT))"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1, 20), (2, 10)"));

	SECTION("a subquery, CTE or view keeps both") {
		REQUIRE(Rows(con, R"(SELECT * FROM (SELECT a, "A" FROM t) ORDER BY a)") == "a,A | 1,20 | 2,10");
		REQUIRE(Rows(con, R"(SELECT "A" FROM (SELECT a, "A" FROM t) ORDER BY a)") == "A | 20 | 10");
		REQUIRE(Rows(con, R"(SELECT x, "X" FROM (SELECT a, "A" FROM t) s("X", x) ORDER BY x)") == "x,X | 10,2 | 20,1");
		REQUIRE(Rows(con, R"(WITH c AS (SELECT a, "A" FROM t) SELECT a - "A" AS d FROM c ORDER BY d)") ==
		        "d | -19 | -8");
		REQUIRE(Rows(con, R"(WITH c("X", x) AS (SELECT a, "A" FROM t) SELECT x, "X" FROM c ORDER BY x)") ==
		        "x,X | 10,2 | 20,1");
		REQUIRE(Rows(con, R"(WITH RECURSIVE r(n, "N") AS (SELECT 1, 10 UNION ALL SELECT n + 1, "N" * 2 FROM r
		                     WHERE n < 3) SELECT * FROM r ORDER BY n)") == "n,N | 1,10 | 2,20 | 3,40");

		REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE copied AS FROM (SELECT a, "A" FROM t))"));
		REQUIRE(Rows(con, "SELECT * FROM copied ORDER BY a") == "a,A | 1,20 | 2,10");

		REQUIRE_NO_FAIL(con.Query(R"(CREATE VIEW v AS SELECT a, "A" FROM t)"));
		REQUIRE_NO_FAIL(con.Query(R"(COMMENT ON COLUMN v."A" IS 'upper')"));
		for (auto &catalog : {"pg", "memory"}) {
			REQUIRE_NO_FAIL(con.Query("USE " + string(catalog)));
			REQUIRE(Rows(con, "SELECT * FROM pg.v ORDER BY a") == "a,A | 1,20 | 2,10");
			REQUIRE(Rows(con, R"(SELECT "A" FROM pg.v ORDER BY a)") == "A | 20 | 10");
			REQUIRE(Rows(con, "SELECT column_name, comment FROM duckdb_columns() WHERE table_name = 'v' "
			                  "ORDER BY column_index") == "column_name,comment | a,NULL | A,upper");
		}
	}
	SECTION("set operations keep both") {
		const string children = R"(SELECT a, "A" FROM t UNION ALL SELECT 3, 5)";
		REQUIRE(Rows(con, children + " ORDER BY a") == "a,A | 1,20 | 2,10 | 3,5");
		REQUIRE(Rows(con, children + R"( ORDER BY "A")") == "a,A | 3,5 | 2,10 | 1,20");
		const string by_name = R"(SELECT a, "A" FROM t UNION ALL BY NAME SELECT 5 AS "A", 3 AS a)";
		REQUIRE(Rows(con, by_name + " ORDER BY a") == "a,A | 1,20 | 2,10 | 3,5");
		REQUIRE(Rows(con, by_name + R"( ORDER BY "A")") == "a,A | 3,5 | 2,10 | 1,20");
	}
	SECTION("ORDER BY and GROUP BY tell them apart") {
		REQUIRE(Rows(con, R"(SELECT a, "A" FROM t ORDER BY a)") == "a,A | 1,20 | 2,10");
		REQUIRE(Rows(con, R"(SELECT a, "A" FROM t ORDER BY "A")") == "a,A | 2,10 | 1,20");
		REQUIRE(Rows(con, R"(SELECT a, "A" FROM t ORDER BY -"A")") == "a,A | 1,20 | 2,10");
		REQUIRE(Rows(con, R"(SELECT a AS x, "A" AS "X", x - "X" AS d FROM t ORDER BY "X")") ==
		        "x,X,d | 2,10,-8 | 1,20,-19");

		const string groups = R"((VALUES (1, 1), (1, 2), (1, 2)) s(a, "A") GROUP BY )";
		REQUIRE(Rows(con, R"(SELECT a, "A", count(*) AS n FROM )" + groups + R"(a, "A" ORDER BY n)") ==
		        "a,A,n | 1,1,1 | 1,2,2");
		REQUIRE(Rows(con, "SELECT count(*) AS n FROM " + groups + R"(a, "A" ORDER BY n)") == "n | 1 | 2");
		REQUIRE(Rows(con, R"(SELECT a, "A", count(*) AS n FROM )" + groups +
		                      R"(GROUPING SETS ((a), ("A")) ORDER BY a, "A")") ==
		        "a,A,n | 1,NULL,3 | NULL,1,1 | NULL,2,2");
	}
	SECTION("USING, NATURAL and lists of * tell them apart") {
		REQUIRE(Rows(con, R"(SELECT * FROM t JOIN t u USING (a, "A") ORDER BY a)") == "a,A | 1,20 | 2,10");
		REQUIRE(Rows(con, R"(SELECT * FROM t JOIN t u USING ("A") ORDER BY "A")") == "A,a,a | 10,2,2 | 20,1,1");
		REQUIRE(Rows(con, "SELECT * FROM t NATURAL JOIN t u ORDER BY a") == "a,A | 1,20 | 2,10");
		REQUIRE(Rows(con, R"(SELECT * FROM t NATURAL JOIN (SELECT 20 AS "A", 7 AS b) u)") == "A,a,b | 20,1,7");
		REQUIRE(Rows(con, "SELECT * EXCLUDE (a) FROM t ORDER BY 1") == "A | 10 | 20");
		REQUIRE(Rows(con, R"(SELECT * EXCLUDE ("A") FROM t ORDER BY 1)") == "a | 1 | 2");
		REQUIRE(Rows(con, "SELECT * REPLACE (a + 5 AS a) FROM t ORDER BY a") == "a,A | 6,20 | 7,10");
		REQUIRE(Rows(con, R"(SELECT * RENAME ("A" AS b) FROM t ORDER BY a)") == "a,b | 1,20 | 2,10");
	}
	SECTION("COPY writes both") {
		const auto path = TestCreatePath("columns_that_differ_only_in_case");
		REQUIRE_NO_FAIL(con.Query("COPY t TO '" + path + ".csv' (FORMAT csv, HEADER)"));
		REQUIRE(Rows(con, "SELECT split_part(content, chr(10), 1) AS header FROM read_text('" + path + ".csv')") ==
		        "header | a,A");
		REQUIRE_NO_FAIL(con.Query("COPY t TO '" + path + "' (FORMAT csv, PARTITION_BY (a))"));
		REQUIRE(Rows(con, "SELECT count(*) AS n FROM glob('" + path + "/a=*/*.csv')") == "n | 2");
	}
	SECTION("a name without such a pair is found in any case") {
		REQUIRE(Rows(con, R"(SELECT name FROM (SELECT 1 AS "Name"))") == "Name | 1");
		REQUIRE(
		    Rows(con,
		         R"(SELECT name, count(*) AS n FROM (SELECT 1 AS "Name") GROUP BY GROUPING SETS ((name), ("Name")))") ==
		    "Name,n | 1,1 | 1,1");
	}
	SECTION("a DuckDB session doesn't tell them apart") {
		REQUIRE_NO_FAIL(con.Query("USE memory"));
		REQUIRE(Rows(con, "SELECT * FROM (SELECT 1 AS a, 2 AS A)") == "a,A:1 | 1,2");
		REQUIRE(Rows(con, "SELECT a, count(*) AS n FROM (SELECT 1 AS a) GROUP BY GROUPING SETS ((a), (A))") ==
		        "a,n | 1,1 | 1,1");
	}
}

TEST_CASE("Foreign keys compare names as their catalog does", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);

	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE "T"(id INT PRIMARY KEY, parent INT REFERENCES t))"));
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_FAIL(con.Query(R"(CREATE TABLE "T"(id INT PRIMARY KEY, parent INT REFERENCES t))"));
	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE "T"(id INT PRIMARY KEY, parent INT REFERENCES "T"))"));

	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE referenced(a INT, "A" INT UNIQUE))"));
	RequireError(con, "CREATE TABLE referencing(a INT REFERENCES referenced(a))",
	             "does not have a primary key or unique constraint");
	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE referencing(a INT REFERENCES referenced("A")))"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO referenced VALUES (1, 2)"));
	REQUIRE_FAIL(con.Query("INSERT INTO referencing VALUES (1)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO referencing VALUES (2)"));
}

TEST_CASE("DuckDB's own tables keep a foreign key in their schema in the PostgreSQL dialect too", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);

	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA a"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA b"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a.p(id INT PRIMARY KEY)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE b.p(id INT PRIMARY KEY)"));
	RequireError(con, "CREATE TABLE b.c(x INT REFERENCES a.p(id))",
	             "Creating foreign keys across different schemas or catalogs is not supported");
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'a'"));
	RequireError(con, "CREATE TABLE b.c(x INT REFERENCES p(id))",
	             "Creating foreign keys across different schemas or catalogs is not supported");
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE b.c(x INT REFERENCES b.p(id))"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO b.p VALUES (1)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO b.c VALUES (1)"));
	REQUIRE_FAIL(con.Query("DELETE FROM b.p"));
}

TEST_CASE("Dropping a type drops each column of it", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE mood AS ENUM ('ok')"));
	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE t(a mood, "A" mood, b INT))"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES ('ok', 'ok', 1)"));
	REQUIRE_NO_FAIL(con.Query("DROP TYPE mood CASCADE"));
	REQUIRE(Rows(con, "SELECT * FROM t") == "b | 1");
}

TEST_CASE("Constraint names, comments and TRUNCATE follow PostgreSQL in its catalogs", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);
	REQUIRE_NO_FAIL(con.Query("USE pg"));

	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE named(a INT CONSTRAINT c CHECK (a > 0) CONSTRAINT "C" CHECK (a < 9)))"));
	REQUIRE_NO_FAIL(con.Query(R"(ALTER TABLE named DROP CONSTRAINT "C")"));
	RequireError(con, R"(ALTER TABLE named DROP CONSTRAINT "C")", R"(constraint "C" of table)");
	REQUIRE_NO_FAIL(con.Query("INSERT INTO named VALUES (10)"));
	RequireError(con, "INSERT INTO named VALUES (0)", "CHECK constraint failed");

	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE unnamed(a INT, "A" INT, CHECK (a > "A"), CHECK (a > 0 AND a < 9)))"));
	REQUIRE_NO_FAIL(con.Query("ALTER TABLE unnamed DROP CONSTRAINT unnamed_check"));
	REQUIRE_NO_FAIL(con.Query("ALTER TABLE unnamed DROP CONSTRAINT unnamed_a_check"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO unnamed VALUES (0, 1)"));

	REQUIRE_NO_FAIL(con.Query("CREATE VIEW v AS FROM named"));
	RequireError(con, "COMMENT ON VIEW named IS 'x'", R"("named" is not a view)");
	RequireError(con, "COMMENT ON TABLE v IS 'x'", R"("v" is not a table)");
	REQUIRE_NO_FAIL(con.Query("COMMENT ON TABLE named IS 'x'"));
	REQUIRE_NO_FAIL(con.Query("COMMENT ON VIEW v IS 'x'"));

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE referenced(id INT PRIMARY KEY)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE referencing(id INT REFERENCES referenced)"));
	RequireError(con, "TRUNCATE referenced", "cannot truncate a table referenced in a foreign key constraint");
	REQUIRE_NO_FAIL(con.Query("TRUNCATE referenced, referencing"));
}

TEST_CASE("Triggers compare names as their catalog does", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(con.Query(R"(CREATE TABLE t(a INT, "A" INT))"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fired(i INT)"));

	REQUIRE_NO_FAIL(con.Query("CREATE TRIGGER tr AFTER INSERT ON t FOR EACH STATEMENT INSERT INTO fired VALUES (1)"));
	RequireError(con,
	             R"(CREATE OR REPLACE TRIGGER "Tr" AFTER INSERT ON t FOR EACH ROW INSERT INTO fired VALUES (NEW.a))",
	             "Mixing FOR EACH STATEMENT and FOR EACH ROW triggers");
	REQUIRE_NO_FAIL(
	    con.Query("CREATE OR REPLACE TRIGGER tr AFTER INSERT ON t FOR EACH ROW INSERT INTO fired VALUES (NEW.a)"));

	REQUIRE_NO_FAIL(con.Query(R"(CREATE TRIGGER of_upper AFTER UPDATE OF "A" ON t INSERT INTO fired VALUES (1))"));
	REQUIRE_NO_FAIL(con.Query("ALTER TABLE t RENAME a TO b"));
	REQUIRE(Rows(con, "SELECT columns FROM duckdb_triggers() WHERE trigger_name = 'of_upper'") == "columns | [A]");
}

TEST_CASE("Row constructors and the default collation bind as in PostgreSQL", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);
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
	auto db = DialectDatabase();
	Connection con(*db);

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

TEST_CASE("Sequences keep values per session and log them ahead in a PostgreSQL catalog", "[api][dialect]") {
	auto log = make_shared_ptr<SequenceLog>();
	DBConfig config;
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>(log));
	DuckDB db(nullptr, &config);
	Connection con(db);
	Connection other(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'dialect' AS pg (TYPE postgres_dialect)"));
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(other.Query("USE pg"));
	auto require = [](Connection &session, const string &call, int64_t expected) {
		INFO(call);
		auto result = session.Query("SELECT " + call);
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(expected)}));
	};

	SECTION("currval is the session's own value") {
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE s"));
		require(con, "nextval('s')", 1);
		auto undefined = other.Query("SELECT currval('s')");
		REQUIRE_FAIL(undefined);
		REQUIRE(StringUtil::Contains(undefined->GetError(), "not yet defined in this session"));
		require(other, "nextval('s')", 2);
		require(con, "currval('s')", 1);
		require(con, "setval('s', 10, false)", 10);
		require(con, "currval('s')", 1);
		require(other, "nextval('s')", 10);
	}
	SECTION("a session takes the values it cached first") {
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE s CACHE 10"));
		require(con, "nextval('s')", 1);
		require(other, "nextval('s')", 11);
		require(con, "nextval('s')", 2);
		require(con, "setval('s', 50)", 50);
		require(con, "nextval('s')", 51);
		require(other, "nextval('s')", 12);
		REQUIRE_NO_FAIL(other.Query("ALTER SEQUENCE s RESTART WITH 100"));
		require(con, "currval('s')", 51);
		require(con, "nextval('s')", 100);
		require(other, "nextval('s')", 110);
	}
	SECTION("a block is as long as the sequence has values") {
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE s MAXVALUE 3 CACHE 9223372036854775807 CYCLE"));
		for (int64_t value : {1, 2, 3, 1, 2}) {
			require(con, "nextval('s')", value);
		}
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE ends MAXVALUE 3 CACHE 9223372036854775807"));
		for (int64_t value : {1, 2, 3}) {
			require(con, "nextval('ends')", value);
		}
		auto reached = con.Query("SELECT nextval('ends')");
		REQUIRE_FAIL(reached);
		REQUIRE(StringUtil::Contains(reached->GetError(), "reached maximum value of sequence \"ends\" (3)"));
	}
	SECTION("a value is logged before it is returned") {
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE s"));
		REQUIRE(log->Records("s").empty());
		for (int64_t value = 1; value <= 1000; value++) {
			require(value % 3 == 0 ? other : con, "nextval('s')", value);
			REQUIRE(log->Records("s").back().counter > value);
		}
		REQUIRE(log->Records("s").size() < 100);
		require(con, "max(nextval('s')) FROM range(100000)", 101000);
		REQUIRE(log->Records("s").back().counter > 101000);
		require(con, "setval('s', 7)", 7);
		auto records = log->Records("s");
		REQUIRE(records.back().last_value == 7);
		for (idx_t i = 1; i < records.size(); i++) {
			REQUIRE(records[i].usage_count > records[i - 1].usage_count);
		}
	}
	SECTION("a sequence of an open transaction is logged by its commit") {
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE s"));
		require(con, "nextval('s')", 1);
		REQUIRE(log->Records("s").empty());
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
		require(other, "nextval('s')", 2);
		REQUIRE(log->Records("s").back().counter > 2);
	}
	SECTION("START is within the range") {
		auto failed = con.Query("CREATE SEQUENCE s START 11 MAXVALUE 10");
		REQUIRE_FAIL(failed);
		REQUIRE(failed->GetErrorType() == ExceptionType::INVALID_INPUT);
		REQUIRE(StringUtil::Contains(failed->GetError(), "START value (11) cannot be greater than MAXVALUE (10)"));
		REQUIRE_FAIL(con.Query("CREATE SEQUENCE s START 0"));
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE memory.s START 11 MAXVALUE 10"));
	}
}

TEST_CASE("An exported and a copied PostgreSQL catalog keep their definitions", "[api][dialect]") {
	DBConfig config;
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto run = [&](const string &query) {
		INFO(query);
		REQUIRE_NO_FAIL(con.Query(query));
	};
	auto directory_of = [](const string &database) {
		return TestCreatePath("postgres_dialect_export_" + database);
	};
	auto exported_schema = [&](const string &database) {
		run("EXPORT DATABASE " + database + " TO '" + directory_of(database) + "'");
		auto result = con.Query("SELECT content FROM read_text('" + directory_of(database) + "/schema.sql')");
		REQUIRE_NO_FAIL(*result);
		return result->Collection().GetValue(0, 0).ToString();
	};
	for (auto &database : {"src", "imported", "copied"}) {
		run("ATTACH '" + string(database) + "' AS " + database + " (TYPE postgres_dialect)");
	}
	run("USE src");
	for (auto &statement : {
	         "CREATE SCHEMA s1",
	         "CREATE SCHEMA s2",
	         "CREATE TYPE s1.mood AS ENUM ('a', 'b')",
	         "CREATE TYPE s2.mood AS ENUM ('x', 'y')",
	         "CREATE TYPE s2.pair AS STRUCT(m s1.mood, n INTEGER)",
	         "CREATE TYPE s1.choice AS UNION(m s2.mood, p s2.pair)",
	         "CREATE MACRO s1.text_of(m s2.mood) AS m::VARCHAR",
	         "CREATE TABLE s1.typed(id SERIAL, m s2.mood, p s2.pair, c s1.choice, u UNION(m s2.mood, n INTEGER), "
	         "l s2.mood[], a s2.mood[2], mp MAP(s1.mood, s2.mood), s STRUCT(m s2.mood))",
	         "CREATE VIEW s1.moods(kind) AS SELECT m FROM s1.typed",
	         "COMMENT ON COLUMN s1.moods.kind IS 'a view column'",
	         "INSERT INTO s1.typed(m, p, l, a, mp, s) VALUES ('y', {'m': 'b', 'n': 1}, ['x', 'y'], ['y', 'x'], "
	         "MAP {'a': 'x'}, {'m': 'y'})",
	         "CREATE TYPE main.level AS ENUM ('low', 'high')",
	         "CREATE TABLE main.ranked(id SERIAL PRIMARY KEY, l main.level)",
	         "CREATE TABLE main.ranks(r INTEGER REFERENCES main.ranked (id))",
	         "INSERT INTO main.ranked(l) VALUES ('high')",
	         "INSERT INTO main.ranks VALUES (1)",
	     }) {
		run(statement);
	}
	const auto schema = exported_schema("src");
	for (auto &definition : {
	         "CREATE TYPE s2.pair AS STRUCT(m s1.mood, n INTEGER);",
	         "CREATE TYPE s1.choice AS UNION(m s2.mood, p s2.pair);",
	         "m s2.mood, p s2.pair, c s1.choice, u UNION(m s2.mood, n INTEGER), l s2.mood[], a s2.mood[2], "
	         "mp MAP(s1.mood, s2.mood), s STRUCT(m s2.mood)",
	         "COMMENT ON COLUMN s1.moods.kind IS 'a view column';",
	         "CREATE TYPE main.\"level\" AS ENUM",
	         "CREATE SEQUENCE main.ranked_id_seq",
	         "ALTER SEQUENCE main.ranked_id_seq OWNED BY ranked.id;",
	         "CREATE TABLE main.ranked(",
	         "CREATE TABLE main.ranks(r INTEGER, FOREIGN KEY (r) REFERENCES main.ranked(id));",
	     }) {
		INFO(definition);
		REQUIRE(StringUtil::Contains(schema, definition));
	}
	run("COPY FROM DATABASE src TO copied");
	run("COPY FROM DATABASE src TO memory");
	run("USE imported");
	run("IMPORT DATABASE '" + directory_of("src") + "'");
	run("DETACH src");
	for (auto &database : {"imported", "copied"}) {
		INFO(database);
		REQUIRE(exported_schema(database) == schema);
		run("USE " + string(database));
		run("INSERT INTO s1.typed(m, c) VALUES ('x', union_value(m := 'y'::s2.mood))");
		auto result = con.Query("SELECT id, s1.text_of(m), p.m::VARCHAR, l[1]::VARCHAR, s.m::VARCHAR, c.m::VARCHAR "
		                        "FROM s1.typed ORDER BY id");
		REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
		REQUIRE(CHECK_COLUMN(result, 1, {"y", "x"}));
		REQUIRE(CHECK_COLUMN(result, 2, {"b", Value()}));
		REQUIRE(CHECK_COLUMN(result, 3, {"x", Value()}));
		REQUIRE(CHECK_COLUMN(result, 4, {"y", Value()}));
		REQUIRE(CHECK_COLUMN(result, 5, {Value(), "y"}));
		result = con.Query("SELECT l::VARCHAR FROM main.ranks JOIN main.ranked ON r = id");
		REQUIRE(CHECK_COLUMN(result, 0, {"high"}));
		for (auto &type : {"s1.mood", "s2.mood", "s2.pair", "s1.choice"}) {
			INFO(type);
			REQUIRE_FAIL(con.Query("DROP TYPE " + string(type)));
		}
	}
	run("USE memory");
	con.context->RunFunctionInTransaction([&]() {
		for (auto &type : {QualifiedName("memory", "s1", "mood"), QualifiedName("memory", "s1", "choice")}) {
			auto &entry = Catalog::GetEntry<TypeCatalogEntry>(*con.context, type);
			REQUIRE(!TypeVisitor::Contains(entry.user_type, [](const LogicalType &current) {
				return ExtensionTypeInfo::CatalogOid(current).IsValid();
			}));
		}
	});
}

TEST_CASE("A sequence belongs to the table whose column its OWNED BY names", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);
	for (auto &statement : {
	         "USE pg",
	         "CREATE SCHEMA s",
	         "CREATE TABLE s.t(id INTEGER)",
	         "CREATE SEQUENCE s.created OWNED BY s.t.id",
	         "CREATE SEQUENCE s.altered",
	         "ALTER SEQUENCE s.altered OWNED BY s.t.id",
	         "ALTER TABLE s.t ADD COLUMN n SERIAL",
	     }) {
		INFO(statement);
		REQUIRE_NO_FAIL(con.Query(statement));
	}
	RequireError(con, "ALTER SEQUENCE s.altered OWNED BY t", "invalid OWNED BY option");
	RequireError(con, "CREATE SEQUENCE main.elsewhere OWNED BY s.t.id",
	             "sequence must be in same schema as table it is linked to");
	RequireError(con, "ALTER SEQUENCE s.altered OWNED BY s.missing.id", "missing\" does not exist");
	RequireError(con, "ALTER SEQUENCE s.altered OWNED BY s.t.missing",
	             "column \"missing\" of relation \"t\" does not exist");
	const string sequences = "SELECT sequence_name FROM duckdb_sequences() WHERE database_name = 'pg' ORDER BY 1";
	REQUIRE(Rows(con, sequences) == "sequence_name | altered | created | t_n_seq");
	REQUIRE_NO_FAIL(con.Query("DROP TABLE s.t"));
	REQUIRE(Rows(con, sequences) == "sequence_name");
}

TEST_CASE("Exported SQL functions and procedures stay what they are", "[api][dialect]") {
	DBConfig config;
	UseTestRoles(config);
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>());
	DuckDB db(nullptr, &config);
	PublishTestRoles(db);
	ExtensionLoader loader(*db.instance, "void_type");
	loader.RegisterType("void", LogicalType(LogicalTypeId::SQLNULL).WithAlias("void"));
	Connection con(db);
	ActAs(con, TEST_ADMIN);
	auto run = [&](const string &query) {
		INFO(query);
		REQUIRE_NO_FAIL(con.Query(query));
	};
	auto directory_of = [](const string &database) {
		return TestCreatePath("postgres_dialect_functions_" + database);
	};
	auto exported_schema = [&](const string &database) {
		run("EXPORT DATABASE " + database + " TO '" + directory_of(database) + "'");
		auto result = con.Query("SELECT content FROM read_text('" + directory_of(database) + "/schema.sql')");
		REQUIRE_NO_FAIL(*result);
		return result->Collection().GetValue(0, 0).ToString();
	};
	auto require_rows = [&](const string &query, const string &rows) {
		INFO(query);
		REQUIRE(Rows(con, query) == rows);
	};
	for (auto &database : {"src", "imported"}) {
		run("ATTACH '" + string(database) + "' AS " + database + " (TYPE postgres_dialect)");
	}
	run("USE src");
	run("CREATE SCHEMA s1");
	run("CREATE TABLE s1.entries(x INTEGER)");
	run("INSERT INTO s1.entries VALUES (1), (5)");
	const vector<string> definitions = {
	    "CREATE FUNCTION main.written (a INTEGER, b INTEGER DEFAULT 2) RETURNS INTEGER LANGUAGE sql IMMUTABLE "
	    "AS 'SELECT a + $2';",
	    R"(CREATE FUNCTION main.returned ("$1" INTEGER, b VARCHAR) RETURNS VARCHAR LANGUAGE sql STABLE STRICT )"
	    "RETURN (concat($1, b));",
	    "CREATE FUNCTION main.queried (a INTEGER) RETURNS INTEGER LANGUAGE sql STRICT "
	    "BEGIN ATOMIC SELECT max(x) FROM s1.entries WHERE (x > (SELECT $1)); END;",
	    "CREATE FUNCTION main.split (INOUT total INTEGER, part INTEGER, OUT rest INTEGER) LANGUAGE sql "
	    "AS 'SELECT part, total - part';",
	    "CREATE FUNCTION main.strict_split (INOUT total INTEGER, part INTEGER, OUT rest INTEGER) LANGUAGE sql STRICT "
	    "BEGIN ATOMIC SELECT part, total; END;",
	    R"(CREATE FUNCTION main.unnamed ("$1" INTEGER, OUT column1 INTEGER, INOUT "$2" INTEGER) LANGUAGE sql )"
	    "AS 'SELECT $1, $2';",
	    "CREATE FUNCTION main.one_output (OUT x BIGINT) LANGUAGE sql AS 'SELECT 7';",
	    R"(CREATE FUNCTION main.records (n INTEGER, OUT i BIGINT, OUT "label" VARCHAR) RETURNS SETOF record )"
	    "LANGUAGE sql AS 'SELECT range, ''row'' FROM range(n)';",
	    "CREATE FUNCTION main.numbers (n INTEGER, OUT i BIGINT) RETURNS SETOF BIGINT LANGUAGE sql "
	    "AS 'SELECT range FROM range(n)';",
	    R"(CREATE FUNCTION main.labelled (a INTEGER) RETURNS TABLE(x INTEGER, "odd name" VARCHAR) LANGUAGE sql STRICT )"
	    "BEGIN ATOMIC SELECT x, 'row' FROM s1.entries WHERE (x > $1); END;",
	    R"(CREATE FUNCTION main."definer" () RETURNS INTEGER LANGUAGE sql SECURITY DEFINER SET search_path TO 's1' )"
	    "AS 'SELECT max(x) FROM entries';",
	    "CREATE FUNCTION main.quiet (x INTEGER) RETURNS void LANGUAGE sql BEGIN ATOMIC SELECT x; END, "
	    "(x VARCHAR) RETURNS void LANGUAGE sql BEGIN ATOMIC SELECT x; END;",
	    "CREATE MACRO main.strict_macro (a, b := 5) STRICT AS (concat(a, b));",
	    "CREATE PROCEDURE main.add_entry (x INTEGER) LANGUAGE sql AS 'INSERT INTO s1.entries VALUES (x)', "
	    "(x INTEGER, y INTEGER) LANGUAGE sql AS 'INSERT INTO s1.entries VALUES (x + y)';",
	};
	for (auto &definition : definitions) {
		run(definition);
	}
	const auto schema = exported_schema("src");
	INFO(schema);
	for (auto &definition : definitions) {
		INFO(definition);
		REQUIRE(StringUtil::Contains(schema, definition));
	}
	run("USE imported");
	run("IMPORT DATABASE '" + directory_of("src") + "'");
	REQUIRE(exported_schema("imported") == schema);
	for (auto &database : {"src", "imported"}) {
		INFO(database);
		run("USE " + string(database));
		require_rows("SELECT written(1) AS r, written(1, 10) AS s", "r,s | 3,11");
		require_rows("SELECT returned(1, 'a') AS r, returned(NULL, 'a') AS s", "r,s | 1a,NULL");
		require_rows("SELECT queried(2) AS r, queried(NULL) AS s, definer() AS t", "r,s,t | 5,NULL,5");
		require_rows("SELECT * FROM split(7, 2)", "total,rest | 2,5");
		require_rows("SELECT strict_split(7, 2) AS r, strict_split(NULL, 2) AS s",
		             "r,s | {'total': 2, 'rest': 7},NULL");
		require_rows("SELECT * FROM unnamed(1, 2)", "column1,column2 | 1,2");
		require_rows("SELECT one_output() AS r", "r | 7");
		require_rows("SELECT * FROM records(2) ORDER BY i", "i,label | 0,row | 1,row");
		require_rows("SELECT * FROM numbers(2) ORDER BY i", "i | 0 | 1");
		require_rows("SELECT * FROM labelled(2)", "x,odd name | 5,row");
		require_rows("SELECT count(*) AS n FROM labelled(NULL)", "n | 0");
		require_rows("SELECT quiet(1) IS NULL AS r, quiet('a') IS NULL AS s", "r,s | true,true");
		require_rows("SELECT strict_macro(1) AS r, strict_macro(NULL) AS s", "r,s | 15,NULL");
		run("CALL add_entry(7)");
		run("CALL add_entry(1, 2)");
		require_rows("SELECT x FROM s1.entries ORDER BY x", "x | 1 | 3 | 5 | 7");
	}
}

TEST_CASE("A function a built-in of the other kind shadows is called when its argument types match better",
          "[api][dialect][roles]") {
	auto db = DialectDatabase(UseTestRoles);
	PublishTestRoles(*db);
	Connection con(*db);
	ActAs(con, TEST_ADMIN);
	for (auto &statement : {
	         "USE pg",
	         "CREATE FUNCTION main.range(a VARCHAR) RETURNS INTEGER LANGUAGE sql AS 'SELECT length(a)'",
	         "CREATE FUNCTION main.glob(a INTEGER, OUT x INTEGER, OUT y INTEGER) LANGUAGE sql AS 'SELECT a, a * 2'",
	         "CREATE FUNCTION main.split(a INTEGER, b INTEGER) RETURNS SETOF INTEGER LANGUAGE sql "
	         "AS 'SELECT generate_series(a, b)'",
	     }) {
		INFO(statement);
		REQUIRE_NO_FAIL(con.Query(statement));
	}
	REQUIRE(Rows(con, "SELECT * FROM range('abc')") == "range | 3");
	REQUIRE(Rows(con, "SELECT * FROM range(2)") == "range | 0 | 1");
	REQUIRE(Rows(con, "SELECT * FROM glob(3)") == "x,y | 3,6");
	REQUIRE(Rows(con, "SELECT split(1, 3) AS n") == "n | 1 | 2 | 3");
	REQUIRE(Rows(con, "SELECT split(1, 3) + 1 AS n") == "n | 2 | 3 | 4");
	REQUIRE(Rows(con, "SELECT split('a,b', ',') AS s") == "s | [a, b]");
	REQUIRE_NO_FAIL(con.Query("DROP FUNCTION split(INTEGER, INTEGER)"));
	REQUIRE_FAIL(con.Query("SELECT split(1, 3)"));
}

TEST_CASE("The body of a void SQL function stays as it is when an overload is added", "[api][dialect]") {
	auto db = DialectDatabase();
	ExtensionLoader loader(*db->instance, "void_type");
	loader.RegisterType("void", LogicalType(LogicalTypeId::SQLNULL).WithAlias("void"));
	Connection con(*db);
	const string body = "SELECT macro_definition FROM duckdb_functions() WHERE function_name = 'quiet' "
	                    "AND parameter_types = ['INTEGER']";
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(con.Query("CREATE FUNCTION quiet(x INTEGER) RETURNS void BEGIN ATOMIC SELECT x; END"));
	const auto created = Rows(con, body);
	REQUIRE(StringUtil::Contains(created, "SELECT x"));
	REQUIRE_NO_FAIL(con.Query("CREATE FUNCTION quiet(x VARCHAR) RETURNS void BEGIN ATOMIC SELECT x; END"));
	REQUIRE(Rows(con, body) == created);
	REQUIRE_NO_FAIL(con.Query("ALTER FUNCTION quiet(INTEGER) STABLE"));
	REQUIRE(Rows(con, body) == created);
}

TEST_CASE("A view of a PostgreSQL catalog reads the schema that is named like its database", "[api][dialect]") {
	DBConfig config;
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	for (auto &statement : {
	         "ATTACH 'dialect' AS app (TYPE postgres_dialect)",
	         "USE app",
	         "CREATE TABLE app.main.t(a INTEGER)",
	         "INSERT INTO app.main.t VALUES (2)",
	         "CREATE MACRO app.main.f(x) AS x + 200",
	         "CREATE VIEW app.main.before AS SELECT app.t.a FROM app.t",
	         "CREATE SCHEMA app",
	         "CREATE TABLE app.t(a INTEGER)",
	         "INSERT INTO app.t VALUES (1)",
	         "CREATE MACRO app.f(x) AS x + 100",
	         "CREATE TYPE app.mood AS ENUM ('low', 'high')",
	         "CREATE VIEW main.in_schema AS SELECT app.t.a, app.f(app.t.a) AS f, 'low'::app.mood AS m FROM app.t",
	         "CREATE VIEW main.in_database AS SELECT app.main.t.a, app.main.f(a) AS f FROM app.main.t",
	     }) {
		INFO(statement);
		REQUIRE_NO_FAIL(con.Query(statement));
	}
	auto result = con.Query("SELECT a, f, m::VARCHAR FROM main.in_schema");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {101}));
	REQUIRE(CHECK_COLUMN(result, 2, {"low"}));
	result = con.Query("SELECT a, f FROM main.in_database");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(CHECK_COLUMN(result, 1, {202}));
	result = con.Query("SELECT a FROM main.before");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	result = con.Query("SELECT count(*) FROM duckdb_views() WHERE contains(sql, 'app.main')");
	REQUIRE(CHECK_COLUMN(result, 0, {0}));
}

TEST_CASE("Virtual generated columns of a PostgreSQL catalog are the same for every reader", "[api][dialect]") {
	auto db = DialectDatabase();
	Connection con(*db);
	REQUIRE_NO_FAIL(con.Query("USE pg"));
	REQUIRE_NO_FAIL(con.Query("CREATE FUNCTION twice(x INT) RETURNS INT LANGUAGE sql IMMUTABLE RETURN x * 2"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(a INT, b INT GENERATED ALWAYS AS (a * 2) VIRTUAL)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (21)"));
	REQUIRE(Rows(con, "SELECT b FROM t") == "b | 42");
	RequireError(con, "CREATE TABLE u(a INT, b DOUBLE GENERATED ALWAYS AS (random()) VIRTUAL)",
	             "generation expression is not immutable");
	RequireError(con, "CREATE TABLE u(a INT, b TEXT GENERATED ALWAYS AS (now()::TEXT) VIRTUAL)",
	             "generation expression is not immutable");
	RequireError(con, "CREATE TABLE u(a INT, b INT GENERATED ALWAYS AS (twice(a)) VIRTUAL)",
	             "generation expression uses user-defined function");
}

TEST_CASE("Column privileges tell columns apart that differ only in case", "[api][dialect][roles]") {
	auto db = DialectDatabase(UseTestRoles);
	PublishTestRoles(*db);
	Connection admin(*db);
	Connection reader(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(reader, TEST_READER);
	REQUIRE_NO_FAIL(admin.Query("USE pg"));
	REQUIRE_NO_FAIL(reader.Query("USE pg"));
	REQUIRE_NO_FAIL(admin.Query(R"(CREATE TABLE t(a INT, "A" INT))"));
	REQUIRE_NO_FAIL(admin.Query("INSERT INTO t VALUES (1, 2)"));
	REQUIRE_NO_FAIL(admin.Query(R"(CREATE VIEW v AS SELECT a, "A" FROM t)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE lower_only(a INT)"));
	RequireError(admin, R"(GRANT SELECT ("A") ON lower_only TO reader)", "does not exist");
	for (string relation : {"t", "v"}) {
		const auto from = " FROM " + relation;
		const auto grantee = " ON " + relation + " TO reader";
		REQUIRE_NO_FAIL(admin.Query("GRANT SELECT (a)" + grantee));
		REQUIRE(Rows(reader, "SELECT a" + from) == "a | 1");
		RequireError(reader, R"(SELECT "A")" + from, "permission denied for");
		RequireError(reader, "SELECT *" + from, "permission denied for");
		REQUIRE_NO_FAIL(admin.Query("REVOKE SELECT (a) ON " + relation + " FROM reader"));
		REQUIRE_NO_FAIL(admin.Query(R"(GRANT SELECT ("A"))" + grantee));
		REQUIRE(Rows(reader, R"(SELECT "A")" + from) == "A | 2");
		RequireError(reader, "SELECT a" + from, "permission denied for");
		REQUIRE_NO_FAIL(admin.Query(R"(GRANT SELECT (a, "A"))" + grantee));
		REQUIRE(Rows(reader, "SELECT *" + from) == "a,A | 1,2");
	}
}

TEST_CASE("INSERT, UPDATE and MERGE compare column names as their catalog does", "[api][dialect]") {
	DBConfig config;
	StorageExtension::Register(config, "postgres_dialect", make_shared_ptr<PostgresDialectStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto run = [&](const string &query) {
		INFO(query);
		REQUIRE_NO_FAIL(con.Query(query));
	};
	auto require = [&](const string &query, const vector<vector<Value>> &columns) {
		INFO(query);
		auto result = con.Query(query);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->ColumnCount() == columns.size());
		for (idx_t i = 0; i < columns.size(); i++) {
			REQUIRE(CHECK_COLUMN(result, i, columns[i]));
		}
	};
	run("ATTACH 'dialect' AS pg (TYPE postgres_dialect)");
	run("USE pg");
	run(R"(CREATE TABLE t(a INTEGER PRIMARY KEY, "A" INTEGER DEFAULT 7))");
	const string rows = R"(SELECT a, "A" FROM t ORDER BY a)";

	SECTION("ON CONFLICT") {
		run("INSERT INTO t(a) VALUES (1) ON CONFLICT (a) DO NOTHING");
		require(rows, {{1}, {7}});
		run(R"(INSERT INTO t VALUES (1, 8), (2, 9) ON CONFLICT (a) DO UPDATE SET "A" = excluded."A")");
		require(rows, {{1, 2}, {8, 9}});
		run(R"(INSERT INTO t("A", a) VALUES (10, 1), (DEFAULT, 3)
		       ON CONFLICT (a) DO UPDATE SET "A" = excluded."A" + t."A" WHERE t.a < excluded."A")");
		require(rows, {{1, 2, 3}, {18, 9, 7}});
		run(R"(INSERT OR REPLACE INTO t("A", a) VALUES (11, 2))");
		require(rows, {{1, 2, 3}, {18, 11, 7}});
		require(R"(INSERT INTO t VALUES (3, 12) ON CONFLICT (a) DO UPDATE SET "A" = excluded."A" RETURNING "A", a)",
		        {{12}, {3}});
		auto refused = con.Query(R"(INSERT INTO t VALUES (3, 3) ON CONFLICT ("A") DO NOTHING)");
		REQUIRE_FAIL(refused);
		REQUIRE(StringUtil::Contains(refused->GetError(), "not referenced by a UNIQUE/PRIMARY KEY"));
	}
	SECTION("ON CONFLICT of a key that has both columns") {
		run(R"(CREATE TABLE pairs(a INTEGER, "A" INTEGER, v INTEGER, PRIMARY KEY (a, "A")))");
		run("INSERT INTO pairs VALUES (1, 2, 0), (2, 1, 0)");
		run(R"(INSERT INTO pairs VALUES (1, 2, 1), (1, 1, 1) ON CONFLICT (a, "A") DO UPDATE SET v = excluded.v)");
		require(R"(SELECT a, "A", v FROM pairs ORDER BY a, "A")", {{1, 1, 2}, {1, 2, 1}, {1, 1, 0}});
	}
	SECTION("ON CONFLICT with a stored generated column") {
		run(R"(CREATE TABLE generated(a INTEGER PRIMARY KEY, "A" INTEGER DEFAULT 7,
		                              g INTEGER GENERATED ALWAYS AS ("A" * 10) STORED))");
		run("INSERT INTO generated(a) VALUES (1), (2) ON CONFLICT (a) DO NOTHING");
		run(R"(INSERT INTO generated(a, "A") VALUES (1, 8), (3, 9) ON CONFLICT (a) DO UPDATE SET "A" = excluded.g)");
		require(R"(SELECT a, "A", g FROM generated ORDER BY a)", {{1, 2, 3}, {80, 7, 9}, {800, 70, 90}});
	}
	SECTION("UPDATE and MERGE") {
		run("INSERT INTO t VALUES (1, 8), (2, 9)");
		run(R"(UPDATE t SET "A" = DEFAULT WHERE a = 1)");
		require(rows, {{1, 2}, {7, 9}});
		run(R"(UPDATE t SET "A" = a + "A")");
		require(rows, {{1, 2}, {8, 11}});
		run(R"(MERGE INTO t USING (VALUES (1, 20), (3, 30), (4, 40)) s(k, v) ON t.a = s.k
		       WHEN MATCHED THEN UPDATE SET "A" = s.v
		       WHEN NOT MATCHED AND s.k = 3 THEN INSERT ("A", a) VALUES (s.v, s.k)
		       WHEN NOT MATCHED THEN INSERT (a) VALUES (s.k))");
		require(rows, {{1, 2, 3, 4}, {20, 11, 30, 7}});
	}
	SECTION("a DuckDB catalog finds a name in any case and returns the column's own") {
		run("USE memory");
		run(R"(CREATE TABLE named("Id" INTEGER PRIMARY KEY, x INTEGER))");
		for (auto &statement : {
		         "INSERT INTO named VALUES (1, 2)",
		         "INSERT INTO named VALUES (1, 4) ON CONFLICT (ID) DO UPDATE SET X = EXCLUDED.X",
		         "UPDATE named SET X = 3",
		         "DELETE FROM named",
		     }) {
			INFO(statement);
			auto result = con.Query(string(statement) + " RETURNING ID, #2, id + x");
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->ColumnName(0).GetIdentifierName() == "Id");
			REQUIRE(result->ColumnName(1).GetIdentifierName() == "x");
			REQUIRE(result->ColumnName(2).GetIdentifierName() == "?column?");
		}
	}
}
