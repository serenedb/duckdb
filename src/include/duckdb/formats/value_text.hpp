//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/value_text.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/number_text.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/formats/text_rows.hpp"

#include <string_view>

namespace duckdb {

enum class TextForm : uint8_t { DUCKDB_TEXT, POSTGRES_TEXT, JSON_TEXT };

class VectorRows {
public:
	explicit VectorRows(const UnifiedVectorFormat &data) : sel(data.sel->data()), validity(data.validity.GetData()) {
	}
	idx_t Index(idx_t row) const {
		return sel ? sel[row] : row;
	}
	bool Valid(idx_t idx) const {
		return !validity || ValidityMask::RowIsValid(validity[idx / ValidityMask::BITS_PER_VALUE],
		                                             idx % ValidityMask::BITS_PER_VALUE);
	}

private:
	const sel_t *sel;
	const validity_t *validity;
};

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
	static bool Supports(TextForm form, const LogicalType &type);
	static std::string_view Alphabet(TextForm form, const LogicalType &type);

	TextColumn Bind(TextForm form, const LogicalType &type, const UnifiedVectorFormat &data,
	                const ValueTextFraming &framing);

private:
	ValueTextState state;
	TextRenderedColumn rendered;
};

} // namespace duckdb
