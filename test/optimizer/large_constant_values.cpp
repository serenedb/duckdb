#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/optimizer/remote_pushdown_optimizer.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/binder.hpp"

#include <absl/base/config.h>

using namespace duckdb;

#if defined(ABSL_HAVE_ADDRESS_SANITIZER) || defined(ABSL_HAVE_MEMORY_SANITIZER) || defined(ABSL_HAVE_THREAD_SANITIZER)
static constexpr auto kDeadlineStop = std::chrono::seconds(30);
#else
static constexpr auto kDeadlineStop = std::chrono::seconds(2);
#endif

TEST_CASE("Remote pushdown folds a constant into a literal only when it is small", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	Parser parser(*con.context);
	parser.ParseQuery("SELECT range(3)[i + 1], range(1000000)[i + 1] FROM range(3) t(i)");
	REQUIRE(parser.statements.size() == 1);
	auto &statement = parser.statements[0];
	vector<string> list_arguments;
	con.context->RunFunctionInTransaction([&]() {
		auto binder = Binder::CreateBinder(*con.context);
		RemotePushdownOptimizer pushdown(*binder);
		pushdown.Rewrite(statement);
		for (auto &expr : statement->Cast<SelectStatement>().node->Cast<SelectNode>().select_list) {
			bool first = true;
			ParsedExpressionIterator::EnumerateChildren(*expr, [&](const ParsedExpression &child) {
				if (first) {
					list_arguments.push_back(child.Cast<FunctionExpression>().FunctionName().GetIdentifierName());
					first = false;
				}
			});
		}
		pushdown.RevertUnshippedFolds();
	});
	REQUIRE(list_arguments == vector<string> {"list_value", "range"});
}

TEST_CASE("Kernels that build one huge value stop at the query deadline", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE big AS SELECT repeat('a', 100000000) AS a, repeat('ab', 30000000) AS ab, "
	                          "repeat('a,', 60000000) AS csv"));

	struct DeadlineQuery {
		idx_t timeout_ms;
		const char *sql;
	};
	const DeadlineQuery queries[] = {{100, "SELECT len(list_resize([true], n)) FROM (VALUES (2000000000)) t(n)"},
	                                 {100, "SELECT len(list_resize([true], 2000000000))"},
	                                 {10, "SELECT length(lpad('x', 1000000000, 'y'))"},
	                                 {10, "SELECT length(rpad('x', 1000000000, 'y'))"},
	                                 {100, "SELECT length(replace(a, 'a', 'bb')) FROM big"},
	                                 {100, "SELECT length(regexp_replace(a, 'a', 'b', 'g')) FROM big"},
	                                 {100, "SELECT len(regexp_extract_all(ab, 'a')) FROM big"},
	                                 {100, "SELECT len(string_split(csv, ',')) FROM big"}};
	for (auto &query : queries) {
		Connection deadline_con(db);
		REQUIRE_NO_FAIL(deadline_con.Query(StringUtil::Format("SET max_execution_time = %d", query.timeout_ms)));
		auto start = std::chrono::steady_clock::now();
		auto result = deadline_con.Query(query.sql);
		auto elapsed = std::chrono::steady_clock::now() - start;
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "maximum execution time"));
		REQUIRE(elapsed < kDeadlineStop);
	}
}
