#pragma once

#include "duckdb/formats/byte_escaper.hpp"

namespace duckdb {

struct NestedToVarcharCast {
public:
	static const ByteSet QUOTE_BYTES;
	static const ByteSet OWN_TEXT_QUOTE_BYTES;
};

} // namespace duckdb
