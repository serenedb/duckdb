//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/csv_encoder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/message_buffer.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/formats/byte_escaper.hpp"
#include "duckdb/formats/text_rows.hpp"

#include <span>
#include <type_traits>

namespace duckdb {

class TimestampTzZone;

inline bool CsvQuotes(const ByteSet &specials, std::string_view field, std::string_view null_str) {
	return field == null_str || specials.In(field);
}

idx_t CsvEscapes(std::string_view field, char quote, char escape);
idx_t CsvWriteQuoted(char *out, std::string_view field, char quote, char escape);
idx_t CsvQuoteInPlace(char *data, idx_t size, char quote, char escape);
ByteSet CsvWriteSpecials(char delimiter, char quote, char comment = '\0');

struct CsvQuoting {
	char quote;
	char escape;
	std::string_view null_str;
	const ByteSet *specials;
	bool end_marker = false;
	bool force = false;
	bool empty = false;
	bool null_any_case = false;
};

[[gnu::always_inline]] inline bool CsvQuotes(const CsvQuoting &quoting, const ByteSet &specials,
                                             std::string_view field) {
	if (quoting.null_any_case ? StringUtil::CIEquals(field, quoting.null_str) : field == quoting.null_str) {
		return true;
	}
	return quoting.force || specials.In(field) || (quoting.empty && field.empty()) ||
	       (quoting.end_marker && field == "\\.");
}

[[gnu::always_inline]] inline bool CsvQuotes(const CsvQuoting &quoting, std::string_view field) {
	return CsvQuotes(quoting, *quoting.specials, field);
}

class CsvStringColumn {
public:
	TextColumn Bind(const CsvQuoting &quoting, const UnifiedVectorFormat &data);

private:
	static void Size(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes);
	static void Write(const TextColumn &column, idx_t begin, idx_t count, char **cursors);

	CsvQuoting quoting {};
	const UnifiedVectorFormat *data = nullptr;
	idx_t measured = 0;
	vector<uint8_t> classes;
};

struct CsvEncoding {
	char delimiter;
	char quote;
	char escape;
	const string &null_str;
	const vector<bool> &force_quote;
	const ByteSet &specials;
	const string &newline;
	bool newline_before;
	const TimestampTzZone *zone = nullptr;
};

struct CsvColumnState;

struct CsvEncodeScratch {
	CsvEncodeScratch();
	~CsvEncodeScratch();
	vector<CsvColumnState> states;
	vector<TextColumn> columns;
	TextRows rows;
};

bool CsvWritesDirectly(const LogicalType &type, const ByteSet &specials, const string &null_str);

void CsvEncodeChunk(const CsvEncoding &encoding, DataChunk &input, message::Buffer &out, bool first_without_before,
                    CsvEncodeScratch &scratch);
void CsvWriteHeader(CsvQuoting quoting, char delimiter, const vector<bool> &force_quote,
                    std::span<const Identifier> names, message::Writer &writer);
void CsvEncodeHeader(const CsvEncoding &encoding, const vector<Identifier> &names, message::Buffer &out);

} // namespace duckdb
