#pragma once

#include "duckdb/common/types/string_type.hpp"
#include "duckdb/formats/byte_escaper.hpp"
#include "duckdb/function/cast/default_casts.hpp"

namespace duckdb {

struct NestedChildText {
	idx_t (*length)(const string_t &string, bool &needs_quotes);
	idx_t (*write)(void *dest, const string_t &string, bool needs_quotes);
};

struct NestedToVarcharCast {
public:
	static constexpr ByteSet QUOTE_BYTES {"\"'(),:=[]{}\\"};
	static constexpr ByteSet OWN_TEXT_QUOTE_BYTES {"\"'(),=[]{}\\"};

	//! How the text of a child is written into the text of the nested value around it. UNION and VARIANT children
	//! write their values as strings - their cast is wrapped so that these are quoted and escaped like VARCHAR
	//! children, unless the value is nested. The text of a type that writes its own is quoted as a whole instead.
	static NestedChildText BindChildText(BindCastInput &input, const LogicalType &child_type,
	                                     optional_ptr<BoundCastInfo> child_cast);
};

} // namespace duckdb
