#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/bswap.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/function/built_in_functions.hpp"
#include "duckdb/function/encoding_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"

#include "simdutf.h"

namespace duckdb {

namespace {

constexpr idx_t BLOCK_BYTES = 4096;

//! Every byte is a latin-1 character, 0x80-0x9F are the C1 controls U+0080-U+009F
struct Latin1Text {
	using UNIT = char;
	static constexpr idx_t UTF8_PER_UNIT = 2;
	static constexpr idx_t CHARACTER_BYTES = 1;
	static constexpr bool SWAP = false;
	static constexpr const char *FAMILY = "latin-1";

	static bool StartsPair(const char *) {
		return false;
	}
	static idx_t ToUtf8(const char *input, idx_t count, char *output) {
		return simdutf::convert_latin1_to_utf8(input, count, output);
	}
	static idx_t ValidUnits(const char *, idx_t count) {
		return count;
	}
	static simdutf::result FromUtf8(const char *input, idx_t size, char *output) {
		return simdutf::convert_utf8_to_latin1_with_errors(input, size, output);
	}
};

template <std::endian ENDIAN>
struct Utf16Text {
	using UNIT = char16_t;
	static constexpr idx_t UTF8_PER_UNIT = 3;
	static constexpr idx_t CHARACTER_BYTES = 4;
	static constexpr bool SWAP = false;
	static constexpr const char *FAMILY = "utf-16";

	static bool StartsPair(const char *unit) {
		return (static_cast<uint8_t>(unit[ENDIAN == std::endian::big ? 0 : 1]) & 0xFC) == 0xD8;
	}
	static idx_t ToUtf8(const char16_t *input, idx_t count, char *output) {
		if constexpr (ENDIAN == std::endian::big) {
			return simdutf::convert_utf16be_to_utf8(input, count, output);
		} else {
			return simdutf::convert_utf16le_to_utf8(input, count, output);
		}
	}
	static idx_t ValidUnits(const char16_t *input, idx_t count) {
		if constexpr (ENDIAN == std::endian::big) {
			return simdutf::validate_utf16be_with_errors(input, count).count;
		} else {
			return simdutf::validate_utf16le_with_errors(input, count).count;
		}
	}
	static simdutf::result FromUtf8(const char *input, idx_t size, char16_t *output) {
		if constexpr (ENDIAN == std::endian::big) {
			return simdutf::convert_utf8_to_utf16be_with_errors(input, size, output);
		} else {
			return simdutf::convert_utf8_to_utf16le_with_errors(input, size, output);
		}
	}
};

template <std::endian ENDIAN>
struct Utf32Text {
	using UNIT = char32_t;
	static constexpr idx_t UTF8_PER_UNIT = 4;
	static constexpr idx_t CHARACTER_BYTES = 4;
	static constexpr bool SWAP = ENDIAN != std::endian::native;
	static constexpr const char *FAMILY = "utf-32";

	static bool StartsPair(const char *) {
		return false;
	}
	static idx_t ToUtf8(const char32_t *input, idx_t count, char *output) {
		return simdutf::convert_utf32_to_utf8(input, count, output);
	}
	static idx_t ValidUnits(const char32_t *input, idx_t count) {
		return simdutf::validate_utf32_with_errors(input, count).count;
	}
	static simdutf::result FromUtf8(const char *input, idx_t size, char32_t *output) {
		return simdutf::convert_utf8_to_utf32_with_errors(input, size, output);
	}
};

template <typename OP>
auto VisitEncoding(TextEncoding encoding, OP &&op) {
	switch (encoding) {
	case TextEncoding::LATIN1:
		return op.template operator()<Latin1Text>();
	case TextEncoding::UTF16_LE:
		return op.template operator()<Utf16Text<std::endian::little>>();
	case TextEncoding::UTF16_BE:
		return op.template operator()<Utf16Text<std::endian::big>>();
	case TextEncoding::UTF32_LE:
		return op.template operator()<Utf32Text<std::endian::little>>();
	case TextEncoding::UTF32_BE:
		return op.template operator()<Utf32Text<std::endian::big>>();
	}
	throw InternalException("Unsupported text encoding");
}

template <typename TEXT>
bool IsAligned(const char *data) {
	return reinterpret_cast<uintptr_t>(data) % alignof(typename TEXT::UNIT) == 0;
}

template <typename TEXT>
void SwapUnits(typename TEXT::UNIT *units, idx_t count) {
	if constexpr (TEXT::SWAP) {
		for (idx_t i = 0; i < count; i++) {
			units[i] = BSwap(units[i]);
		}
	}
}

template <typename TEXT>
const typename TEXT::UNIT *CopyUnits(const char *input, idx_t count, typename TEXT::UNIT *units) {
	memcpy(units, input, count * sizeof(typename TEXT::UNIT));
	SwapUnits<TEXT>(units, count);
	return units;
}

template <typename TEXT>
Utf8DecodeResult DecodeUnits(const char *input, idx_t size, char *output, idx_t capacity) {
	using UNIT = typename TEXT::UNIT;
	const idx_t units = size / sizeof(UNIT);
	const bool direct = !TEXT::SWAP && IsAligned<TEXT>(input);
	UNIT block[BLOCK_BYTES / sizeof(UNIT)];
	idx_t read = 0;
	idx_t written = 0;
	while (true) {
		auto count = MinValue<idx_t>(units - read, (capacity - written) / TEXT::UTF8_PER_UNIT);
		if (!direct) {
			count = MinValue<idx_t>(count, BLOCK_BYTES / sizeof(UNIT));
		}
		if (count != 0 && TEXT::StartsPair(input + (read + count - 1) * sizeof(UNIT))) {
			count--;
		}
		if (count == 0) {
			break;
		}
		const auto batch = direct ? reinterpret_cast<const UNIT *>(input) + read
		                          : CopyUnits<TEXT>(input + read * sizeof(UNIT), count, block);
		const auto converted = TEXT::ToUtf8(batch, count, output + written);
		if (converted == 0) {
			const auto valid = TEXT::ValidUnits(batch, count);
			written += TEXT::ToUtf8(batch, valid, output + written);
			return {(read + valid) * sizeof(UNIT), written, Utf8DecodeStatus::INVALID};
		}
		read += count;
		written += converted;
	}
	while (read < units) {
		const auto sequence = input + read * sizeof(UNIT);
		const idx_t length = TEXT::StartsPair(sequence) ? 2 : 1;
		if (read + length > units) {
			break;
		}
		if (written == capacity) {
			return {read * sizeof(UNIT), written, Utf8DecodeStatus::FULL};
		}
		UNIT copy[2];
		char utf8[4];
		const auto converted = TEXT::ToUtf8(CopyUnits<TEXT>(sequence, length, copy), length, utf8);
		if (converted == 0) {
			return {read * sizeof(UNIT), written, Utf8DecodeStatus::INVALID};
		}
		if (converted > capacity - written) {
			return {read * sizeof(UNIT), written, Utf8DecodeStatus::FULL};
		}
		memcpy(output + written, utf8, converted);
		read += length;
		written += converted;
	}
	const auto status = read * sizeof(UNIT) == size ? Utf8DecodeStatus::DONE : Utf8DecodeStatus::INCOMPLETE;
	return {read * sizeof(UNIT), written, status};
}

template <typename TEXT>
Utf8EncodeResult EncodeUnits(const char *input, idx_t size, char *output) {
	using UNIT = typename TEXT::UNIT;
	const bool direct = IsAligned<TEXT>(output);
	UNIT block[BLOCK_BYTES / sizeof(UNIT)];
	idx_t read = 0;
	idx_t written = 0;
	while (read < size) {
		idx_t count = size - read;
		if (!direct && count > BLOCK_BYTES / sizeof(UNIT)) {
			count = simdutf::trim_partial_utf8(input + read, BLOCK_BYTES / sizeof(UNIT));
		}
		const auto units = direct ? reinterpret_cast<UNIT *>(output) : block;
		const auto result = TEXT::FromUtf8(input + read, count, units);
		if (result.is_err()) {
			return {read + result.count, written};
		}
		SwapUnits<TEXT>(units, result.count);
		if (!direct) {
			memcpy(output + written, block, result.count * sizeof(UNIT));
		}
		read += count;
		written += result.count * sizeof(UNIT);
	}
	return {read, written};
}

struct BuiltinEncoding {
	std::string_view name;
	TextEncoding encoding;
};

constexpr BuiltinEncoding BUILTIN_ENCODINGS[] = {
    {"latin-1", TextEncoding::LATIN1},    {"utf-16le", TextEncoding::UTF16_LE}, {"utf-16be", TextEncoding::UTF16_BE},
    {"utf-32le", TextEncoding::UTF32_LE}, {"utf-32be", TextEncoding::UTF32_BE},
};

constexpr std::string_view UTF16_BE_MARK("\xFE\xFF", 2);
constexpr std::string_view UTF16_LE_MARK("\xFF\xFE", 2);
constexpr std::string_view UTF32_BE_MARK("\x00\x00\xFE\xFF", 4);
constexpr std::string_view UTF32_LE_MARK("\xFF\xFE\x00\x00", 4);

idx_t CharacterBytes(TextEncoding encoding) {
	return VisitEncoding(encoding, []<typename TEXT>() { return TEXT::CHARACTER_BYTES; });
}

idx_t Utf8PerByte(TextEncoding encoding) {
	return VisitEncoding(encoding, []<typename TEXT>() {
		constexpr idx_t UNIT_BYTES = sizeof(typename TEXT::UNIT);
		return (TEXT::UTF8_PER_UNIT + UNIT_BYTES - 1) / UNIT_BYTES;
	});
}

void DecodeText(TextEncoding encoding, std::string_view input, bool is_last, char *output, idx_t &consumed,
                idx_t &written) {
	const auto result =
	    DecodeToUtf8(encoding, input.data(), input.size(), output, input.size() * Utf8PerByte(encoding));
	if (result.status == Utf8DecodeStatus::INVALID || (is_last && result.status != Utf8DecodeStatus::DONE)) {
		ThrowInvalidEncoding(encoding, result.status);
	}
	consumed = result.read;
	written = result.written;
}

// Wrap the codecs in lambdas, a std::function holding a function pointer exports its typeinfo
encode_t EncodeFunction(TextEncoding encoding) {
	return [encoding](const char *input, idx_t input_size, char *output, idx_t &written) {
		const auto result = EncodeFromUtf8(encoding, input, input_size, output);
		if (result.read != input_size) {
			const auto family = VisitEncoding(encoding, []<typename TEXT>() { return TEXT::FAMILY; });
			throw ConversionException("Could not encode the character at byte %llu in %s", result.read, family);
		}
		written = result.written;
	};
}

ScalarFunctionSet CreateEncoding(const string &name, TextEncoding encoding) {
	decode_t decode = [encoding](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                             idx_t &written) {
		DecodeText(encoding, std::string_view(input, input_size), is_last, output, consumed, written);
	};
	return EncodingFunction::Create(name, std::move(decode), EncodeFunction(encoding), CharacterBytes(encoding),
	                                Utf8PerByte(encoding));
}

//! A byte order mark picks the byte order and is dropped, without one the text is little-endian
ScalarFunctionSet CreateMarkedEncoding(const string &name, TextEncoding little, std::string_view little_mark,
                                       TextEncoding big, std::string_view big_mark) {
	decode_t decode = [=](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                      idx_t &written) {
		const std::string_view text(input, input_size);
		const bool is_big = text.starts_with(big_mark);
		const idx_t mark = is_big || text.starts_with(little_mark) ? big_mark.size() : 0;
		DecodeText(is_big ? big : little, text.substr(mark), is_last, output, consumed, written);
		consumed += mark;
	};
	auto set = EncodingFunction::Create(name, std::move(decode), EncodeFunction(little), CharacterBytes(little),
	                                    Utf8PerByte(little));
	// A stream is decoded with a fixed byte order, picked by the byte order mark at its start
	const auto mark = [](std::string_view bytes, const string &encoding) {
		return Value::STRUCT({{"mark", Value::BLOB_RAW(bytes)}, {"encoding", Value(encoding)}});
	};
	const auto marks =
	    Value::LIST({mark(big_mark, name + "be"), mark(little_mark, name + "le"), mark("", name + "le")});
	set.ApplyToFunctions([&](ScalarFunction &function) {
		function.GetProperties().SetProperty(EncodingFunction::BYTE_ORDER_MARKS_PROPERTY, marks);
	});
	return set;
}

} // namespace

std::optional<TextEncoding> FindTextEncoding(std::string_view name) {
	for (auto &entry : BUILTIN_ENCODINGS) {
		if (entry.name == name) {
			return entry.encoding;
		}
	}
	return std::nullopt;
}

Utf8DecodeResult DecodeToUtf8(TextEncoding encoding, const char *input, idx_t size, char *output, idx_t capacity) {
	return VisitEncoding(encoding, [&]<typename TEXT>() { return DecodeUnits<TEXT>(input, size, output, capacity); });
}

Utf8EncodeResult EncodeFromUtf8(TextEncoding encoding, const char *input, idx_t size, char *output) {
	return VisitEncoding(encoding, [&]<typename TEXT>() { return EncodeUnits<TEXT>(input, size, output); });
}

void ThrowInvalidEncoding(TextEncoding encoding, Utf8DecodeStatus status) {
	const bool utf32 = encoding == TextEncoding::UTF32_LE || encoding == TextEncoding::UTF32_BE;
	const char *reason = status != Utf8DecodeStatus::INVALID ? "incomplete character at the end of the input"
	                     : utf32                             ? "invalid UTF-32 code point"
	                                                         : "invalid UTF-16 code unit";
	throw InvalidInputException(unordered_map<string, string> {{"encoding_error", reason}},
	                            utf32 ? "Input is not valid UTF-32" : "Input is not valid UTF-16");
}

void BuiltinFunctions::RegisterEncodingFunctions() {
	CreateSchemaInfo schema;
	schema.SetQualifiedName(QualifiedName({Identifier(EncodingFunction::SCHEMA)}, Identifier()));
	schema.internal = true;
	schema.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
	catalog.CreateSchema(transaction, schema);

	vector<ScalarFunctionSet> sets;
	for (auto &entry : BUILTIN_ENCODINGS) {
		sets.push_back(CreateEncoding(string(entry.name), entry.encoding));
	}
	sets.push_back(
	    CreateMarkedEncoding("utf-16", TextEncoding::UTF16_LE, UTF16_LE_MARK, TextEncoding::UTF16_BE, UTF16_BE_MARK));
	sets.push_back(
	    CreateMarkedEncoding("utf-32", TextEncoding::UTF32_LE, UTF32_LE_MARK, TextEncoding::UTF32_BE, UTF32_BE_MARK));
	for (auto &set : sets) {
		CreateScalarFunctionInfo info(set);
		EncodingFunction::SetSchema(info);
		info.internal = true;
		catalog.CreateFunction(transaction, info);
	}
}

} // namespace duckdb
