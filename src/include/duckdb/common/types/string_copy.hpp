//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/types/string_copy.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/read_within_page.hpp"
#include "duckdb/common/types/string_type.hpp"

#include <cstring>

namespace duckdb {

static constexpr idx_t STRING_COPY_SLACK = 64;

[[gnu::always_inline]] inline void CopyStringWithSlack(data_ptr_t out, const string_t &value) {
	const auto size = value.GetSize();
	if (value.IsInlined()) {
		memcpy(out, value.GetData(), string_t::INLINE_LENGTH);
	} else if (size <= STRING_COPY_SLACK && ReadableWithinPage(value.GetData(), STRING_COPY_SLACK)) {
		memcpy(out, value.GetData(), STRING_COPY_SLACK);
	} else {
		memcpy(out, value.GetData(), size);
	}
}

} // namespace duckdb
