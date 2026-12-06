#include "catch.hpp"
#include "duckdb/common/string_util.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

TEST_CASE("Filters derived from a wide disjunction keep the plan shallow", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE t AS SELECT i AS a, i % 7 AS b, DATE '2000-01-01' + i::INTEGER AS d FROM range(100000) r(i)"));

	vector<string> terms;
	for (idx_t i = 0; i < 50000; i++) {
		terms.push_back(StringUtil::Format("(a = %d AND b = %d)", i, i % 7));
	}
	auto result = con.Query("SELECT count(*) FROM t WHERE " + StringUtil::Join(terms, " OR "));
	REQUIRE(CHECK_COLUMN(result, 0, {50000}));

	vector<string> years;
	for (idx_t year = 1; year <= 20000; year++) {
		years.push_back(to_string(year));
	}
	result = con.Query("SELECT count(*) FROM t WHERE year(d) IN (" + StringUtil::Join(years, ", ") + ")");
	REQUIRE(CHECK_COLUMN(result, 0, {100000}));
}

TEST_CASE("Order dependencies of a wide UNION ALL stay linear", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);

	vector<string> branches;
	for (idx_t i = 0; i < 20000; i++) {
		branches.push_back(StringUtil::Format("SELECT %d AS v", i));
	}
	auto result = con.Query(StringUtil::Join(branches, " UNION ALL "));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 20000);
	idx_t row = 0;
	for (auto &chunk : result->Collection().Chunks()) {
		for (idx_t i = 0; i < chunk.size(); i++) {
			REQUIRE(chunk.GetValue(0, i) == Value::INTEGER(NumericCast<int32_t>(row++)));
		}
	}
	REQUIRE(row == 20000);
}

TEST_CASE("Statistics of joins over wide inputs stay linear", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);

	vector<string> columns;
	for (idx_t i = 0; i < 20000; i++) {
		columns.push_back(StringUtil::Format("i + %d AS c%d", i, i));
	}
	auto wide = "(SELECT " + StringUtil::Join(columns, ", ") + " FROM range(10) r(i))";
	auto result = con.Query(StringUtil::Format("SELECT count(*) FROM %s a FULL JOIN %s b ON a.c0 = b.c1", wide, wide));
	REQUIRE(CHECK_COLUMN(result, 0, {11}));

	result = con.Query(StringUtil::Format(
	    "SELECT count(*) FROM %s a SEMI JOIN %s b ON a.c0 = b.c1 + (random() * 0)::BIGINT", wide, wide));
	REQUIRE(CHECK_COLUMN(result, 0, {9}));
}

TEST_CASE("Alternating AND and OR levels plan without re-hashing their subtrees", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i AS a, i % 7 AS b FROM range(1000) r(i)"));

	string predicate = "a > 0";
	for (idx_t level = 200; level > 0; level--) {
		auto op = level % 2 ? "AND" : "OR";
		predicate = StringUtil::Format("(a > %d %s (%s) %s b < %d)", level, op, predicate, op, level % 7);
	}
	auto query = "SELECT count(*) FROM t WHERE " + predicate;
	auto optimized = con.Query(query);
	REQUIRE_NO_FAIL(*optimized);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'expression_rewriter'"));
	auto unoptimized = con.Query(query);
	REQUIRE_NO_FAIL(*unoptimized);
	REQUIRE(optimized->Collection().GetValue(0, 0) == unoptimized->Collection().GetValue(0, 0));
}

TEST_CASE("Constants propagate into deep expressions without re-walking their subtrees", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);

	vector<string> columns;
	for (string column : {"b", "(i > 4)", "(random() > 4)"}) {
		for (idx_t level = 0; level < 201; level++) {
			column = StringUtil::Format("(%s = b)", column);
		}
		columns.push_back(StringUtil::Format("%s AS x%d", column, columns.size()));
	}
	auto result = con.Query("SELECT sum(x0::INTEGER), sum(x1::INTEGER), sum(x2::INTEGER) FROM (SELECT " +
	                        StringUtil::Join(columns, ", ") + " FROM (SELECT false AS b, i FROM range(10) r(i)))");
	REQUIRE(CHECK_COLUMN(result, 0, {10}));
	REQUIRE(CHECK_COLUMN(result, 1, {5}));
	REQUIRE(CHECK_COLUMN(result, 2, {10}));
}

TEST_CASE("A constant IN subquery over a wide input stays linear", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);

	vector<string> columns;
	for (idx_t i = 0; i < 20000; i++) {
		columns.push_back(StringUtil::Format("i + %d AS c%d", i, i));
	}
	auto result = con.Query("SELECT c1, c19999 FROM (SELECT " + StringUtil::Join(columns, ", ") +
	                        " FROM range(10) r(i)) WHERE c0 IN (SELECT 5)");
	REQUIRE(CHECK_COLUMN(result, 0, {6}));
	REQUIRE(CHECK_COLUMN(result, 1, {20004}));
	REQUIRE(result->RowCount() == 1);
}

TEST_CASE("Wide rows keep their columns when a join flips and when they are compressed", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);

	vector<string> columns;
	for (idx_t i = 0; i < 2000; i++) {
		columns.push_back(StringUtil::Format("i + %d AS c%d", i, i));
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a AS SELECT " + StringUtil::Join(columns, ", ") + " FROM range(10) r(i)"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'join_order'"));

	for (auto query : {"SELECT a.* FROM (SELECT i AS k, 9 - i AS x FROM range(10) r(i)) b JOIN a ON a.c0 = b.k "
	                   "JOIN range(10) c(y) ON b.x = c.y ORDER BY c0",
	                   "SELECT * FROM a GROUP BY ALL ORDER BY c0"}) {
		auto result = con.Query(query);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == 10);
		auto rows = result->Collection().GetRows();
		for (idx_t row = 0; row < 10; row++) {
			for (idx_t i = 0; i < columns.size(); i++) {
				REQUIRE(rows.GetValue(i, row) == Value::BIGINT(NumericCast<int64_t>(row + i)));
			}
		}
	}
}
