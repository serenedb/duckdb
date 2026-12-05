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

constexpr idx_t STAGING_UNITS = 1024;

template <class UNIT>
bool IsAligned(const char *data) {
	return reinterpret_cast<uintptr_t>(data) % alignof(UNIT) == 0;
}

constexpr bool IsNativeOrder(bool big_endian_order) {
	return big_endian_order == (std::endian::native == std::endian::big);
}

[[noreturn]] void ThrowEncodeError(idx_t pos, const char *encoding) {
	throw ConversionException("Could not encode the character at byte %llu in %s", pos, encoding);
}

//! Every byte is a latin-1 character, 0x80-0x9F are the C1 controls U+0080-U+009F
void DecodeLatin1ToUTF8(const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
                        idx_t &written) {
	written = simdutf::convert_latin1_to_utf8(input, input_size, output);
	consumed = input_size;
}

void EncodeUTF8ToLatin1(const char *input, idx_t input_size, char *output, idx_t &written) {
	const auto result = simdutf::convert_utf8_to_latin1_with_errors(input, input_size, output);
	if (result.is_err()) {
		ThrowEncodeError(result.count, "latin-1");
	}
	written = result.count;
}

template <bool BIG_ENDIAN_ORDER>
uint16_t LoadUTF16(const char *input, idx_t pos) {
	const auto first = static_cast<unsigned char>(input[pos]);
	const auto second = static_cast<unsigned char>(input[pos + 1]);
	return BIG_ENDIAN_ORDER ? static_cast<uint16_t>((first << 8) | second)
	                        : static_cast<uint16_t>(first | (second << 8));
}

bool IsHighSurrogate(uint16_t unit) {
	return unit >= 0xD800 && unit <= 0xDBFF;
}

template <bool BIG_ENDIAN_ORDER>
simdutf::result ConvertUTF8ToUTF16(const char *input, idx_t input_size, char16_t *output) {
	return BIG_ENDIAN_ORDER ? simdutf::convert_utf8_to_utf16be_with_errors(input, input_size, output)
	                        : simdutf::convert_utf8_to_utf16le_with_errors(input, input_size, output);
}

template <bool BIG_ENDIAN_ORDER>
simdutf::result ConvertUTF8ToUTF32(const char *input, idx_t input_size, char32_t *output) {
	const auto result = simdutf::convert_utf8_to_utf32_with_errors(input, input_size, output);
	if (!IsNativeOrder(BIG_ENDIAN_ORDER) && result.is_ok()) {
		for (idx_t i = 0; i < result.count; i++) {
			output[i] = BSwap(output[i]);
		}
	}
	return result;
}

template <class UNIT, simdutf::result (*CONVERT)(const char *, idx_t, UNIT *)>
void EncodeUTF8ToUnits(const char *input, idx_t input_size, char *output, idx_t &written, const char *encoding) {
	if (IsAligned<UNIT>(output)) {
		const auto result = CONVERT(input, input_size, reinterpret_cast<UNIT *>(output));
		if (result.is_err()) {
			ThrowEncodeError(result.count, encoding);
		}
		written = result.count * sizeof(UNIT);
		return;
	}
	UNIT staging[STAGING_UNITS];
	written = 0;
	for (idx_t pos = 0; pos < input_size;) {
		idx_t end = MinValue<idx_t>(input_size, pos + STAGING_UNITS);
		while (end < input_size && end > pos && (static_cast<unsigned char>(input[end]) & 0xC0) == 0x80) {
			end--;
		}
		if (end == pos) {
			end = MinValue<idx_t>(input_size, pos + STAGING_UNITS);
		}
		const auto result = CONVERT(input + pos, end - pos, staging);
		if (result.is_err()) {
			ThrowEncodeError(pos + result.count, encoding);
		}
		memcpy(output + written, staging, result.count * sizeof(UNIT));
		written += result.count * sizeof(UNIT);
		pos = end;
	}
}

template <bool BIG_ENDIAN_ORDER>
void EncodeUTF8ToUTF16(const char *input, idx_t input_size, char *output, idx_t &written) {
	EncodeUTF8ToUnits<char16_t, ConvertUTF8ToUTF16<BIG_ENDIAN_ORDER>>(input, input_size, output, written, "utf-16");
}

template <bool BIG_ENDIAN_ORDER>
void EncodeUTF8ToUTF32(const char *input, idx_t input_size, char *output, idx_t &written) {
	EncodeUTF8ToUnits<char32_t, ConvertUTF8ToUTF32<BIG_ENDIAN_ORDER>>(input, input_size, output, written, "utf-32");
}

template <bool BIG_ENDIAN_ORDER>
idx_t ConvertUTF16ToUTF8(const char16_t *units, idx_t count, char *output) {
	const auto result = BIG_ENDIAN_ORDER ? simdutf::convert_utf16be_to_utf8_with_errors(units, count, output)
	                                     : simdutf::convert_utf16le_to_utf8_with_errors(units, count, output);
	if (result.is_err()) {
		throw InvalidInputException("Input is not valid UTF-16");
	}
	return result.count;
}

template <bool BIG_ENDIAN_ORDER>
void DecodeUTF16ToUTF8(const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
                       idx_t &written) {
	idx_t units = input_size / 2;
	// the low surrogate of a trailing high surrogate follows in the next buffer
	const bool split_pair = units > 0 && IsHighSurrogate(LoadUTF16<BIG_ENDIAN_ORDER>(input, (units - 1) * 2));
	if (is_last && (split_pair || input_size % 2 != 0)) {
		throw InvalidInputException("Input is not valid UTF-16");
	}
	units -= split_pair;
	if (IsAligned<char16_t>(input)) {
		written = ConvertUTF16ToUTF8<BIG_ENDIAN_ORDER>(reinterpret_cast<const char16_t *>(input), units, output);
	} else {
		char16_t staging[STAGING_UNITS];
		written = 0;
		for (idx_t pos = 0; pos < units;) {
			idx_t count = MinValue<idx_t>(units - pos, STAGING_UNITS);
			if (pos + count < units && IsHighSurrogate(LoadUTF16<BIG_ENDIAN_ORDER>(input, (pos + count - 1) * 2))) {
				count--;
			}
			memcpy(staging, input + pos * 2, count * 2);
			written += ConvertUTF16ToUTF8<BIG_ENDIAN_ORDER>(staging, count, output + written);
			pos += count;
		}
	}
	consumed = units * 2;
}

void DecodeUTF16WithBOMToUTF8(const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
                              idx_t &written) {
	// A byte order mark picks the byte order and is dropped, without one utf-16 is little-endian
	const uint16_t mark = input_size >= 2 ? LoadUTF16<true>(input, 0) : 0;
	if (mark == 0xFEFF) {
		DecodeUTF16ToUTF8<true>(input + 2, input_size - 2, is_last, output, consumed, written);
	} else if (mark == 0xFFFE) {
		DecodeUTF16ToUTF8<false>(input + 2, input_size - 2, is_last, output, consumed, written);
	} else {
		DecodeUTF16ToUTF8<false>(input, input_size, is_last, output, consumed, written);
		return;
	}
	consumed += 2;
}

idx_t ConvertUTF32ToUTF8(const char32_t *units, idx_t count, char *output) {
	const auto result = simdutf::convert_utf32_to_utf8_with_errors(units, count, output);
	if (result.is_err()) {
		throw InvalidInputException("Input is not valid UTF-32");
	}
	return result.count;
}

template <bool BIG_ENDIAN_ORDER>
void DecodeUTF32ToUTF8(const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
                       idx_t &written) {
	if (is_last && input_size % 4 != 0) {
		throw InvalidInputException("Input is not valid UTF-32");
	}
	const idx_t units = input_size / 4;
	if (IsNativeOrder(BIG_ENDIAN_ORDER) && IsAligned<char32_t>(input)) {
		written = ConvertUTF32ToUTF8(reinterpret_cast<const char32_t *>(input), units, output);
	} else {
		char32_t staging[STAGING_UNITS];
		written = 0;
		for (idx_t pos = 0; pos < units;) {
			const idx_t count = MinValue<idx_t>(units - pos, STAGING_UNITS);
			memcpy(staging, input + pos * 4, count * 4);
			if (!IsNativeOrder(BIG_ENDIAN_ORDER)) {
				for (idx_t i = 0; i < count; i++) {
					staging[i] = BSwap(staging[i]);
				}
			}
			written += ConvertUTF32ToUTF8(staging, count, output + written);
			pos += count;
		}
	}
	consumed = units * 4;
}

void DecodeUTF32WithBOMToUTF8(const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
                              idx_t &written) {
	// A byte order mark picks the byte order and is dropped, without one utf-32 is little-endian
	uint32_t mark = 0;
	if (input_size >= 4) {
		memcpy(&mark, input, sizeof(mark));
		mark = BSwapIfLE(mark);
	}
	if (mark == 0x0000FEFF) {
		DecodeUTF32ToUTF8<true>(input + 4, input_size - 4, is_last, output, consumed, written);
	} else if (mark == 0xFFFE0000) {
		DecodeUTF32ToUTF8<false>(input + 4, input_size - 4, is_last, output, consumed, written);
	} else {
		DecodeUTF32ToUTF8<false>(input, input_size, is_last, output, consumed, written);
		return;
	}
	consumed += 4;
}

Value ByteOrderMark(const string &mark, const string &encoding) {
	return Value::STRUCT({{"mark", Value::BLOB_RAW(mark)}, {"encoding", Value(encoding)}});
}

} // namespace

void BuiltinFunctions::RegisterEncodingFunctions() {
	CreateSchemaInfo schema;
	schema.SetQualifiedName(QualifiedName({Identifier(EncodingFunction::SCHEMA)}, Identifier()));
	schema.internal = true;
	schema.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
	catalog.CreateSchema(transaction, schema);

	// Wrap the codecs in lambdas, a std::function holding a function pointer exports its typeinfo
	decode_t latin1_decode = [](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                            idx_t &written) {
		DecodeLatin1ToUTF8(input, input_size, is_last, output, consumed, written);
	};
	encode_t latin1_encode = [](const char *input, idx_t input_size, char *output, idx_t &written) {
		EncodeUTF8ToLatin1(input, input_size, output, written);
	};
	decode_t utf16_decode = [](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                           idx_t &written) {
		DecodeUTF16WithBOMToUTF8(input, input_size, is_last, output, consumed, written);
	};
	decode_t utf16_le_decode = [](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                              idx_t &written) {
		DecodeUTF16ToUTF8<false>(input, input_size, is_last, output, consumed, written);
	};
	encode_t utf16_le_encode = [](const char *input, idx_t input_size, char *output, idx_t &written) {
		EncodeUTF8ToUTF16<false>(input, input_size, output, written);
	};
	decode_t utf16_be_decode = [](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                              idx_t &written) {
		DecodeUTF16ToUTF8<true>(input, input_size, is_last, output, consumed, written);
	};
	encode_t utf16_be_encode = [](const char *input, idx_t input_size, char *output, idx_t &written) {
		EncodeUTF8ToUTF16<true>(input, input_size, output, written);
	};
	decode_t utf32_decode = [](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                           idx_t &written) {
		DecodeUTF32WithBOMToUTF8(input, input_size, is_last, output, consumed, written);
	};
	decode_t utf32_le_decode = [](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                              idx_t &written) {
		DecodeUTF32ToUTF8<false>(input, input_size, is_last, output, consumed, written);
	};
	encode_t utf32_le_encode = [](const char *input, idx_t input_size, char *output, idx_t &written) {
		EncodeUTF8ToUTF32<false>(input, input_size, output, written);
	};
	decode_t utf32_be_decode = [](const char *input, idx_t input_size, bool is_last, char *output, idx_t &consumed,
	                              idx_t &written) {
		DecodeUTF32ToUTF8<true>(input, input_size, is_last, output, consumed, written);
	};
	encode_t utf32_be_encode = [](const char *input, idx_t input_size, char *output, idx_t &written) {
		EncodeUTF8ToUTF32<true>(input, input_size, output, written);
	};
	// A stream is decoded with a fixed byte order, picked by the byte order mark at its start
	auto utf16 = EncodingFunction::Create("utf-16", utf16_decode, utf16_le_encode, 4, 2);
	auto utf16_marks = Value::LIST({ByteOrderMark("\xFE\xFF", "utf-16be"), ByteOrderMark("", "utf-16le")});
	utf16.ApplyToFunctions([&](ScalarFunction &function) {
		function.GetProperties().SetProperty(EncodingFunction::BYTE_ORDER_MARKS_PROPERTY, utf16_marks);
	});
	auto utf32 = EncodingFunction::Create("utf-32", utf32_decode, utf32_le_encode, 4, 1);
	auto utf32_marks =
	    Value::LIST({ByteOrderMark(string("\x00\x00\xFE\xFF", 4), "utf-32be"), ByteOrderMark("", "utf-32le")});
	utf32.ApplyToFunctions([&](ScalarFunction &function) {
		function.GetProperties().SetProperty(EncodingFunction::BYTE_ORDER_MARKS_PROPERTY, utf32_marks);
	});
	for (auto &set : {EncodingFunction::Create("latin-1", latin1_decode, latin1_encode, 1, 2), utf16,
	                  EncodingFunction::Create("utf-16le", utf16_le_decode, utf16_le_encode, 4, 2),
	                  EncodingFunction::Create("utf-16be", utf16_be_decode, utf16_be_encode, 4, 2), utf32,
	                  EncodingFunction::Create("utf-32le", utf32_le_decode, utf32_le_encode, 4, 1),
	                  EncodingFunction::Create("utf-32be", utf32_be_decode, utf32_be_encode, 4, 1)}) {
		CreateScalarFunctionInfo info(set);
		EncodingFunction::SetSchema(info);
		info.internal = true;
		catalog.CreateFunction(transaction, info);
	}
}

} // namespace duckdb
