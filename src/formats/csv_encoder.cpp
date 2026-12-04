#include "duckdb/formats/csv_encoder.hpp"

#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/number_text.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/formats/value_text.hpp"

namespace duckdb {

namespace {

enum CsvFieldQuoting : uint8_t {
	FIELD_RAW = 0,
	FIELD_QUOTED = 1,
	FIELD_ESCAPED = 2,
	FIELD_NULL = 3,
};

[[gnu::always_inline]] inline CsvFieldQuoting Classify(const CsvQuoting &quoting, const ByteSet &specials,
                                                       std::string_view field, uint32_t &field_size) {
	if (quoting.quote == '\0' || !CsvQuotes(quoting, specials, field)) {
		field_size = NumericCast<uint32_t>(field.size());
		return FIELD_RAW;
	}
	const idx_t escapes = CsvEscapes(field, quoting.quote, quoting.escape);
	field_size = NumericCast<uint32_t>(field.size() + 2 + escapes);
	return escapes ? FIELD_ESCAPED : FIELD_QUOTED;
}

char *WriteClassified(const CsvQuoting &quoting, char *out, std::string_view field, CsvFieldQuoting quoted) {
	switch (quoted) {
	case FIELD_NULL:
		memcpy(out, quoting.null_str.data(), quoting.null_str.size());
		return out + quoting.null_str.size();
	case FIELD_RAW:
		memcpy(out, field.data(), field.size());
		return out + field.size();
	case FIELD_QUOTED:
		*out++ = quoting.quote;
		memcpy(out, field.data(), field.size());
		out += field.size();
		*out++ = quoting.quote;
		return out;
	case FIELD_ESCAPED:
		return out + CsvWriteQuoted(out, field, quoting.quote, quoting.escape);
	}
	return out;
}

CsvQuoting QuotingOf(const CsvEncoding &encoding, bool force) {
	return {encoding.quote, encoding.escape, encoding.null_str, &encoding.specials, false, force};
}

bool ForceQuote(const CsvEncoding &encoding, idx_t column) {
	return column < encoding.force_quote.size() && encoding.force_quote[column];
}

} // namespace

idx_t CsvEscapes(std::string_view field, char quote, char escape) {
	return escape == '\0' ? 0 : CountSpecials(field, MatchAny(quote, escape));
}

idx_t CsvWriteQuoted(char *out, std::string_view field, char quote, char escape) {
	char *cursor = out;
	*cursor++ = quote;
	if (escape == '\0') {
		memcpy(cursor, field.data(), field.size());
		cursor += field.size();
	} else {
		cursor = WritePrefixed(cursor, field, MatchAny(quote, escape), escape);
	}
	*cursor++ = quote;
	return NumericCast<idx_t>(cursor - out);
}

idx_t CsvQuoteInPlace(char *data, idx_t size, char quote, char escape) {
	const idx_t escapes = CsvEscapes(std::string_view(data, size), quote, escape);
	data[size + escapes + 1] = quote;
	PrefixInPlace(data, size, escapes, 1, MatchAny(quote, escape), escape);
	*data = quote;
	return size + escapes + 2;
}

ByteSet CsvWriteSpecials(char delimiter, char quote, char comment) {
	ByteSet specials;
	specials.Add('\n');
	specials.Add('\r');
	if (comment != '\0') {
		specials.Add(comment);
	}
	specials.Add(delimiter);
	specials.Add(quote);
	return specials;
}

struct CsvColumnState {
	const CsvEncoding *encoding = nullptr;
	UnifiedVectorFormat data;
	ValueTextColumn text;
	CsvStringColumn strings;
	bool force = false;
};

CsvEncodeScratch::CsvEncodeScratch() = default;
CsvEncodeScratch::~CsvEncodeScratch() = default;

TextColumn CsvStringColumn::Bind(const CsvQuoting &quoting_p, const UnifiedVectorFormat &data_p) {
	quoting = quoting_p;
	data = &data_p;
	TextColumn column;
	column.state = this;
	column.size = Size;
	column.write = Write;
	return column;
}

void CsvStringColumn::Size(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes) {
	auto &self = *static_cast<CsvStringColumn *>(const_cast<void *>(column.state));
	self.measured = begin;
	self.classes.resize(count);
	const auto &format = *self.data;
	const auto values = UnifiedVectorFormat::GetData<string_t>(format);
	const CsvQuoting quoting = self.quoting;
	const ByteSet specials = *quoting.specials;
	const auto null_size = NumericCast<uint32_t>(quoting.null_str.size());
	for (idx_t row = 0; row < count; row++) {
		const auto idx = format.sel->get_index(begin + row);
		if (!format.validity.RowIsValid(idx)) {
			sizes[row] = null_size;
			self.classes[row] = FIELD_NULL;
			continue;
		}
		self.classes[row] = Classify(quoting, specials, values[idx].AsView(), sizes[row]);
	}
}

void CsvStringColumn::Write(const TextColumn &column, idx_t begin, idx_t count, char **cursors) {
	const auto &self = *static_cast<const CsvStringColumn *>(column.state);
	const auto &format = *self.data;
	const auto values = UnifiedVectorFormat::GetData<string_t>(format);
	const auto classes = self.classes.data() + (begin - self.measured);
	for (idx_t row = 0; row < count; row++) {
		const auto quoted = static_cast<CsvFieldQuoting>(classes[row]);
		const auto field =
		    quoted == FIELD_NULL ? std::string_view() : values[format.sel->get_index(begin + row)].AsView();
		cursors[row] = WriteClassified(self.quoting, cursors[row], field, quoted);
	}
}

namespace {

TextColumn BindCsvColumn(CsvColumnState &state, Vector &vector, idx_t count) {
	vector.ToUnifiedFormat(count, state.data);
	const auto &type = vector.GetType();
	if (type.id() == LogicalTypeId::VARCHAR) {
		return state.strings.Bind(QuotingOf(*state.encoding, state.force), state.data);
	}
	ValueTextFraming framing;
	framing.null_text = state.encoding->null_str;
	framing.zone = state.encoding->zone;
	return state.text.Bind<TextForm::DuckDB>(type, state.data, framing);
}

} // namespace

bool CsvWritesDirectly(const LogicalType &type, const ByteSet &specials, const string &null_str) {
	if (!ValueTextColumn::Supports<TextForm::DuckDB>(type)) {
		return false;
	}
	const auto alphabet = ValueTextColumn::Alphabet<TextForm::DuckDB>(type);
	if (specials.In(alphabet)) {
		return false;
	}
	for (auto c : null_str) {
		if (alphabet.find(c) == std::string_view::npos) {
			return true;
		}
	}
	return null_str.empty();
}

void CsvEncodeChunk(const CsvEncoding &encoding, DataChunk &input, message::Buffer &out, bool first_without_before,
                    CsvEncodeScratch &scratch) {
	const idx_t count = input.size();
	if (count == 0) {
		return;
	}
	const idx_t columns = input.ColumnCount();
	scratch.states.resize(columns);
	scratch.columns.resize(columns);
	for (idx_t column = 0; column < columns; column++) {
		auto &state = scratch.states[column];
		state.encoding = &encoding;
		state.force = ForceQuote(encoding, column);
		scratch.columns[column] = BindCsvColumn(state, input.data[column], count);
	}
	TextRowShape shape;
	shape.delimiter = std::string_view(&encoding.delimiter, 1);
	if (encoding.newline_before) {
		shape.before = encoding.newline;
		shape.first_without_before = first_without_before;
	} else {
		shape.after = encoding.newline;
	}
	scratch.rows.Measure(scratch.columns, 0, count, shape);
	idx_t total = 0;
	for (idx_t row = 0; row < count; row++) {
		total += scratch.rows.RowSize(row);
	}
	message::Writer writer(out);
	writer.Write(total, [&](uint8_t *data) {
		return scratch.rows.Write(scratch.columns, shape, 0, count, char_ptr_cast(data));
	});
	writer.Commit(false);
}

void CsvEncodeHeader(const CsvEncoding &encoding, const vector<Identifier> &names, message::Buffer &out) {
	string line;
	for (idx_t i = 0; i < names.size(); i++) {
		if (i > 0) {
			writer.Write(std::string_view(&delimiter, 1));
		}
		auto &name = names[i];
		quoting.force = i < force_quote.size() && force_quote[i];
		const std::string_view text(name.c_str(), name.size());
		const auto quoted = Classify(quoting, encoding.specials, text, size);
		const idx_t offset = line.size();
		line.resize(offset + size);
		WriteClassified(quoting, &line[offset], text, quoted);
	}
}

void CsvEncodeHeader(const CsvEncoding &encoding, const vector<Identifier> &names, message::Buffer &out) {
	message::Writer writer(out);
	writer.Write(line);
	writer.Commit(false);
}

} // namespace duckdb
