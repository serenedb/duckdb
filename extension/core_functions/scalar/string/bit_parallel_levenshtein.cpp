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

#include "core_functions/scalar/bit_parallel_levenshtein.hpp"

#include "duckdb/common/assert.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/main/context.hpp"

namespace duckdb {

namespace {

template <class T>
struct PatternPositions;

template <>
struct PatternPositions<char> {
	uint64_t &operator[](char character) {
		return positions[static_cast<unsigned char>(character)];
	}

	uint64_t positions[128] = {};
};

template <>
struct PatternPositions<int32_t> {
	static constexpr uint32_t SLOTS = 2 * BitParallelLevenshtein::MAX_PATTERN_SIZE;

	uint64_t &operator[](int32_t character) {
		auto slot = static_cast<uint32_t>(character) % SLOTS;
		while (positions[slot] && characters[slot] != character) {
			slot = (slot + 1) % SLOTS;
		}
		characters[slot] = character;
		return positions[slot];
	}

	int32_t characters[SLOTS];
	uint64_t positions[SLOTS] = {};
};

} // namespace

template <class T>
idx_t BitParallelLevenshtein::Distance(Context &context, const T *pattern, idx_t pattern_size, const T *text,
                                       idx_t text_size) {
	static constexpr idx_t CHECK_CHARACTERS = 1 << 20;
	D_ASSERT(pattern_size > 0 && pattern_size <= MAX_PATTERN_SIZE);
	PatternPositions<T> peq;
	for (idx_t i = 0; i < pattern_size; i++) {
		peq[pattern[i]] |= uint64_t(1) << i;
	}
	const uint64_t last = uint64_t(1) << (pattern_size - 1);
	uint64_t pv = ~uint64_t(0);
	uint64_t mv = 0;
	idx_t score = pattern_size;
	for (idx_t chunk = 0; chunk < text_size; chunk += CHECK_CHARACTERS) {
		if (chunk != 0) {
			context.InterruptCheck();
		}
		const idx_t chunk_end = MinValue(text_size, chunk + CHECK_CHARACTERS);
		for (idx_t j = chunk; j < chunk_end; j++) {
			const uint64_t eq = peq[text[j]];
			const uint64_t xv = eq | mv;
			const uint64_t xh = (((eq & pv) + pv) ^ pv) | eq;
			uint64_t ph = mv | ~(xh | pv);
			uint64_t mh = pv & xh;
			if (ph & last) {
				score++;
			} else if (mh & last) {
				score--;
			}
			ph = (ph << 1) | 1;
			mh <<= 1;
			pv = mh | ~(xv | ph);
			mv = ph & xv;
		}
	}
	return score;
}

template idx_t BitParallelLevenshtein::Distance(Context &, const char *, idx_t, const char *, idx_t);
template idx_t BitParallelLevenshtein::Distance(Context &, const int32_t *, idx_t, const int32_t *, idx_t);

} // namespace duckdb
