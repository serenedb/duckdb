#include "catch.hpp"
#include "test_helpers.hpp"

#include <functional>
#include <pthread.h>

using namespace duckdb;

namespace {

constexpr idx_t SMALLEST_FRAME = 40;
constexpr idx_t SMALLEST_CTE_FRAME = 80;

struct StackQuery {
	Connection &con;
	const string &sql;
	unique_ptr<QueryResult> result;
};

unique_ptr<QueryResult> QueryOnStack(Connection &con, const string &sql, idx_t stack_size) {
	StackQuery query {con, sql, nullptr};
	pthread_attr_t attributes;
	REQUIRE(pthread_attr_init(&attributes) == 0);
	REQUIRE(pthread_attr_setstacksize(&attributes, stack_size) == 0);
	pthread_t thread;
	auto error = pthread_create(
	    &thread, &attributes,
	    [](void *data) -> void * {
		    auto &query = *static_cast<StackQuery *>(data);
		    query.result = query.con.Query(query.sql);
		    return nullptr;
	    },
	    &query);
	pthread_attr_destroy(&attributes);
	REQUIRE(error == 0);
	REQUIRE(pthread_join(thread, nullptr) == 0);
	return std::move(query.result);
}

bool ExceedsStackDepth(QueryResult &result) {
	if (!result.HasError()) {
		return false;
	}
	REQUIRE_THAT(result.GetError(), Catch::Matchers::Contains("stack depth limit exceeded"));
	return true;
}

} // namespace

TEST_CASE("Test that statements nested once per element do not overflow the stack", "[api]") {
	constexpr idx_t STACK_SIZE = 1024 * 1024;
	constexpr idx_t LEVELS = STACK_SIZE / SMALLEST_FRAME;
	constexpr idx_t CTE_LEVELS = STACK_SIZE / SMALLEST_CTE_FRAME;

	auto nest = [](const string &open, const string &element, const string &close) {
		return StringUtil::Repeat(open, LEVELS) + element + StringUtil::Repeat(close, LEVELS);
	};
	auto repeat = [](const string &element, const string &separator) {
		return element + StringUtil::Repeat(separator + element, LEVELS);
	};
	auto ctes = [](const std::function<string(idx_t)> &body) {
		string result = "WITH c0 AS (" + body(0) + ")";
		for (idx_t i = 1; i < CTE_LEVELS; i++) {
			result += ", c" + to_string(i) + " AS (" + body(i) + ")";
		}
		return result;
	};

	const vector<string> queries {
	    "SELECT 1 FROM t GROUP BY " + nest("row(", "i", ")"),
	    "SELECT count(*) FROM t GROUP BY " + nest("GROUPING SETS (", "i", ")"),
	    "SELECT * FROM t PIVOT (count(*) FOR i IN (" + nest("row(", "1", ")") + "))",
	    "SELECT " + repeat("(SELECT 1)", ", "),
	    "SELECT DISTINCT " + repeat("(SELECT 1)", ", "),
	    "SELECT i FROM t WHERE " + repeat("(SELECT true)", " AND "),
	    "SELECT i FROM t WHERE " + repeat("EXISTS (SELECT 1)", " AND "),
	    "SELECT i FROM t WHERE " + repeat("i IN (SELECT 1)", " AND "),
	    "SELECT (SELECT [i, " + repeat("(SELECT 1)", ", ") + "]) FROM t",
	    "MERGE INTO t USING (SELECT 1 AS j) s ON i = j AND " + repeat("EXISTS (SELECT 1)", " AND ") +
	        " WHEN MATCHED THEN DELETE",
	    ctes([](idx_t) { return "INSERT INTO t VALUES (1)"; }) + " SELECT 1",
	    ctes([](idx_t) { return "SELECT 1"; }) + " SELECT (SELECT 1)",
	    ctes([](idx_t i) { return i == 0 ? "SELECT 1" : "SELECT * FROM c" + to_string(i - 1); }) + " SELECT * FROM c" +
	        to_string(CTE_LEVELS - 1),
	    "SELECT count(*) FROM t a LEFT JOIN t b ON " + repeat("a.i + b.i > 0", " AND "),
	    "SELECT count(*) FROM t a LEFT JOIN t b ON a.i = b.i AND " + repeat("a.i + b.i > 0", " AND "),
	    "SELECT count(*) FROM t a ASOF JOIN t b ON a.i >= b.i AND " + repeat("a.i + b.i > 0", " AND "),
	    "SELECT count(*) FROM t a, t b WHERE (a.i = b.i AND " + repeat("a.i + 1 > 0", " AND ") +
	        ") OR (a.i <> b.i AND " + repeat("a.i + 2 > 0", " AND ") + ")",
	};

	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT 1 AS i"));
	for (auto &sql : queries) {
		INFO(sql.substr(0, 100));
		auto result = QueryOnStack(con, sql, STACK_SIZE);
		ExceedsStackDepth(*result);
	}
}

TEST_CASE("Test that the cost of nested casts does not overflow the stack", "[api]") {
	constexpr idx_t STACK_SIZE = 2 * 1024 * 1024;

	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT 1 AS a, 'x'::BLOB AS b"));
	for (idx_t casts = 25;; casts += 25) {
		auto result = QueryOnStack(con,
		                           "SELECT count(*) FROM t WHERE a > 0 AND b" +
		                               StringUtil::Repeat("::VARCHAR::BLOB", casts) + " = 'x'::BLOB",
		                           STACK_SIZE);
		if (ExceedsStackDepth(*result)) {
			break;
		}
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
	}
}

TEST_CASE("Test that copying a table macro of nested common table expressions does not overflow the stack", "[api]") {
	constexpr idx_t STACK_SIZE = 1024 * 1024;

	DuckDB db(nullptr);
	Connection con(db);
	for (idx_t levels = 256;; levels += 256) {
		auto body = StringUtil::Repeat("WITH t AS (", levels) + "SELECT 1 AS x" +
		            StringUtil::Repeat(") SELECT * FROM t", levels);
		auto created = QueryOnStack(con, "CREATE OR REPLACE MACRO deep_ctes() AS TABLE " + body, STACK_SIZE);
		if (ExceedsStackDepth(*created)) {
			break;
		}
		auto result = QueryOnStack(con, "SELECT * FROM deep_ctes()", STACK_SIZE);
		if (!ExceedsStackDepth(*result)) {
			REQUIRE(CHECK_COLUMN(result, 0, {1}));
		}
	}
}
