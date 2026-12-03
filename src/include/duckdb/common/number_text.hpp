//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/number_text.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/uhugeint.hpp"

#include <bit>
#include <cstring>

#if defined(__x86_64__)
#include <immintrin.h>
#define DUCKDB_IFMA_TARGET __attribute__((target("avx512f,avx512vl,avx512bw,avx512dq,avx512ifma")))
#endif

namespace duckdb {

namespace number_text_digits {

struct DigitCountByLeadingZeros {
	uint8_t digits[65];
	uint64_t largest[65];
};

constexpr DigitCountByLeadingZeros MakeDigitCountByLeadingZeros() {
	DigitCountByLeadingZeros result {};
	for (int zeros = 0; zeros <= 64; zeros++) {
		const uint64_t smallest = zeros == 64 ? 0 : uint64_t(1) << (63 - zeros);
		uint8_t digits = 1;
		uint64_t power = 10;
		while (digits < 20 && power <= smallest) {
			digits++;
			power *= 10;
		}
		result.digits[zeros] = digits;
		result.largest[zeros] = digits == 20 ? UINT64_MAX : power - 1;
	}
	return result;
}

constexpr DigitCountByLeadingZeros DIGIT_COUNT = MakeDigitCountByLeadingZeros();

inline uint32_t DigitCount(uint64_t value) {
	const auto zeros = std::countl_zero(value);
	return DIGIT_COUNT.digits[zeros] + static_cast<uint32_t>(value > DIGIT_COUNT.largest[zeros]);
}

} // namespace number_text_digits

#if defined(__x86_64__)
namespace number_text_ifma {

using number_text_digits::DigitCount;

static constexpr uint64_t FRACTION_ONE = uint64_t(1) << 52;

DUCKDB_IFMA_TARGET inline __m512i EightDigits(uint64_t value) {
	const __m512i scale = _mm512_setr_epi64(FRACTION_ONE / 100000000, FRACTION_ONE / 10000000, FRACTION_ONE / 1000000,
	                                        FRACTION_ONE / 100000, FRACTION_ONE / 10000, FRACTION_ONE / 1000,
	                                        FRACTION_ONE / 100, FRACTION_ONE / 10);
	const __m512i fraction = _mm512_madd52lo_epu64(scale, _mm512_set1_epi64(static_cast<int64_t>(value)), scale);
	return _mm512_madd52hi_epu64(_mm512_set1_epi64('0'), fraction, _mm512_set1_epi64(10));
}

DUCKDB_IFMA_TARGET inline __m128i SixteenDigits(uint64_t value) {
	return _mm_unpacklo_epi64(_mm512_cvtepi64_epi8(EightDigits(value / 100000000)),
	                          _mm512_cvtepi64_epi8(EightDigits(value % 100000000)));
}

DUCKDB_IFMA_TARGET inline char *StoreUpToEight(char *out, uint64_t value) {
	const uint32_t count = DigitCount(value);
	_mm_mask_storeu_epi8(out + count - 8, static_cast<__mmask16>((0xFF00u >> count) & 0xFFu),
	                     _mm512_cvtepi64_epi8(EightDigits(value)));
	return out + count;
}

} // namespace number_text_ifma
#endif

struct ShortestDecimal {
	uint64_t significand;
	int32_t exponent;
};

struct NumberText {
	static constexpr idx_t SLACK = 64;
	static constexpr char TWO_DIGITS[] =
	    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
	    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
	    "8081828384858687888990919293949596979899";

	struct Postgres {};
	struct DuckDB {};
	struct Json {};

	static bool HasIfma();

	static inline uint32_t Digits(uint64_t value) {
		return number_text_digits::DigitCount(value);
	}

	struct Portable {
		static char *WriteUnsigned(uint64_t value, char *out);
		static inline char *WriteUnsignedExact(uint64_t value, uint32_t digits, char *out) {
			char *end = out + digits;
			char *pos = end;
			while (value >= 100) {
				pos -= 2;
				memcpy(pos, TWO_DIGITS + (value % 100) * 2, 2);
				value /= 100;
			}
			if (value >= 10) {
				pos -= 2;
				memcpy(pos, TWO_DIGITS + value * 2, 2);
			} else {
				*--pos = static_cast<char>('0' + value);
			}
			return end;
		}
		static inline char *WriteSigned(int64_t value, char *out) {
			if (value < 0) {
				*out++ = '-';
				return WriteUnsigned(0 - static_cast<uint64_t>(value), out);
			}
			return WriteUnsigned(static_cast<uint64_t>(value), out);
		}
	};

#if defined(__x86_64__)
	struct Ifma {
		DUCKDB_IFMA_TARGET static inline char *WriteUnsigned(uint64_t value, char *out) {
			using namespace number_text_ifma;
			if (value < 100000000) {
				return StoreUpToEight(out, value);
			}
			if (value < 10000000000000000) {
				const uint32_t count = DigitCount(value);
				_mm_mask_storeu_epi8(out + count - 16, static_cast<__mmask16>(0xFFFF0000u >> count),
				                     SixteenDigits(value));
				return out + count;
			}
			out = StoreUpToEight(out, value / 10000000000000000);
			_mm_storeu_si128(reinterpret_cast<__m128i *>(out), SixteenDigits(value % 10000000000000000));
			return out + 16;
		}

		DUCKDB_IFMA_TARGET static inline char *WriteSigned(int64_t value, char *out) {
			if (value < 0) {
				*out++ = '-';
				return WriteUnsigned(0 - static_cast<uint64_t>(value), out);
			}
			return WriteUnsigned(static_cast<uint64_t>(value), out);
		}
		DUCKDB_IFMA_TARGET static inline char *WriteUnsignedExact(uint64_t value, uint32_t, char *out) {
			return WriteUnsigned(value, out);
		}
		static char *WriteUnsignedOutOfLine(uint64_t value, char *out);
		static char *WriteSignedOutOfLine(int64_t value, char *out);
	};
#endif

	static char *WriteUnsigned(uint64_t value, char *out);
	static char *WriteSigned(int64_t value, char *out);
	static char *WriteUnsigned(uhugeint_t value, char *out);
	static char *WriteSigned(hugeint_t value, char *out);

	template <class T>
	static char *WriteDecimal(T value, uint8_t width, uint8_t scale, char *out);

	template <class FORM, class T>
	static char *WriteFloat(T value, char *out);
};

template <>
char *NumberText::WriteFloat<NumberText::Postgres, double>(double value, char *out);
template <>
char *NumberText::WriteFloat<NumberText::Postgres, float>(float value, char *out);
template <>
char *NumberText::WriteFloat<NumberText::DuckDB, double>(double value, char *out);
template <>
char *NumberText::WriteFloat<NumberText::DuckDB, float>(float value, char *out);
template <>
char *NumberText::WriteFloat<NumberText::Json, double>(double value, char *out);

} // namespace duckdb
