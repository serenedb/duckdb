#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/table_filter_state.hpp"

#include <algorithm>
#include <functional>
#include <limits>

using namespace duckdb;

namespace {

constexpr idx_t FEW_ROWS = 200;
constexpr idx_t BETWEEN_ROWS = STANDARD_VECTOR_SIZE + FEW_ROWS;

unique_ptr<Expression> ColumnBetween(ClientContext &context, const LogicalType &type, Value lower, Value upper,
                                     bool lower_inclusive, bool upper_inclusive) {
	return BoundBetweenExpression::Create(
	    context, make_uniq<BoundReferenceExpression>(type, 0U), make_uniq<BoundConstantExpression>(std::move(lower)),
	    make_uniq<BoundConstantExpression>(std::move(upper)), lower_inclusive, upper_inclusive);
}

vector<idx_t> Selected(ExpressionFilterExecutor &executor, Vector &values, idx_t count, idx_t every = 1) {
	SelectionVector sel;
	idx_t approved = count;
	if (every != 1) {
		sel.Initialize(count);
		approved = 0;
		for (idx_t row = 0; row < count; row += every) {
			sel.set_index(approved++, row);
		}
	}
	executor.FilterSelection(sel, values, count, approved);
	vector<idx_t> rows;
	for (idx_t i = 0; i < approved; i++) {
		rows.push_back(sel.get_index(i));
	}
	return rows;
}

void CheckBetween(ClientContext &context, const LogicalType &type, const std::function<Value(idx_t)> &value_of,
                  idx_t lower_key = 20, idx_t upper_key = 61) {
	const auto lower = value_of(lower_key);
	const auto upper = value_of(upper_key);
	SelectionVector reversed(BETWEEN_ROWS);
	for (idx_t row = 0; row < BETWEEN_ROWS; row++) {
		reversed.set_index(row, BETWEEN_ROWS - 1 - row);
	}
	for (auto has_nulls : {false, true}) {
		Vector flat(type, BETWEEN_ROWS);
		for (idx_t row = 0; row < BETWEEN_ROWS; row++) {
			flat.SetValue(row, has_nulls && row % 7 == 0 ? Value(type) : value_of(row % 90));
		}
		FlatVector::SetSize(flat, count_t(BETWEEN_ROWS));
		Vector sliced(flat, reversed, BETWEEN_ROWS);
		for (auto lower_inclusive : {true, false}) {
			for (auto upper_inclusive : {true, false}) {
				auto expr = ColumnBetween(context, type, lower, upper, lower_inclusive, upper_inclusive);
				INFO(expr->ToString() << ", NULLs " << has_nulls);
				ExpressionFilterState state(context, *expr);
				REQUIRE(state.fast_executor);
				auto &executor = *state.fast_executor;
				const auto in_range = [&](const Value &value) {
					return !value.IsNull() &&
					       (lower_inclusive ? ValueOperations::GreaterThanEquals(value, lower)
					                        : ValueOperations::GreaterThan(value, lower)) &&
					       (upper_inclusive ? ValueOperations::LessThanEquals(value, upper)
					                        : ValueOperations::LessThan(value, upper));
				};
				for (auto values : {&flat, &sliced}) {
					for (idx_t count : {FEW_ROWS, BETWEEN_ROWS}) {
						for (idx_t every : {idx_t(1), idx_t(3)}) {
							vector<idx_t> expected;
							for (idx_t row = 0; row < count; row += every) {
								if (in_range(values->GetValue(row))) {
									expected.push_back(row);
								}
							}
							REQUIRE(Selected(executor, *values, count, every) == expected);
						}
					}
				}

				REQUIRE(executor.FiltersValues());
				const auto data = FlatVector::GetData(flat);
				const auto width = GetTypeIdSize(type.InternalType());
				for (idx_t row = 0; row < FEW_ROWS; row++) {
					const auto value = flat.GetValue(row);
					REQUIRE(executor.FilterValue(data + row * width, !value.IsNull()) == in_range(value));
				}
				REQUIRE(executor.FiltersMasks() == (type.InternalType() != PhysicalType::VARCHAR));
				if (executor.FiltersMasks()) {
					constexpr idx_t WORDS = (FEW_ROWS + 63) / 64;
					uint64_t mask[WORDS];
					std::fill_n(mask, WORDS, ~uint64_t(0));
					executor.FilterMask(flat, FEW_ROWS, mask);
					for (idx_t row = 0; row < FEW_ROWS; row++) {
						REQUIRE(((mask[row / 64] >> (row % 64)) & 1) == in_range(flat.GetValue(row)));
					}
				}
			}
		}
	}
}

} // namespace

TEST_CASE("BETWEEN over a column and two constants filters with the fast executor", "[filter][between]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;

	for (auto &type : {LogicalType::TINYINT, LogicalType::SMALLINT, LogicalType::INTEGER, LogicalType::BIGINT,
	                   LogicalType::HUGEINT, LogicalType::UTINYINT, LogicalType::USMALLINT, LogicalType::UINTEGER,
	                   LogicalType::UBIGINT, LogicalType::UHUGEINT, LogicalType::FLOAT, LogicalType::DOUBLE}) {
		CheckBetween(context, type,
		             [&](idx_t k) { return Value::BIGINT(static_cast<int64_t>(k)).DefaultCastAs(type); });
	}
	CheckBetween(context, LogicalType::BOOLEAN, [](idx_t k) { return Value::BOOLEAN(k % 2 == 1); });
	CheckBetween(context, LogicalType::HUGEINT, [](idx_t k) {
		return Value::HUGEINT(hugeint_t(static_cast<int64_t>(k / 30) - 1, uint64_t(k % 30) << 59));
	});
	CheckBetween(context, LogicalType::UHUGEINT,
	             [](idx_t k) { return Value::UHUGEINT(uhugeint_t(k / 30, uint64_t(k % 30) << 59)); });
	CheckBetween(context, LogicalType::INTERVAL, [](idx_t k) {
		return Value::INTERVAL(Interval::FromMicro(static_cast<int64_t>(k) * Interval::MICROS_PER_HOUR));
	});
	const auto or_nan = [](idx_t k) {
		return Value::DOUBLE(k % 10 == 9 ? std::numeric_limits<double>::quiet_NaN() : static_cast<double>(k));
	};
	CheckBetween(context, LogicalType::DOUBLE, or_nan);
	CheckBetween(context, LogicalType::DOUBLE, or_nan, 20, 69);
	CheckBetween(context, LogicalType::VARCHAR, [](idx_t k) { return Value(std::to_string(100 + k)); });
	CheckBetween(context, LogicalType::VARCHAR, [](idx_t k) {
		return Value("value " + std::to_string(100 + k) + (k % 2 == 0 ? "" : " longer than twelve bytes"));
	});
}

TEST_CASE("BETWEEN keeps no row for a NULL bound and the expression executor for other expressions",
          "[filter][between]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;

	constexpr idx_t COUNT = 10;
	Vector values(LogicalType::INTEGER, COUNT);
	auto data = FlatVector::GetDataMutable<int32_t>(values);
	for (idx_t i = 0; i < COUNT; i++) {
		data[i] = NumericCast<int32_t>(i);
	}
	FlatVector::SetSize(values, count_t(COUNT));

	const Value null_value(LogicalType::INTEGER);
	for (auto &expr : {ColumnBetween(context, LogicalType::INTEGER, Value::INTEGER(3), null_value, true, true),
	                   ColumnBetween(context, LogicalType::INTEGER, null_value, Value::INTEGER(7), true, true)}) {
		ExpressionFilterState null_state(context, *expr);
		REQUIRE(null_state.fast_executor);
		REQUIRE(Selected(*null_state.fast_executor, values, COUNT).empty());
	}

	auto wider_bound = ColumnBetween(context, LogicalType::INTEGER, Value::BIGINT(3), Value::INTEGER(7), true, true);
	REQUIRE(!ExpressionFilterState(context, *wider_bound).fast_executor);

	auto column_bound =
	    BoundBetweenExpression::Create(context, make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0U),
	                                   make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0U),
	                                   make_uniq<BoundConstantExpression>(Value::INTEGER(7)), true, true);
	REQUIRE(!ExpressionFilterState(context, *column_bound).fast_executor);

	const auto list_type = LogicalType::LIST(LogicalType::INTEGER);
	auto list_column = ColumnBetween(context, list_type, Value::LIST(LogicalType::INTEGER, {Value::INTEGER(3)}),
	                                 Value::LIST(LogicalType::INTEGER, {Value::INTEGER(7)}), true, true);
	REQUIRE(!ExpressionFilterState(context, *list_column).fast_executor);
}
