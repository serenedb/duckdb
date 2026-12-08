#include "catch.hpp"
#include "test_helpers.hpp"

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

} // namespace

TEST_CASE("Test that statements nested once per element do not overflow the stack", "[api]") {
	constexpr idx_t STACK_SIZE = 1024 * 1024;
	constexpr idx_t LEVELS = STACK_SIZE / SMALLEST_FRAME;
	constexpr idx_t CTE_LEVELS = STACK_SIZE / SMALLEST_CTE_FRAME;

	auto repeat = [](const string &element, const string &separator) {
		return element + StringUtil::Repeat(separator + element, LEVELS);
	};
	auto ctes = [](const string &body) {
		string result = "WITH c0 AS (" + body + ")";
		for (idx_t i = 1; i < CTE_LEVELS; i++) {
			result += ", c" + to_string(i) + " AS (" + body + ")";
		}
		return result;
	};

	const vector<std::pair<string, string>> queries {
	    {"scalar subqueries", "SELECT " + repeat("(SELECT 1)", ", ")},
	    {"subqueries in a filter", "SELECT i FROM t WHERE " + repeat("(SELECT true)", " AND ")},
	    {"exists", "SELECT i FROM t WHERE " + repeat("EXISTS (SELECT 1)", " AND ")},
	    {"in", "SELECT i FROM t WHERE " + repeat("i IN (SELECT 1)", " AND ")},
	    {"correlated subqueries", "SELECT (SELECT [i, " + repeat("(SELECT 1)", ", ") + "]) FROM t"},
	    {"merge condition", "MERGE INTO t USING (SELECT 1 AS j) s ON i = j AND " +
	                            repeat("EXISTS (SELECT 1)", " AND ") + " WHEN MATCHED THEN DELETE"},
	    {"data-modifying ctes", ctes("INSERT INTO t VALUES (1)") + " SELECT 1"},
	    {"left join condition", "SELECT count(*) FROM t a LEFT JOIN t b ON " + repeat("a.i + b.i > 0", " AND ")},
	    {"join filter per side", "SELECT count(*) FROM t a, t b WHERE (a.i = b.i AND " +
	                                 repeat("a.i + 1 > 0", " AND ") + ") OR (a.i <> b.i AND " +
	                                 repeat("a.i + 2 > 0", " AND ") + ")"},
	};

	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT 1 AS i"));
	for (auto &[name, sql] : queries) {
		DYNAMIC_SECTION(name) {
			auto result = QueryOnStack(con, sql, STACK_SIZE);
			if (result->HasError()) {
				REQUIRE_THAT(result->GetError(), Catch::Matchers::Contains("stack depth limit exceeded"));
			}
		}
	}
}
