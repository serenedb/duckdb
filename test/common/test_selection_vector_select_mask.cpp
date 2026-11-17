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
#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/vector.hpp"

using namespace duckdb; // NOLINT

TEST_CASE("A mask selects every row of a selection sized to the row count", "[selection_vector]") {
	constexpr sel_t UNTOUCHED = 0xFFFFFFFF;
	const uint64_t mask = 0x1F;
	sel_t input_rows[] = {10, 12, 14, 16, 18};
	const SelectionVector input(input_rows, 5);
	const SelectionVector *sources[] = {nullptr, &input};
	for (const auto *source : sources) {
		sel_t buffer[8];
		for (auto &entry : buffer) {
			entry = UNTOUCHED;
		}
		REQUIRE(SelectionVector::SelectFromMask(&mask, 5, source, array_ptr<sel_t>(buffer, 5)) == 5);
		for (idx_t i = 0; i < 5; i++) {
			REQUIRE(buffer[i] == (source ? 10 + 2 * i : i));
		}
		for (idx_t i = 5; i < 8; i++) {
			REQUIRE(buffer[i] == UNTOUCHED);
		}
	}
}

TEST_CASE("A mask selects the rows of an input selection, also into that selection", "[selection_vector]") {
	constexpr sel_t UNTOUCHED = 0xFFFFFFFF;
	for (idx_t count : {1, 7, 8, 9, 63, 64, 65, 127, 129}) {
		for (idx_t every : {1, 2, 3, 17, 200}) {
			uint64_t mask[3] {};
			for (idx_t row = 0; row < 192; row += every) {
				mask[row / 64] |= uint64_t(1) << (row % 64);
			}
			duckdb::vector<sel_t> input(count);
			for (idx_t row = 0; row < count; row++) {
				input[row] = UnsafeNumericCast<sel_t>(10 + 3 * row);
			}
			for (auto match : {false, true}) {
				for (auto in_place : {false, true}) {
					INFO(count << " rows, every " << every << ", match " << match << ", in place " << in_place);
					duckdb::vector<sel_t> output(count + 1, UNTOUCHED);
					if (in_place) {
						std::copy(input.begin(), input.end(), output.begin());
					}
					const SelectionVector sel(in_place ? output.data() : input.data(), count);
					const auto selected = SelectionVector::SelectFromMask(
					    mask, count, &sel, array_ptr<sel_t>(output.data(), count), match);
					idx_t next = 0;
					for (idx_t row = 0; row < count; row++) {
						if ((row % every == 0) == match) {
							REQUIRE(next < selected);
							REQUIRE(output[next++] == 10 + 3 * row);
						}
					}
					REQUIRE(next == selected);
					REQUIRE(output.back() == UNTOUCHED);
				}
			}
		}
	}

#ifndef DUCKDB_CRASH_ON_ASSERT
	const uint64_t mask = 0xFF;
	sel_t output[8];
	const SelectionVector short_input(7);
	REQUIRE_THROWS_WITH(SelectionVector::SelectFromMask(&mask, 8, &short_input, array_ptr<sel_t>(output, 8)),
	                    Catch::Contains("Attempted to construct a sub-array"));
	const SelectionVector input(8);
	REQUIRE_THROWS_WITH(SelectionVector::SelectFromMask(&mask, 8, &input, array_ptr<sel_t>(output, 7)),
	                    Catch::Contains("Attempted to construct a sub-array"));
#endif
}
