#include "duckdb/common/csv_writer.hpp"

#include "duckdb/common/serializer/write_stream.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_reader_options.hpp"

namespace duckdb {

static string TransformNewLine(string new_line) {
	new_line = StringUtil::Replace(new_line, "\\r", "\r");
	return StringUtil::Replace(new_line, "\\n", "\n");
}

CSVWriterOptions::CSVWriterOptions(const string &delim, const char &quote, const string &write_newline,
                                   char comment_char) {
	specials.Add('\n');
	specials.Add('\r');
	// quote values containing the comment char so they are not read back as comments (see #17744)
	if (comment_char != '\0') {
		specials.Add(comment_char);
	}
	specials.Add(delim[0]);
	specials.Add(quote);

	if (!write_newline.empty()) {
		newline = TransformNewLine(write_newline);
	}
}

// The comment char to protect on write. Defaults to '#' when unset, since the sniffer detects '#'
// comments by default; an explicit comment (including the empty '\0' from `comment ''`) is honored.
static char GetWriteCommentChar(CSVReaderOptions &options) {
	auto &comment = options.dialect_options.state_machine_options.comment;
	return comment.IsSetByUser() ? comment.GetValue() : '#';
}

CSVWriterOptions::CSVWriterOptions(CSVReaderOptions &options)
    : CSVWriterOptions(options.dialect_options.state_machine_options.delimiter.GetValue(),
                       options.dialect_options.state_machine_options.quote.GetValue(), options.write_newline,
                       GetWriteCommentChar(options)) {
}

CsvEncoding CSVWriterOptions::Encoding(const CSVReaderOptions &options) const {
	auto &dialect = options.dialect_options.state_machine_options;
	return {dialect.delimiter.GetValue()[0],
	        dialect.quote.GetValue(),
	        dialect.escape.GetValue(),
	        options.null_str[0],
	        options.force_quote,
	        specials,
	        newline,
	        newline_writing_mode == CSVNewLineMode::WRITE_BEFORE};
}

static constexpr size_t CSV_WRITER_CHUNK_MIN = size_t(4) << 10;
static constexpr size_t CSV_WRITER_CHUNK_MAX = size_t(1) << 20;

CSVWriter::CSVWriter(WriteStream &stream, vector<Identifier> name_list)
    : writer_options(options.dialect_options.state_machine_options.delimiter.GetValue(),
                     options.dialect_options.state_machine_options.quote.GetValue(), options.write_newline),
      write_stream(stream), buffer(CSV_WRITER_CHUNK_MIN, CSV_WRITER_CHUNK_MAX) {
	auto size = name_list.size();
	options.name_list = std::move(name_list);
	options.force_quote.resize(size, false);
}

CSVWriter::~CSVWriter() = default;

void CSVWriter::Initialize() {
	if (!options.prefix.empty()) {
		write_stream.WriteData(const_data_ptr_cast(options.prefix.data()), options.prefix.size());
	}
	if (!(options.dialect_options.header.IsSetByUser() && !options.dialect_options.header.GetValue())) {
		CsvEncodeHeader(writer_options.Encoding(options), options.name_list, buffer);
		Flush();
		written_anything = true;
	}
}

void CSVWriter::WriteChunk(DataChunk &input) {
	D_ASSERT(options.null_str.size() == 1);
	const auto encoding = writer_options.Encoding(options);
	CsvEncodeChunk(encoding, input, buffer, !written_anything, scratch);
	written_anything = written_anything || input.size() != 0;
}

void CSVWriter::Flush() {
	const auto chain = buffer.ReleaseChain();
	for (auto *chunk = chain.head; chunk; chunk = chunk->Next()) {
		const auto data = chunk->Data(chunk->GetEnd());
		write_stream.WriteData(data.data(), data.size());
	}
}

} // namespace duckdb
