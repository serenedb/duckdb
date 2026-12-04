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
#include "duckdb/common/types/selection_vector.hpp"

using namespace duckdb; // NOLINT

TEST_CASE("A mask selects every row of a selection sized to the row count", "[selection_vector]") {
	const uint64_t mask = 0x1F;
	SelectionVector rows(5);
	REQUIRE(rows.SelectMask(&mask, 5) == 5);
	for (idx_t i = 0; i < 5; i++) {
		REQUIRE(rows.get_index(i) == i);
	}

	SelectionVector input(5);
	for (idx_t i = 0; i < 5; i++) {
		input.set_index(i, 10 + 2 * i);
	}
	SelectionVector mapped(5);
	REQUIRE(mapped.SelectMask(&mask, 5, &input) == 5);
	for (idx_t i = 0; i < 5; i++) {
		REQUIRE(mapped.get_index(i) == 10 + 2 * i);
	}
}
