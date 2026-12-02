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

#pragma once

#include "duckdb/common/types/timestamp_base.hpp"

namespace duckdb {

struct CoarsenTimestamp {
	template <class SRC, class DST>
	static inline DST Operation(SRC input) {
		static_assert(SRC::PRECISION > DST::PRECISION, "CoarsenTimestamp only coarsens");
		if (!input.IsFinite()) {
			return DST(input.value);
		}
		//	Round away from the epoch.
		//	Scale first so we don't overflow.
		constexpr int64_t scaling = SRC::PRECISION / DST::PRECISION / 2;
		auto value = input.value / scaling;
		value += value < 0 ? -1 : 1;
		return DST(value / 2);
	}

	//! False, if a value rounded to milliseconds or seconds went past the largest (or smallest) timestamp, which
	//! nanoseconds never reach
	template <class SRC, class DST>
	static inline bool InRange(DST rounded) {
		if constexpr (SRC::PRECISION > timestamp_t::PRECISION) {
			return true;
		} else {
			constexpr int64_t limit = NumericLimits<int64_t>::Maximum() / (timestamp_t::PRECISION / DST::PRECISION);
			return (rounded.value >= -limit && rounded.value <= limit) || !rounded.IsFinite();
		}
	}
};

} // namespace duckdb
