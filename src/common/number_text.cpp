#include "duckdb/common/number_text.hpp"

#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "fmt/compile.h"
#include "fmt/format.h"
#include "simdjson.h"

#include <absl/strings/numbers.h>
#include <bit>
#include <cmath>
#include <charconv>
#include <cstring>
#include <string_view>

namespace duckdb {

ShortestDecimal NumberText::Shortest(double value) {
	const auto decimal = fmt::detail::dragonbox::to_decimal(value);
	return {decimal.significand, decimal.exponent};
}

ShortestDecimal NumberText::Shortest(float value) {
	const auto decimal = fmt::detail::dragonbox::to_decimal(value);
	return {decimal.significand, decimal.exponent};
}

#if defined(__x86_64__)
static const bool HAS_IFMA = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512vl") &&
                             __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512dq") &&
                             __builtin_cpu_supports("avx512ifma");
#endif

bool NumberText::HasIfma() {
#if defined(__x86_64__)
	return HAS_IFMA;
#else
	return false;
#endif
}

char *NumberText::Portable::WriteUnsigned(uint64_t value, char *out) {
	return absl::numbers_internal::FastIntToBuffer(value, out);
}

char *NumberText::WriteUnsigned(uint64_t value, char *out) {
#if defined(__x86_64__)
	if (HAS_IFMA) {
		return Ifma::WriteUnsignedOutOfLine(value, out);
	}
#endif
	return Portable::WriteUnsigned(value, out);
}

char *NumberText::WriteSigned(int64_t value, char *out) {
#if defined(__x86_64__)
	if (HAS_IFMA) {
		return Ifma::WriteSignedOutOfLine(value, out);
	}
#endif
	return Portable::WriteSigned(value, out);
}

char *NumberText::WriteUnsigned(uhugeint_t value, char *out) {
	return absl::numbers_internal::FastIntToBuffer(absl::MakeUint128(value.upper, value.lower), out);
}

char *NumberText::WriteSigned(hugeint_t value, char *out) {
	return absl::numbers_internal::FastIntToBuffer(absl::MakeInt128(value.upper, value.lower), out);
}

template <class T>
char *NumberText::WriteDecimal(T value, uint8_t width, uint8_t scale, char *out) {
	const auto length = DecimalToString::DecimalLength<T>(value, width, scale);
	DecimalToString::FormatDecimal<T>(value, width, scale, out, NumericCast<idx_t>(length));
	return out + length;
}

template char *NumberText::WriteDecimal<int16_t>(int16_t value, uint8_t width, uint8_t scale, char *out);
template char *NumberText::WriteDecimal<int32_t>(int32_t value, uint8_t width, uint8_t scale, char *out);
template char *NumberText::WriteDecimal<int64_t>(int64_t value, uint8_t width, uint8_t scale, char *out);
template char *NumberText::WriteDecimal<hugeint_t>(hugeint_t value, uint8_t width, uint8_t scale, char *out);

namespace {

char *WriteExponent(char *out, int exponent) {
	*out++ = exponent < 0 ? '-' : '+';
	exponent = exponent < 0 ? -exponent : exponent;
	if (exponent >= 100) {
		*out++ = static_cast<char>('0' + exponent / 100);
		exponent %= 100;
	}
	*out++ = static_cast<char>('0' + exponent / 10);
	*out++ = static_cast<char>('0' + exponent % 10);
	return out;
}

template <class T>
char *WritePostgresFloat(T value, char *out) {
	constexpr T FIXED_MIN = static_cast<T>(1e-4);
	constexpr T FIXED_LIMIT = std::is_same<T, float>::value ? static_cast<T>(1e6) : static_cast<T>(1e15);
	if (std::isnan(value)) {
		memcpy(out, "NaN", 3);
		return out + 3;
	}
	if (std::signbit(value)) {
		value = -value;
		*out++ = '-';
	}
	if (std::isinf(value)) {
		memcpy(out, "Infinity", 8);
		return out + 8;
	}
	if (value < FIXED_LIMIT) {
		const auto integer = static_cast<uint64_t>(value);
		if (value == static_cast<T>(integer)) {
			return NumberText::WriteUnsigned(integer, out);
		}
	}
	const auto decimal = NumberText::Shortest(value);
	char digits[NumberText::SLACK];
	const auto length = static_cast<int>(NumberText::WriteUnsigned(decimal.significand, digits) - digits);
	const int point = decimal.exponent + length;
	if (value >= FIXED_MIN && value < FIXED_LIMIT) {
		if (point <= 0) {
			*out++ = '0';
			*out++ = '.';
			memset(out, '0', static_cast<size_t>(-point));
			out += -point;
			memcpy(out, digits, static_cast<size_t>(length));
			return out + length;
		}
		memcpy(out, digits, static_cast<size_t>(point));
		out[point] = '.';
		memcpy(out + point + 1, digits + point, static_cast<size_t>(length - point));
		return out + length + 1;
	}
	*out++ = digits[0];
	if (length > 1) {
		*out++ = '.';
		memcpy(out, digits + 1, static_cast<size_t>(length - 1));
		out += length - 1;
	}
	*out++ = 'e';
	return WriteExponent(out, point - 1);
}

template <class T>
char *WriteDuckDBFloat(T value, char *out) {
	return fmt::format_to(out, FMT_COMPILE("{}"), value);
}

char *WriteJsonFloat(double value, char *out) {
	if (std::isnan(value)) {
		memcpy(out, "NaN", 3);
		return out + 3;
	}
	if (std::isinf(value)) {
		const std::string_view text = value < 0 ? "-Infinity" : "Infinity";
		memcpy(out, text.data(), text.size());
		return out + text.size();
	}
	if (std::signbit(value)) {
		*out++ = '-';
		value = -value;
	}
	if (value == 0) {
		memcpy(out, "0.0", 3);
		return out + 3;
	}
	if (value >= 1e-4 && value < 1e15) {
		return simdjson::internal::to_chars(out, out + simdjson::internal::to_chars_buffer_size, value);
	}
	char text[simdjson::internal::to_chars_buffer_size];
	const char *end = simdjson::internal::to_chars(text, text + sizeof(text), value);
	char digits[24];
	idx_t digit_count = 0;
	int before_point = -1;
	const char *pos = text;
	for (; pos < end && *pos != 'e'; pos++) {
		if (*pos == '.') {
			before_point = static_cast<int>(digit_count);
		} else {
			digits[digit_count++] = *pos;
		}
	}
	if (before_point < 0) {
		before_point = static_cast<int>(digit_count);
	}
	int exponent = 0;
	if (pos < end) {
		pos++;
		const bool negative_exponent = *pos == '-';
		pos += *pos == '-' || *pos == '+';
		for (; pos < end; pos++) {
			exponent = exponent * 10 + (*pos - '0');
		}
		exponent = negative_exponent ? -exponent : exponent;
	}
	const char *significant = digits;
	const int dot = before_point + exponent;
	if (-6 < dot && dot <= 21) {
		if (dot > 0) {
			const auto whole = static_cast<idx_t>(dot);
			if (digit_count <= whole) {
				memcpy(out, significant, digit_count);
				out += digit_count;
				memset(out, '0', whole - digit_count);
				out += whole - digit_count;
				memcpy(out, ".0", 2);
				return out + 2;
			}
			memcpy(out, significant, whole);
			out += whole;
			*out++ = '.';
			memcpy(out, significant + whole, digit_count - whole);
			return out + (digit_count - whole);
		}
		memcpy(out, "0.", 2);
		out += 2;
		memset(out, '0', static_cast<idx_t>(-dot));
		out += -dot;
		memcpy(out, significant, digit_count);
		return out + digit_count;
	}
	*out++ = significant[0];
	if (digit_count > 1) {
		*out++ = '.';
		memcpy(out, significant + 1, digit_count - 1);
		out += digit_count - 1;
	}
	*out++ = 'e';
	return std::to_chars(out, out + 8, dot - 1).ptr;
}

} // namespace

template <>
char *NumberText::WriteFloat<NumberText::Postgres, double>(double value, char *out) {
	return WritePostgresFloat(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::Postgres, float>(float value, char *out) {
	return WritePostgresFloat(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::DuckDB, double>(double value, char *out) {
	return WriteDuckDBFloat(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::DuckDB, float>(float value, char *out) {
	return WriteDuckDBFloat(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::Json, double>(double value, char *out) {
	return WriteJsonFloat(value, out);
}

#if defined(__x86_64__)
DUCKDB_IFMA_TARGET char *NumberText::Ifma::WriteUnsignedOutOfLine(uint64_t value, char *out) {
	return WriteUnsigned(value, out);
}

DUCKDB_IFMA_TARGET char *NumberText::Ifma::WriteSignedOutOfLine(int64_t value, char *out) {
	return WriteSigned(value, out);
}
#endif

} // namespace duckdb
