#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder/index_binder.hpp"

using namespace duckdb;

TEST_CASE("An index key that its caller computes is bound as CREATE INDEX binds keys", "[api][index]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO cutoff() AS epoch_ms(now())"));
	REQUIRE_NO_FAIL(con.Query("SET VARIABLE x = 42"));
	REQUIRE_NO_FAIL(con.Query("SET max_decimal_width = 38"));

	con.BeginTransaction();
	auto &context = *con.context;
	auto binder = Binder::CreateBinder(context);
	binder->bind_context.AddGenericBinding(binder->GenerateTableIndex(), "t", {"i", "l", "a", "b"},
	                                       {LogicalType::BIGINT, LogicalType::LIST(LogicalType::BIGINT),
	                                        LogicalType::DECIMAL(38, 0), LogicalType::DECIMAL(38, 1)});
	auto &properties = binder->GetStatementProperties();

	const auto bind = [&](const string &text) {
		auto key = Parser(context).ParseSingleExpression(text);
		IndexBinder index_binder(*binder, context);
		return index_binder.BindKey(key);
	};
	const auto refuse = [&](const string &text) {
		try {
			bind(text);
		} catch (const std::exception &ex) {
			return ErrorData(ex).RawMessage();
		}
		return string();
	};

	const string side_effects = "Index keys cannot contain expressions with side effects. ";
	REQUIRE(refuse("i + random()") == side_effects + "Function \"random\" is not immutable.");
	REQUIRE(refuse("i > epoch_ms(now())") == side_effects + "Function \"now\" is not immutable.");
	REQUIRE(refuse("list_transform(l, lambda x: x + random())") ==
	        side_effects + "Function \"random\" is not immutable.");

	const string folded = "Index keys cannot contain expressions with side effects.";
	REQUIRE(refuse("i + epoch_ms(now())") == folded);
	REQUIRE(refuse("i + getvariable('x')") == folded);
	REQUIRE(refuse("i > cutoff()") == folded);
	REQUIRE(refuse("i > cutoff()") == folded);
	REQUIRE(!properties.always_require_rebind);

	REQUIRE(bind("list_transform(l, lambda x: x + 1)")->GetReturnType() == LogicalType::LIST(LogicalType::BIGINT));
	REQUIRE(bind("coalesce(a, b)")->GetReturnType() == LogicalType::DECIMAL(39, 1));

	properties.always_require_rebind = true;
	REQUIRE(bind("i + 1")->GetReturnType() == LogicalType::BIGINT);
	REQUIRE(properties.always_require_rebind);
	con.Rollback();
}
