////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2026 SereneDB GmbH, Berlin, Germany
///
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is SereneDB GmbH, Berlin, Germany
////////////////////////////////////////////////////////////////////////////////

#include "catch.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/storage/table/column_segment.hpp"

#include <functional>

using namespace duckdb; // NOLINT

namespace {

unique_ptr<Expression> Column() {
	return make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, idx_t(0));
}

unique_ptr<Expression> Constant(int64_t value) {
	return make_uniq<BoundConstantExpression>(Value::BIGINT(value));
}

unique_ptr<Expression> ColumnEquals(int64_t value) {
	return BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, Column(), Constant(value));
}

unique_ptr<Expression> NullCheck(ExpressionType type) {
	return ExpressionFilter::CreateNullCheckExpression(Column(), type);
}

unique_ptr<Expression> InList(const vector<int64_t> &values) {
	auto in = make_uniq<BoundOperatorExpression>(ExpressionType::COMPARE_IN, LogicalType::BOOLEAN);
	in->GetChildrenMutable().push_back(Column());
	for (auto value : values) {
		in->GetChildrenMutable().push_back(Constant(value));
	}
	return std::move(in);
}

void CheckFilter(ClientContext &context, Vector &values, unique_ptr<Expression> expr,
                 const std::function<bool(int64_t)> &holds, bool holds_null = false) {
	const ExpressionFilter filter(std::move(expr));
	auto state = TableFilterState::Initialize(context, filter);
	auto data = FlatVector::GetData<int64_t>(values);
	auto &validity = FlatVector::Validity(values);
	for (idx_t count : {idx_t(STANDARD_VECTOR_SIZE), idx_t(1000)}) {
		for (idx_t every : {idx_t(1), idx_t(3)}) {
			INFO(filter.expr->ToString() << ", " << count << " rows, every " << every);
			SelectionVector sel;
			idx_t offered = count;
			if (every != 1) {
				sel.Initialize(count);
				offered = 0;
				for (idx_t row = 0; row < count; row += every) {
					sel.set_index(offered++, row);
				}
			}
			idx_t approved = offered;
			const auto returned = ColumnSegment::FilterSelection(sel, values, *state, count, approved);
			REQUIRE(returned == approved);
			idx_t next = 0;
			for (idx_t row = 0; row < count; row += every) {
				if (validity.RowIsValid(row) ? holds(data[row]) : holds_null) {
					REQUIRE(next < approved);
					REQUIRE(sel.get_index(next++) == row);
				}
			}
			REQUIRE(next == approved);
		}
	}
}

} // namespace

TEST_CASE("A mask selects its set or its unset rows in order", "[filter]") {
	constexpr sel_t UNUSED = NumericLimits<sel_t>::Maximum();
	for (idx_t count : {1, 7, 8, 9, 63, 64, 65, 127, 129}) {
		for (idx_t every : {1, 2, 3, 17, 200}) {
			uint64_t mask[3] {};
			for (idx_t row = 0; row < 192; row += every) {
				mask[row / 64] |= uint64_t(1) << (row % 64);
			}
			for (auto match : {false, true}) {
				const idx_t offset = match ? 64 : 0;
				INFO(count << " rows, every " << every << ", match " << match);
				vector<sel_t> output(count + 2, UNUSED);
				const auto selected = SelectionVector::SelectFromMask(
				    mask, count, array_ptr<sel_t>(output.data() + 1, count), match, offset);
				idx_t next = 0;
				for (idx_t row = 0; row < count; row++) {
					if ((row % every == 0) == match) {
						REQUIRE(next < selected);
						REQUIRE(output[1 + next++] == offset + row);
					}
				}
				REQUIRE(next == selected);
				REQUIRE(output.front() == UNUSED);
				REQUIRE(output.back() == UNUSED);
			}
		}
	}
}

TEST_CASE("Expression filters select over an unset and a set selection alike", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	Vector values(LogicalType::BIGINT, STANDARD_VECTOR_SIZE);
	auto data = FlatVector::GetDataMutable<int64_t>(values);
	auto &validity = FlatVector::ValidityMutable(values);
	for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; row++) {
		data[row] = static_cast<int64_t>(row % 10);
		if (row % 7 == 0) {
			validity.SetInvalid(row);
		}
	}
	FlatVector::SetSize(values, STANDARD_VECTOR_SIZE);
	auto &context = *con.context;

	CheckFilter(context, values, InList({1, 7, 42}), [](int64_t v) { return v == 1 || v == 7; });
	auto not_in = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_NOT, LogicalType::BOOLEAN);
	not_in->GetChildrenMutable().push_back(InList({1, 7}));
	CheckFilter(context, values, std::move(not_in), [](int64_t v) { return v != 1 && v != 7; });
	CheckFilter(context, values,
	            make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR, ColumnEquals(2), ColumnEquals(9)),
	            [](int64_t v) { return v == 2 || v == 9; });
	CheckFilter(context, values, InList({42, 43}), [](int64_t) { return false; });
}

TEST_CASE("IS NULL and IS NOT NULL filters select alone and under AND and OR", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	for (auto has_nulls : {false, true}) {
		Vector values(LogicalType::BIGINT, STANDARD_VECTOR_SIZE);
		auto data = FlatVector::GetDataMutable<int64_t>(values);
		for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; row++) {
			data[row] = static_cast<int64_t>(row % 10);
			if (has_nulls && (row % 7 == 0 || (row >= 128 && row < 192))) {
				FlatVector::ValidityMutable(values).SetInvalid(row);
			}
		}
		FlatVector::SetSize(values, STANDARD_VECTOR_SIZE);
		CheckFilter(
		    context, values, NullCheck(ExpressionType::OPERATOR_IS_NULL), [](int64_t) { return false; }, true);
		CheckFilter(context, values, NullCheck(ExpressionType::OPERATOR_IS_NOT_NULL), [](int64_t) { return true; });
		CheckFilter(
		    context, values,
		    make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR,
		                                          NullCheck(ExpressionType::OPERATOR_IS_NULL), ColumnEquals(2)),
		    [](int64_t v) { return v == 2; }, true);
		CheckFilter(context, values,
		            make_uniq<BoundConjunctionExpression>(
		                ExpressionType::CONJUNCTION_AND, NullCheck(ExpressionType::OPERATOR_IS_NOT_NULL),
		                BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN, Column(), Constant(2))),
		            [](int64_t v) { return v > 2; });
	}
	for (auto type : {ExpressionType::OPERATOR_IS_NULL, ExpressionType::OPERATOR_IS_NOT_NULL}) {
		const ExpressionFilter filter(NullCheck(type));
		auto state = TableFilterState::Initialize(context, filter);
		REQUIRE(state->Cast<ExpressionFilterState>().fast_executor.get() != nullptr);
		for (auto is_null : {false, true}) {
			Vector constant(is_null ? Value(LogicalType::BIGINT) : Value::BIGINT(1), count_t(STANDARD_VECTOR_SIZE));
			SelectionVector sel;
			idx_t approved = STANDARD_VECTOR_SIZE;
			ColumnSegment::FilterSelection(sel, constant, *state, STANDARD_VECTOR_SIZE, approved);
			REQUIRE(approved == (is_null == (type == ExpressionType::OPERATOR_IS_NULL) ? STANDARD_VECTOR_SIZE : 0));
		}
	}
}

TEST_CASE("Expression filters offered no row select none", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	Vector values(LogicalType::BIGINT, STANDARD_VECTOR_SIZE);
	auto data = FlatVector::GetDataMutable<int64_t>(values);
	for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; row++) {
		data[row] = static_cast<int64_t>(row % 10);
	}
	FlatVector::SetSize(values, STANDARD_VECTOR_SIZE);
	auto &context = *con.context;

	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(ColumnEquals(3));
	expressions.push_back(make_uniq<BoundConjunctionExpression>(
	    ExpressionType::CONJUNCTION_AND,
	    BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Column(), Constant(2)),
	    BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHANOREQUALTO, Column(), Constant(5))));
	expressions.push_back(InList({1, 7}));
	for (auto &expr : expressions) {
		const ExpressionFilter filter(std::move(expr));
		auto state = TableFilterState::Initialize(context, filter);
		INFO(filter.expr->ToString());
		REQUIRE(state->Cast<ExpressionFilterState>().fast_executor.get() != nullptr);
		SelectionVector sel;
		idx_t approved = 0;
		REQUIRE(ColumnSegment::FilterSelection(sel, values, *state, STANDARD_VECTOR_SIZE, approved) == 0);
		REQUIRE(approved == 0);
		REQUIRE(!sel.IsSet());
	}
}

TEST_CASE("The bound after a dynamic filter's reset reaches the states that saw the bound before it", "[filter]") {
	constexpr idx_t ROWS = 10;
	DuckDB db(nullptr);
	Connection con(db);
	auto data = make_shared_ptr<DynamicFilterData>(ExpressionType::COMPARE_LESSTHANOREQUALTO, Value::BIGINT(0));
	const ExpressionFilter filter(CreateDynamicFilterExpression(data, LogicalType::BIGINT));
	auto state = TableFilterState::Initialize(*con.context, filter);
	Vector values(LogicalType::BIGINT, ROWS);
	auto writer = FlatVector::Writer<int64_t>(values, ROWS);
	for (idx_t row = 0; row < ROWS; row++) {
		writer.WriteValue(static_cast<int64_t>(row));
	}
	const auto selected = [&]() {
		SelectionVector sel;
		idx_t approved = ROWS;
		return ColumnSegment::FilterSelection(sel, values, *state, ROWS, approved);
	};
	REQUIRE(selected() == ROWS);
	data->SetValue(Value::BIGINT(2));
	REQUIRE(selected() == 3);
	data->Reset();
	data->SetValue(Value::BIGINT(6));
	REQUIRE(selected() == 7);
	data->Reset();
	REQUIRE(selected() == ROWS);
}
