//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/csv_encoder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/message_buffer.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/formats/byte_escaper.hpp"
#include "duckdb/formats/text_rows.hpp"

namespace duckdb {

class TimestampTzZone;

inline bool CsvQuotes(const ByteSet &specials, std::string_view field, std::string_view null_str) {
	return field == null_str || specials.In(field);
}

idx_t CsvEscapes(std::string_view field, char quote, char escape);
idx_t CsvWriteQuoted(char *out, std::string_view field, char quote, char escape);
idx_t CsvQuoteInPlace(char *data, idx_t size, char quote, char escape);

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
void CsvEncodeHeader(const CsvEncoding &encoding, const vector<Identifier> &names, message::Buffer &out);

} // namespace duckdb
