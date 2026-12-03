//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/value_text.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/number_text.hpp"
#include "duckdb/common/text_form.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/formats/text_rows.hpp"

#include <string_view>

namespace duckdb {

struct ValueTextFraming {
	std::string_view null_text;
	bool length_prefixed = false;
};

struct ValueTextState {
	const UnifiedVectorFormat *data = nullptr;
	ValueTextFraming framing;
	uint8_t width = 0;
	uint8_t scale = 0;
	NumberText::IntegerChoice choice {false, true};
};

char *WritePostgresDate(date_t date, char *out);
char *WritePostgresTimestamp(timestamp_t timestamp, char *out);

class ValueTextColumn {
public:
	template <class FORM>
	static bool Supports(const LogicalType &type);
	template <class FORM>
	static std::string_view Alphabet(const LogicalType &type);

	template <class FORM>
	TextColumn Bind(const LogicalType &type, const UnifiedVectorFormat &data, const ValueTextFraming &framing);

private:
	ValueTextState state;
	TextRenderedColumn rendered;
};

} // namespace duckdb
