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
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/storage/table/column_segment.hpp"

#include <algorithm>
#include <functional>
#include <string>

using namespace duckdb; // NOLINT

namespace {

constexpr idx_t IN_ROWS = STANDARD_VECTOR_SIZE;

unique_ptr<Expression> InList(const LogicalType &type, const vector<Value> &constants) {
	auto in = make_uniq<BoundOperatorExpression>(ExpressionType::COMPARE_IN, LogicalType::BOOLEAN);
	in->GetChildrenMutable().push_back(make_uniq<BoundReferenceExpression>(type, idx_t(0)));
	for (auto &constant : constants) {
		in->GetChildrenMutable().push_back(make_uniq<BoundConstantExpression>(constant));
	}
	return std::move(in);
}

bool Listed(const Value &value, const vector<Value> &constants) {
	bool listed = false;
	for (auto &constant : constants) {
		listed = listed || (!value.IsNull() && !constant.IsNull() && Value::NotDistinctFrom(value, constant));
	}
	return listed;
}

void CheckInList(ClientContext &context, Vector &values, const vector<Value> &constants) {
	const ExpressionFilter filter(InList(values.GetType(), constants));
	auto state = TableFilterState::Initialize(context, filter);
	auto &executor = state->Cast<ExpressionFilterState>().fast_executor;
	REQUIRE(executor.get() != nullptr);
	INFO(filter.expr->ToString());
	REQUIRE(executor->FiltersValues());
	const auto width = GetTypeIdSize(values.GetType().InternalType());
	for (idx_t row = 0; row < IN_ROWS; row++) {
		const auto value = values.GetValue(row);
		REQUIRE(executor->FilterValue(FlatVector::GetData(values) + row * width, !value.IsNull()) ==
		        Listed(value, constants));
	}
	REQUIRE(executor->FiltersMasks() == (values.GetType().InternalType() != PhysicalType::VARCHAR));
	if (executor->FiltersMasks()) {
		for (idx_t count : {IN_ROWS, idx_t(1000)}) {
			uint64_t mask[IN_ROWS / 64];
			std::fill_n(mask, IN_ROWS / 64, ~uint64_t(0));
			executor->FilterMask(values, count, mask);
			for (idx_t row = 0; row < count; row++) {
				INFO("mask over " << count << " rows, row " << row);
				REQUIRE(((mask[row / 64] >> (row % 64)) & 1) == Listed(values.GetValue(row), constants));
			}
		}
	}
	for (idx_t count : {IN_ROWS, idx_t(1000)}) {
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
				if (Listed(values.GetValue(row), constants)) {
					REQUIRE(next < approved);
					REQUIRE(sel.get_index(next++) == row);
				}
			}
			REQUIRE(next == approved);
		}
	}
}

void CheckRows(TableFilterState &state, Vector &values, const vector<Value> &constants, idx_t every,
               idx_t count = IN_ROWS) {
	INFO(count << " rows, every " << every);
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
	REQUIRE(ColumnSegment::FilterSelection(sel, values, state, count, approved) == approved);
	idx_t next = 0;
	for (idx_t row = 0; row < count; row += every) {
		if (Listed(values.GetValue(row), constants)) {
			REQUIRE(next < approved);
			REQUIRE(sel.get_index(next++) == row);
		}
	}
	REQUIRE(next == approved);
}

Vector StoredDictionaryRows(const LogicalType &type, idx_t entries, const std::function<Value(idx_t)> &entry_of) {
	auto dictionary = DictionaryVector::CreateReusableDictionary(type, entries);
	for (idx_t entry = 0; entry < entries; entry++) {
		dictionary->data.SetValue(entry, entry % 9 == 8 ? Value(type) : entry_of(entry));
	}
	SelectionVector sel(IN_ROWS);
	for (idx_t row = 0; row < IN_ROWS; row++) {
		sel.set_index(row, (row * 7) % entries);
	}
	Vector values(type);
	values.Dictionary(dictionary, sel, IN_ROWS);
	return values;
}

void CheckType(ClientContext &context, const LogicalType &type, const std::function<Value(idx_t)> &value_of) {
	Vector values(type, IN_ROWS);
	for (idx_t row = 0; row < IN_ROWS; row++) {
		values.SetValue(row, row % 7 == 0 ? Value(type) : value_of(row % 10));
	}
	CheckInList(context, values, {value_of(1), value_of(4), value_of(7)});
	CheckInList(context, values, {value_of(2), Value(type), value_of(9)});
	CheckInList(context, values, {value_of(3)});
	CheckInList(context, values, {Value(type), Value(type)});
	if (type.id() != LogicalTypeId::BOOLEAN) {
		CheckInList(context, values, {value_of(10), value_of(11)});
	}

	const vector<Value> constants {value_of(1), value_of(4), value_of(7)};
	const ExpressionFilter filter(InList(type, constants));
	auto state = TableFilterState::Initialize(context, filter);
	auto stored = StoredDictionaryRows(type, 40, value_of);
	CheckRows(*state, stored, constants, 1);
	Vector dictionary(type, 40);
	for (idx_t entry = 0; entry < 40; entry++) {
		dictionary.SetValue(entry, value_of(entry));
	}
	FlatVector::SetSize(dictionary, count_t(40));
	SelectionVector entries(IN_ROWS);
	for (idx_t row = 0; row < IN_ROWS; row++) {
		entries.set_index(row, (row * 7) % 40);
	}
	Vector unnamed(type);
	unnamed.Dictionary(dictionary, 40, entries, IN_ROWS);
	CheckRows(*state, unnamed, constants, 1);
	constexpr idx_t DENSE_ROWS = 2 * IN_ROWS + 100;
	Vector dense(type, DENSE_ROWS);
	for (idx_t row = 0; row < DENSE_ROWS; row++) {
		dense.SetValue(row, value_of(row % 10));
	}
	FlatVector::SetSize(dense, count_t(DENSE_ROWS));
	CheckRows(*state, dense, constants, 3);
	CheckRows(*state, dense, constants, 1, DENSE_ROWS);
}

} // namespace

TEST_CASE("IN lists of constants select through their filter executor", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	const auto cast = [](const LogicalType &type) {
		return [type](idx_t k) {
			return Value::BIGINT(static_cast<int64_t>(k)).DefaultCastAs(type);
		};
	};
	for (auto &type : {LogicalType::TINYINT, LogicalType::SMALLINT, LogicalType::INTEGER, LogicalType::BIGINT,
	                   LogicalType::HUGEINT, LogicalType::UTINYINT, LogicalType::USMALLINT, LogicalType::UINTEGER,
	                   LogicalType::UBIGINT, LogicalType::UHUGEINT, LogicalType::FLOAT, LogicalType::DOUBLE}) {
		CheckType(context, type, cast(type));
	}
	CheckType(context, LogicalType::BOOLEAN, [](idx_t k) { return Value::BOOLEAN(k % 2 == 1); });
	CheckType(context, LogicalType::INTERVAL, [](idx_t k) {
		return Value::INTERVAL(Interval::FromMicro(static_cast<int64_t>(k) * Interval::MICROS_PER_SEC));
	});
	CheckType(context, LogicalType::VARCHAR, [](idx_t k) {
		return Value(k % 2 == 0 ? "v" + std::to_string(k) : "a value longer than twelve bytes " + std::to_string(k));
	});
}

TEST_CASE("IN lists of 32 constants select through their filter executor", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	for (auto &type : {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::DOUBLE}) {
		Vector values(type, IN_ROWS);
		vector<Value> constants;
		for (idx_t row = 0; row < IN_ROWS; row++) {
			values.SetValue(row, row % 7 == 0 ? Value(type)
			                                  : Value::BIGINT(static_cast<int64_t>(row % 40)).DefaultCastAs(type));
		}
		for (idx_t k = 0; k < 32; k++) {
			constants.push_back(Value::BIGINT(static_cast<int64_t>(k * 2)).DefaultCastAs(type));
		}
		CheckInList(context, values, constants);
	}
}

TEST_CASE("IN lists over a stored dictionary decide each of its entries once", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	const auto word = [](idx_t k) {
		return Value(k % 2 == 0 ? "w" + std::to_string(k) : "a value longer than twelve bytes " + std::to_string(k));
	};
	const vector<Value> constants {word(3), word(10), word(2999), word(2), Value("absent")};
	const ExpressionFilter filter(InList(LogicalType::VARCHAR, constants));
	auto state = TableFilterState::Initialize(context, filter);
	REQUIRE(state->Cast<ExpressionFilterState>().fast_executor.get() != nullptr);
	for (idx_t entries : {idx_t(40), idx_t(3000)}) {
		for (idx_t shift : {idx_t(0), idx_t(1)}) {
			INFO(entries << " entries shifted by " << shift);
			auto values = StoredDictionaryRows(LogicalType::VARCHAR, entries, [&](idx_t k) { return word(k + shift); });
			CheckRows(*state, values, constants, 3);
			CheckRows(*state, values, constants, 1);
			CheckRows(*state, values, constants, 3);
		}
	}
	Vector flat(LogicalType::VARCHAR, IN_ROWS);
	for (idx_t row = 0; row < IN_ROWS; row++) {
		flat.SetValue(row, row % 7 == 0 ? Value(LogicalType::VARCHAR) : word(row % 12));
	}
	SelectionVector reversed(IN_ROWS);
	for (idx_t row = 0; row < IN_ROWS; row++) {
		reversed.set_index(row, IN_ROWS - 1 - row);
	}
	Vector sliced(flat, reversed, IN_ROWS);
	CheckRows(*state, sliced, constants, 1);

	const vector<Value> numbers {Value::BIGINT(5), Value::BIGINT(200000), Value::BIGINT(77)};
	const ExpressionFilter numbers_filter(InList(LogicalType::BIGINT, numbers));
	auto numbers_state = TableFilterState::Initialize(context, numbers_filter);
	auto many = StoredDictionaryRows(LogicalType::BIGINT, 200001,
	                                 [](idx_t k) { return Value::BIGINT(static_cast<int64_t>(k)); });
	CheckRows(*numbers_state, many, numbers, 1);
}

TEST_CASE("IN lists keep every offered row one constant matches", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	Vector values(LogicalType::BIGINT, IN_ROWS);
	vector<idx_t> fours;
	for (idx_t row = 0; row < IN_ROWS; row++) {
		values.SetValue(row, row % 7 == 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(static_cast<int64_t>(row % 10)));
		if (row % 7 != 0 && row % 10 == 4) {
			fours.push_back(row);
		}
	}
	Vector all_fours(LogicalType::BIGINT, IN_ROWS);
	for (idx_t row = 0; row < IN_ROWS; row++) {
		all_fours.SetValue(row, Value::BIGINT(4));
	}
	for (auto &constants :
	     {vector<Value> {Value::BIGINT(4), Value::BIGINT(7)}, vector<Value> {Value::BIGINT(9), Value::BIGINT(4)}}) {
		const ExpressionFilter filter(InList(LogicalType::BIGINT, constants));
		auto state = TableFilterState::Initialize(context, filter);
		REQUIRE(state->Cast<ExpressionFilterState>().fast_executor.get() != nullptr);
		INFO(filter.expr->ToString());
		SelectionVector sel(IN_ROWS);
		for (idx_t i = 0; i < fours.size(); i++) {
			sel.set_index(i, fours[i]);
		}
		idx_t approved = fours.size();
		REQUIRE(ColumnSegment::FilterSelection(sel, values, *state, IN_ROWS, approved) == fours.size());
		REQUIRE(approved == fours.size());
		for (idx_t i = 0; i < fours.size(); i++) {
			REQUIRE(sel.get_index(i) == fours[i]);
		}
		SelectionVector every_row;
		approved = IN_ROWS;
		REQUIRE(ColumnSegment::FilterSelection(every_row, all_fours, *state, IN_ROWS, approved) == IN_ROWS);
		REQUIRE(approved == IN_ROWS);
		REQUIRE(!every_row.IsSet());
	}
}

TEST_CASE("IN lists the fast executor cannot compare keep the expression executor", "[filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	const auto fast = [&](unique_ptr<Expression> expr) {
		const ExpressionFilter filter(std::move(expr));
		return TableFilterState::Initialize(context, filter)->Cast<ExpressionFilterState>().fast_executor != nullptr;
	};
	REQUIRE(fast(InList(LogicalType::BIGINT, {Value::BIGINT(1), Value::BIGINT(2)})));
	REQUIRE(!fast(InList(LogicalType::BIGINT, {})));
	REQUIRE(!fast(InList(LogicalType::BIGINT, {Value::BIGINT(1), Value::INTEGER(2)})));
	REQUIRE(fast(CreateSelectivityOptionalFilterExpression(
	    InList(LogicalType::BIGINT, {Value::BIGINT(1), Value::BIGINT(2)}), LogicalType::BIGINT, 0.5f, idx_t(6))));
	REQUIRE(fast(CreateSelectivityOptionalFilterExpression(
	    InList(LogicalType::VARCHAR, {Value("a"), Value("b"), Value("c"), Value("d"), Value("e")}),
	    LogicalType::VARCHAR, 0.5f, idx_t(6))));
}
