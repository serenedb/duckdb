#include "duckdb/formats/csv_encoder.hpp"

#include "duckdb/common/read_within_page.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/number_text.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/formats/csv_simd.hpp"

#include <bit>

namespace duckdb {

namespace {

template <class MATCH>
uint64_t BlockBits(std::string_view field, idx_t i, MATCH &&match) {
	const idx_t rest = field.size() - i;
	const char *block = field.data() + i;
	if (rest >= CSV_BLOCK_BYTES) {
		return match(CsvVector(block));
	}
	char padded[CSV_BLOCK_BYTES];
	if (!ReadableWithinPage(block, CSV_BLOCK_BYTES)) {
		memset(padded, 0, CSV_BLOCK_BYTES);
		memcpy(padded, block, rest);
		block = padded;
	}
	return match(CsvVector(block)) & ((uint64_t(1) << rest) - 1);
}

uint64_t EscapedBits(std::string_view field, idx_t i, char quote, char escape) {
	return BlockBits(field, i, [&](const CsvVector &block) { return block.EqualAny(quote, escape); });
}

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
		if (encoding.quote == '\0' || (!force && !encoding.specials.Quote(field, encoding.null_str))) {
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

void CsvSpecials::Add(char byte) {
	const auto value = static_cast<uint8_t>(byte);
	auto &group = high[value >> 4];
	if (!group) {
		if (groups == 8) {
			throw InternalException("CsvSpecials holds bytes of at most eight different high nibbles");
		}
		group = static_cast<uint8_t>(1U << groups++);
	}
	low[value & 0x0F] |= group;
}

idx_t CsvSpecials::Find(std::string_view field, idx_t from) const {
	for (idx_t i = from; i < field.size(); i += CSV_BLOCK_BYTES) {
		if (const uint64_t bits =
		        BlockBits(field, i, [&](const CsvVector &block) { return block.Lookup(low, high); })) {
			return i + NumericCast<idx_t>(std::countr_zero(bits));
		}
	}
	return field.size();
}

idx_t CsvEscapes(std::string_view field, char quote, char escape) {
	if (escape == '\0') {
		return 0;
	}
	idx_t escapes = 0;
	for (idx_t i = 0; i < field.size(); i += CSV_BLOCK_BYTES) {
		escapes += NumericCast<idx_t>(std::popcount(EscapedBits(field, i, quote, escape)));
	}
	return escapes;
}

idx_t CsvWriteQuoted(char *out, std::string_view field, char quote, char escape) {
	char *begin = out;
	*out++ = quote;
	idx_t from = 0;
	if (escape != '\0') {
		for (idx_t i = 0; i < field.size(); i += CSV_BLOCK_BYTES) {
			for (uint64_t bits = EscapedBits(field, i, quote, escape); bits; bits &= bits - 1) {
				const idx_t at = i + NumericCast<idx_t>(std::countr_zero(bits));
				memcpy(out, field.data() + from, at - from);
				out += at - from;
				*out++ = escape;
				from = at;
			}
		}
	}
	memcpy(out, field.data() + from, field.size() - from);
	out += field.size() - from;
	*out++ = quote;
	return NumericCast<idx_t>(out - begin);
}

idx_t CsvQuoteInPlace(char *data, idx_t size, char quote, char escape) {
	const std::string_view field(data, size);
	const idx_t escapes = CsvEscapes(field, quote, escape);
	data[size + escapes + 1] = quote;
	idx_t end = size;
	idx_t shift = escapes + 1;
	for (idx_t i = size ? (size - 1) / CSV_BLOCK_BYTES * CSV_BLOCK_BYTES : 0; shift > 1; i -= CSV_BLOCK_BYTES) {
		for (uint64_t bits = EscapedBits(field, i, quote, escape); bits;) {
			const auto bit = NumericCast<idx_t>(63 - std::countl_zero(bits));
			const idx_t at = i + bit;
			memmove(data + at + shift, data + at, end - at);
			data[at + --shift] = escape;
			end = at;
			bits &= ~(uint64_t(1) << bit);
		}
	}
	memmove(data + 1, data, end);
	*data = quote;
	return size + escapes + 2;
}

struct CsvColumnState {
	const CsvEncoding *encoding = nullptr;
	const void *classifier = nullptr;
	const Vector *source = nullptr;
	UnifiedVectorFormat data;
	vector<uint8_t> quoting;
	bool force = false;
	uint8_t width = 0;
	uint8_t scale = 0;
};

CsvEncodeScratch::CsvEncodeScratch() = default;
CsvEncodeScratch::~CsvEncodeScratch() = default;

namespace {

template <class T>
uint32_t IntegerTextSize(T value) {
	uint32_t sign = 0;
	if constexpr (std::is_signed<T>::value) {
		sign = value < 0;
	}
	return sign + NumberText::Digits(NumberText::Magnitude(value));
}

class DirectRows {
public:
	explicit DirectRows(const UnifiedVectorFormat &data) : sel(data.sel->data()), validity(data.validity.GetData()) {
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

const CsvColumnState &StateOf(const TextColumn &column) {
	return *static_cast<const CsvColumnState *>(column.state);
}

void WriteNull(const CsvEncoding &encoding, char *&cursor) {
	memcpy(cursor, encoding.null_str.data(), encoding.null_str.size());
	cursor += encoding.null_str.size();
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

template <class T>
void SizeIntegerColumn(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes) {
	const auto &state = StateOf(column);
	const auto &data = state.data;
	const auto values = UnifiedVectorFormat::GetData<T>(data);
	const DirectRows direct(data);
	const auto null_size = NumericCast<uint32_t>(state.encoding->null_str.size());
	for (idx_t row = 0; row < count; row++) {
		const auto idx = direct.Index(begin + row);
		sizes[row] = direct.Valid(idx) ? IntegerTextSize(values[idx]) : null_size;
	}
}

template <class ARCH, class T>
[[gnu::always_inline]] inline void WriteIntegerColumnLoop(const TextColumn &column, idx_t begin, idx_t count,
                                                          char **cursors) {
	const auto &state = StateOf(column);
	const auto &data = state.data;
	const auto values = UnifiedVectorFormat::GetData<T>(data);
	const DirectRows direct(data);
	for (idx_t row = 0; row < count; row++) {
		const auto idx = direct.Index(begin + row);
		char *dst = cursors[row];
		if (!direct.Valid(idx)) {
			WriteNull(*state.encoding, dst);
			cursors[row] = dst;
			continue;
		}
		const T value = values[idx];
		bool negative = false;
		if constexpr (std::is_signed<T>::value && !ARCH::NON_NEGATIVE) {
			negative = value < 0;
			*dst = '-';
			dst += negative;
		}
		const auto magnitude = NumberText::Magnitude(value);
		cursors[row] = ARCH::WriteUnsignedExact(magnitude, NumberText::Digits(magnitude), dst);
	}
}

template <class T>
void WriteIntegerColumn(const TextColumn &column, idx_t begin, idx_t count, char **cursors) {
	const auto &state = StateOf(column);
	const auto values = UnifiedVectorFormat::GetData<T>(state.data);
	const auto choice =
	    NumberText::ChooseIntegers<T>(count, [&](idx_t row) { return values[state.data.sel->get_index(begin + row)]; });
	NumberText::WithIntegers<T>(
	    choice, [&](auto arch) __attribute__((always_inline)) {
		    WriteIntegerColumnLoop<decltype(arch), T>(column, begin, count, cursors);
	    });
}

template <class T>
void SizeDecimalColumn(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes) {
	const auto &state = StateOf(column);
	const auto &data = state.data;
	const auto values = UnifiedVectorFormat::GetData<T>(data);
	const DirectRows direct(data);
	const auto null_size = NumericCast<uint32_t>(state.encoding->null_str.size());
	for (idx_t row = 0; row < count; row++) {
		const auto idx = direct.Index(begin + row);
		sizes[row] =
		    direct.Valid(idx)
		        ? static_cast<uint32_t>(DecimalToString::DecimalLength<T>(values[idx], state.width, state.scale))
		        : null_size;
	}
}

template <class T>
void WriteDecimalColumn(const TextColumn &column, idx_t begin, idx_t count, char **cursors) {
	const auto &state = StateOf(column);
	const auto &data = state.data;
	const auto values = UnifiedVectorFormat::GetData<T>(data);
	const DirectRows direct(data);
	for (idx_t row = 0; row < count; row++) {
		const auto idx = direct.Index(begin + row);
		char *dst = cursors[row];
		if (!direct.Valid(idx)) {
			WriteNull(*state.encoding, dst);
			cursors[row] = dst;
			continue;
		}
		const auto length = DecimalToString::DecimalLength<T>(values[idx], state.width, state.scale);
		DecimalToString::FormatDecimal<T>(values[idx], state.width, state.scale, dst, NumericCast<idx_t>(length));
		cursors[row] = dst + length;
	}
}

void SizeBooleanColumn(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes) {
	const auto &state = StateOf(column);
	const auto &data = state.data;
	const auto values = UnifiedVectorFormat::GetData<bool>(data);
	const DirectRows direct(data);
	const auto null_size = NumericCast<uint32_t>(state.encoding->null_str.size());
	for (idx_t row = 0; row < count; row++) {
		const auto idx = direct.Index(begin + row);
		sizes[row] = direct.Valid(idx) ? (values[idx] ? 4 : 5) : null_size;
	}
}

void WriteBooleanColumn(const TextColumn &column, idx_t begin, idx_t count, char **cursors) {
	const auto &state = StateOf(column);
	const auto &data = state.data;
	const auto values = UnifiedVectorFormat::GetData<bool>(data);
	const DirectRows direct(data);
	const std::string_view null_str = state.encoding->null_str;
	for (idx_t row = 0; row < count; row++) {
		const auto idx = direct.Index(begin + row);
		const std::string_view text = !direct.Valid(idx) ? null_str
		                              : values[idx]                  ? std::string_view("true")
		                                                             : std::string_view("false");
		memcpy(cursors[row], text.data(), text.size());
		cursors[row] += text.size();
	}
}

template <class FUNC>
auto DispatchInteger(PhysicalType type, FUNC &&func) {
	switch (type) {
	case PhysicalType::INT8:
		return func(int8_t());
	case PhysicalType::INT16:
		return func(int16_t());
	case PhysicalType::INT32:
		return func(int32_t());
	case PhysicalType::INT64:
		return func(int64_t());
	case PhysicalType::UINT8:
		return func(uint8_t());
	case PhysicalType::UINT16:
		return func(uint16_t());
	case PhysicalType::UINT32:
		return func(uint32_t());
	case PhysicalType::UINT64:
		return func(uint64_t());
	default:
		throw InternalException("CSV writer: no direct text for physical type %s", TypeIdToString(type));
	}
}

TextColumn BindCsvColumn(CsvColumnState &state, Vector &vector, idx_t count) {
	TextColumn column;
	column.state = &state;
	state.source = &vector;
	const auto &type = vector.GetType();
	if (type.id() == LogicalTypeId::VARCHAR) {
		column.size = SizeStringColumn;
		column.write = WriteStringColumn;
		return column;
	}
	vector.ToUnifiedFormat(count, state.data);
	if (type.id() == LogicalTypeId::BOOLEAN) {
		column.size = SizeBooleanColumn;
		column.write = WriteBooleanColumn;
		return column;
	}
	if (type.id() == LogicalTypeId::DECIMAL) {
		state.width = DecimalType::GetWidth(type);
		state.scale = DecimalType::GetScale(type);
		switch (type.InternalType()) {
		case PhysicalType::INT16:
			column.size = SizeDecimalColumn<int16_t>;
			column.write = WriteDecimalColumn<int16_t>;
			break;
		case PhysicalType::INT32:
			column.size = SizeDecimalColumn<int32_t>;
			column.write = WriteDecimalColumn<int32_t>;
			break;
		default:
			column.size = SizeDecimalColumn<int64_t>;
			column.write = WriteDecimalColumn<int64_t>;
			break;
		}
		return column;
	}
	DispatchInteger(type.InternalType(), [&](auto value) {
		using T = decltype(value);
		column.size = SizeIntegerColumn<T>;
		column.write = WriteIntegerColumn<T>;
	});
	return column;
}

} // namespace

bool CsvWritesDirectly(const LogicalType &type, const CsvSpecials &specials, const string &null_str) {
	std::string_view alphabet;
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		alphabet = "truefals";
		break;
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
		alphabet = "-0123456789";
		break;
	case LogicalTypeId::DECIMAL:
		if (type.InternalType() == PhysicalType::INT128) {
			return false;
		}
		alphabet = "-.0123456789";
		break;
	default:
		return false;
	}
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

void CsvEncodeChunk(const CsvEncoding &encoding, DataChunk &input, MemoryStream &out, bool &written_anything,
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
	shape.delimiter = encoding.delimiter;
	if (encoding.newline_before) {
		shape.before = encoding.newline;
		shape.first_without_before = !written_anything;
	} else {
		shape.after = encoding.newline;
	}
	scratch.rows.Measure(scratch.columns, 0, count, shape);
	idx_t total = 0;
	for (idx_t row = 0; row < count; row++) {
		total += scratch.rows.RowSize(row);
	}
	auto base = char_ptr_cast(out.Alloc(total));
	scratch.rows.Write(scratch.columns, shape, 0, count, base);
	written_anything = true;
}

void CsvEncodeHeader(const CsvEncoding &encoding, const vector<Identifier> &names, MemoryStream &out) {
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
	out.WriteData(const_data_ptr_cast(line.data()), line.size());
}

} // namespace duckdb
