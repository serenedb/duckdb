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

class CsvClassifier {
public:
	explicit CsvClassifier(const CsvEncoding &encoding_p) : encoding(encoding_p) {
	}

	CsvFieldQuoting Classify(const char *data, idx_t size, bool force, uint32_t &field_size) const {
		const std::string_view field(data, size);
		if (encoding.quote == '\0' || (!force && !CsvQuotes(encoding.specials, field, encoding.null_str))) {
			field_size = NumericCast<uint32_t>(size);
			return FIELD_RAW;
		}
		const idx_t escapes = CsvEscapes(field, encoding.quote, encoding.escape);
		field_size = NumericCast<uint32_t>(size + 2 + escapes);
		return escapes ? FIELD_ESCAPED : FIELD_QUOTED;
	}

	char *Write(char *out, const char *data, idx_t size, CsvFieldQuoting quoting) const {
		switch (quoting) {
		case FIELD_NULL:
			memcpy(out, encoding.null_str.data(), encoding.null_str.size());
			return out + encoding.null_str.size();
		case FIELD_RAW:
			memcpy(out, data, size);
			return out + size;
		case FIELD_QUOTED:
			*out++ = encoding.quote;
			memcpy(out, data, size);
			out += size;
			*out++ = encoding.quote;
			return out;
		case FIELD_ESCAPED:
			return out + CsvWriteQuoted(out, std::string_view(data, size), encoding.quote, encoding.escape);
		}
		return out;
	}

private:
	const CsvEncoding &encoding;
};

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

struct CsvColumnState {
	const CsvEncoding *encoding = nullptr;
	const void *classifier = nullptr;
	const Vector *source = nullptr;
	UnifiedVectorFormat data;
	ValueTextColumn text;
	vector<uint8_t> quoting;
	bool force = false;
};

CsvEncodeScratch::CsvEncodeScratch() = default;
CsvEncodeScratch::~CsvEncodeScratch() = default;

namespace {

const CsvColumnState &StateOf(const TextColumn &column) {
	return *static_cast<const CsvColumnState *>(column.state);
}

void SizeStringColumn(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes) {
	auto &state = *static_cast<CsvColumnState *>(const_cast<void *>(column.state));
	state.quoting.resize(count);
	auto values = state.source->Values<string_t>();
	const auto null_size = NumericCast<uint32_t>(state.encoding->null_str.size());
	for (idx_t row = 0; row < count; row++) {
		auto entry = values[begin + row];
		if (!entry.IsValid()) {
			sizes[row] = null_size;
			state.quoting[row] = FIELD_NULL;
			continue;
		}
		auto value = entry.GetValue();
		state.quoting[row] = static_cast<const CsvClassifier *>(state.classifier)
		                         ->Classify(value.GetData(), value.GetSize(), state.force, sizes[row]);
	}
}

void WriteStringColumn(const TextColumn &column, idx_t begin, idx_t count, char **cursors) {
	const auto &state = StateOf(column);
	auto values = state.source->Values<string_t>();
	const auto quoting = state.quoting.data();
	const auto &classifier = *static_cast<const CsvClassifier *>(state.classifier);
	for (idx_t row = 0; row < count; row++) {
		const auto field = static_cast<CsvFieldQuoting>(quoting[row]);
		if (field == FIELD_NULL) {
			cursors[row] = classifier.Write(cursors[row], nullptr, 0, field);
			continue;
		}
		auto value = values[begin + row].GetValue();
		cursors[row] = classifier.Write(cursors[row], value.GetData(), value.GetSize(), field);
	}
}

TextColumn BindCsvColumn(CsvColumnState &state, Vector &vector, idx_t count) {
	state.source = &vector;
	const auto &type = vector.GetType();
	if (type.id() == LogicalTypeId::VARCHAR) {
		TextColumn column;
		column.state = &state;
		column.size = SizeStringColumn;
		column.write = WriteStringColumn;
		return column;
	}
	vector.ToUnifiedFormat(count, state.data);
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
	const CsvClassifier classifier(encoding);
	scratch.states.resize(columns);
	scratch.columns.resize(columns);
	for (idx_t column = 0; column < columns; column++) {
		auto &state = scratch.states[column];
		state.encoding = &encoding;
		state.classifier = &classifier;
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
	const CsvClassifier classifier(encoding);
	string line;
	for (idx_t i = 0; i < names.size(); i++) {
		if (i > 0) {
			line += encoding.delimiter;
		}
		auto &name = names[i];
		uint32_t size = 0;
		const auto quoting = classifier.Classify(name.c_str(), name.size(), ForceQuote(encoding, i), size);
		const idx_t offset = line.size();
		line.resize(offset + size);
		classifier.Write(&line[offset], name.c_str(), name.size(), quoting);
	}
	message::Writer writer(out);
	writer.Write(line);
	writer.Commit(false);
}

} // namespace duckdb
