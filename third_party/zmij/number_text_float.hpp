// Shortest digit generation derived from zmij by Victor Zverovich, MIT license (see LICENSE).
#pragma once

#include "duckdb/common/number_text.hpp"

#include <bit>
#include <cstdint>
#include <cstring>
#include <type_traits>

#if defined(__SSE4_1__)
#include <smmintrin.h>
#endif

namespace duckdb {
namespace number_text_float {

struct U128 {
	uint64_t hi;
	uint64_t lo;
};

constexpr U128 Multiply(uint64_t x, uint64_t y) {
	const auto product = static_cast<unsigned __int128>(x) * y;
	return {static_cast<uint64_t>(product >> 64), static_cast<uint64_t>(product)};
}

[[gnu::always_inline]] inline U128 MultiplyHigh192(uint64_t x_hi, uint64_t x_lo, uint64_t y) {
	const U128 high = Multiply(x_hi, y);
	const uint64_t lo = high.lo + Multiply(x_lo, y).hi;
	return {high.hi + (lo < high.lo), lo};
}

constexpr int DecimalExponent(int binary_exponent, bool regular) {
	return (binary_exponent * 315653 - (regular ? 0 : 131072)) >> 20;
}

constexpr int ExponentShift(int binary_exponent, int decimal_exponent) {
	return binary_exponent + ((-decimal_exponent * 217707) >> 16) + 1;
}

struct Pow10Seed {
	uint64_t minor[28] = {
	    0x8000000000000000, 0xa000000000000000, 0xc800000000000000, 0xfa00000000000000, 0x9c40000000000000,
	    0xc350000000000000, 0xf424000000000000, 0x9896800000000000, 0xbebc200000000000, 0xee6b280000000000,
	    0x9502f90000000000, 0xba43b74000000000, 0xe8d4a51000000000, 0x9184e72a00000000, 0xb5e620f480000000,
	    0xe35fa931a0000000, 0x8e1bc9bf04000000, 0xb1a2bc2ec5000000, 0xde0b6b3a76400000, 0x8ac7230489e80000,
	    0xad78ebc5ac620000, 0xd8d726b7177a8000, 0x878678326eac9000, 0xa968163f0a57b400, 0xd3c21bcecceda100,
	    0x84595161401484a0, 0xa56fa5b99019a5c8, 0xcecb8f27f4200f3a};
	uint64_t major[25][2] = {
	    {0xaddcb9e83c6b1793, 0xdf4abe242a1bbf3e}, {0xaf8e5410288e1b6f, 0x07ecf0ae5ee44dda},
	    {0xb1442798f49ffb4a, 0x99cd11cfdf41779d}, {0xb2fe3f0b8599ef07, 0x861fa7e6dcb4aa15},
	    {0xb4bca50b065abe63, 0x0fed077a756b53aa}, {0xb67f6455292cbf08, 0x1a3bc84c17b1d543},
	    {0xb84687c269ef3bfb, 0x3d5d514f40eea742}, {0xba121a4650e4ddeb, 0x92f34d62616ce413},
	    {0xbbe226efb628afea, 0x890489f70a55368c}, {0xbdb6b8e905cb600f, 0x5400e987bbc1c921},
	    {0xbf8fdb78849a5f96, 0xde98520472bdd034}, {0xc16d9a0095928a27, 0x75b7053c0f178294},
	    {0xc350000000000000, 0x0000000000000000}, {0xc5371912364ce305, 0x6c28000000000000},
	    {0xc722f0ef9d80aad6, 0x424d3ad2b7b97ef6}, {0xc913936dd571c84c, 0x03bc3a19cd1e38ea},
	    {0xcb090c8001ab551c, 0x5cadf5bfd3072cc6}, {0xcd036837130890a1, 0x36dba887c37a8c10},
	    {0xcf02b2c21207ef2e, 0x94f967e45e03f4bc}, {0xd106f86e69d785c7, 0xe13336d701beba52},
	    {0xd31045a8341ca07c, 0x1ede48111209a051}, {0xd51ea6fa85785631, 0x552a74227f3ea566},
	    {0xd732290fbacaf133, 0xa97c177947ad4096}, {0xd94ad8b1c7380874, 0x18375281ae7822bd},
	    {0xdb68c2ca82ed2a05, 0xa67398db9f6820e1}};
	uint32_t fixups[21] = {0x8d8fc810, 0x06100293, 0x19000000, 0x00100000, 0x00000908, 0x00000000, 0x04e00300,
	                       0x3807e0b2, 0x3d83d793, 0x0006f5cc, 0x00000000, 0xffff0000, 0x8076337d, 0x4ff45ba0,
	                       0x09405033, 0x034376d9, 0x09000000, 0x4e100501, 0x076d14dc, 0xf964f45e, 0x0000003d};
};

constexpr U128 ComputePow10(int exponent) {
	constexpr Pow10Seed seed;
	const unsigned i = static_cast<unsigned>(exponent + 307);
	const uint64_t m = seed.minor[(i + 24) % 28];
	const unsigned j = (i + 24) / 28;
	const U128 h = {seed.major[j][0], seed.major[j][1]};
	const uint64_t h1 = Multiply(h.lo, m).hi;
	const uint64_t c0 = h.lo * m;
	const uint64_t c1 = h1 + h.hi * m;
	const uint64_t c2 = (c1 < h1) + Multiply(h.hi, m).hi;
	U128 result = (c2 >> 63) != 0 ? U128 {c2, c1} : U128 {c2 << 1 | c1 >> 63, c1 << 1 | c0 >> 63};
	result.lo -= (seed.fixups[i >> 5] >> (i & 31)) & 1;
	return result;
}

static constexpr int POW10_MIN = -293;
static constexpr int POW10_COUNT = 323 - POW10_MIN + 1;
static constexpr int EXTRA_SHIFT = 9;

struct Tables {
	U128 pow10[POW10_COUNT];
	uint8_t exponent_shift[2048];
	uint64_t digit_offsets[16];
	uint32_t float_digit_offsets[16];
	alignas(16) uint8_t point_shuffle[17][16];
	alignas(16) uint8_t reverse_halves[16];
	alignas(16) uint8_t shift_left[16][16];
	char exponent_digits[200];
};

constexpr Tables MakeTables() {
	Tables t {};
	for (int k = 0; k < POW10_COUNT; k++) {
		t.pow10[k] = ComputePow10(k + POW10_MIN);
	}
	for (int raw = 1; raw < 2048; raw++) {
		const int binary_exponent = raw - 1075;
		t.exponent_shift[raw] = static_cast<uint8_t>(
		    ExponentShift(binary_exponent, DecimalExponent(binary_exponent, true) + 1) + EXTRA_SHIFT);
	}
	const uint64_t offsets[16] = {0x0333333333333333, 0, 0xf99999999999999a, 0xf000000000000000,
	                              0xefffffffffffffff, 0xe666666666666667, 0xe000000000000000, 0xdccccccccccccccd,
	                              0xd333333333333333, 0xd000000000000000, 0xc99999999999999a, 0xc000000000000000,
	                              0xc000000000000000, 0xb666666666666667, 0xb000000000000000, 0xaccccccccccccccd};
	const uint32_t float_offsets[16] = {0x03333333, 0x00000000, 0xf999999a, 0xf0000000, 0xefffffff, 0xe6666666,
	                                    0xe0000000, 0xdccccccc, 0xd3333333, 0xd0000000, 0xc9999999, 0xc0000000,
	                                    0xc0000000, 0xb6666666, 0xb0000000, 0xaccccccc};
	for (int i = 0; i < 16; i++) {
		t.digit_offsets[i] = offsets[i];
		t.float_digit_offsets[i] = float_offsets[i];
		t.reverse_halves[i] = static_cast<uint8_t>(i < 8 ? 7 - i : 23 - i);
		for (int shift = 0; shift < 16; shift++) {
			const int source = i + shift;
			t.shift_left[shift][i] = static_cast<uint8_t>(source < 16 ? (source < 8 ? 7 - source : 23 - source) : 0x80);
		}
	}
	for (int point = 0; point <= 16; point++) {
		for (int i = 0; i < 16; i++) {
			t.point_shuffle[point][i] = static_cast<uint8_t>(i < point ? i : i == point ? 0x80 : i - 1);
		}
	}
	for (int i = 0; i < 100; i++) {
		t.exponent_digits[2 * i] = static_cast<char>('0' + i / 10);
		t.exponent_digits[2 * i + 1] = static_cast<char>('0' + i % 10);
	}
	return t;
}

alignas(64) inline constexpr Tables TABLES = MakeTables();

inline constexpr uint64_t POW10S[19] = {1,
                                       10,
                                       100,
                                       1000,
                                       10000,
                                       100000,
                                       1000000,
                                       10000000,
                                       100000000,
                                       1000000000,
                                       10000000000,
                                       100000000000,
                                       1000000000000,
                                       10000000000000,
                                       100000000000000,
                                       1000000000000000,
                                       10000000000000000,
                                       100000000000000000,
                                       1000000000000000000};

template <class T>
struct Traits;

template <>
struct Traits<double> {
	using Bits = uint64_t;
	static constexpr int SIG_BITS = 52;
	static constexpr int EXP_MASK = 0x7ff;
	static constexpr int EXP_OFFSET = 1075;
	static constexpr int MAX_DIGITS10 = 17;
	static constexpr uint64_t THRESHOLD = 1000000000000000;
};

template <>
struct Traits<float> {
	using Bits = uint32_t;
	static constexpr int SIG_BITS = 23;
	static constexpr int EXP_MASK = 0xff;
	static constexpr int EXP_OFFSET = 150;
	static constexpr int MAX_DIGITS10 = 9;
	static constexpr uint64_t THRESHOLD = 10000000;
};

struct Decimal {
	uint64_t significand;
	int exponent;
	int last_digit;
	bool has_last_digit;
};

template <class T>
[[gnu::always_inline]] inline Decimal ToDecimal(uint64_t binary_significand, int raw_exponent, bool regular) {
	using TRAITS = Traits<T>;
	const int binary_exponent = raw_exponent - TRAITS::EXP_OFFSET;
	if (!regular) [[unlikely]] {
		const int decimal_exponent = DecimalExponent(binary_exponent, false);
		const int exponent_shift = ExponentShift(binary_exponent, decimal_exponent + 1);
		const U128 pow10 = TABLES.pow10[-decimal_exponent - 1 - POW10_MIN];
		const int fraction_shift = exponent_shift + TRAITS::SIG_BITS;
		uint64_t fractional = pow10.hi << fraction_shift;
		if constexpr (std::is_same_v<T, double>) {
			fractional |= pow10.lo >> (64 - fraction_shift);
		}
		const uint64_t half_ulp = pow10.hi >> (1 - exponent_shift);
		uint64_t integral = half_ulp >> (63 - TRAITS::SIG_BITS);
		const bool round_up = half_ulp > ~uint64_t(0) - fractional;
		const bool round_down = (half_ulp >> 1) > fractional;
		integral += round_up;
		const U128 ten_fractional = Multiply(fractional, 10);
		int digit = static_cast<int>(ten_fractional.hi +
		                             (ten_fractional.lo + ((uint64_t(1) << 63) - 1) < ten_fractional.lo));
		const int low = static_cast<int>(Multiply(fractional - (half_ulp >> 1), 10).hi) + 1;
		digit = digit < low ? low : digit;
		return {integral, decimal_exponent, digit, !(round_up || round_down)};
	}
	int decimal_exponent = DecimalExponent(binary_exponent, true);
	const uint64_t even = 1 - (binary_significand & 1);
	if constexpr (std::is_same_v<T, float>) {
		const int shift = ExponentShift(binary_exponent, decimal_exponent + 1) + 32;
		const uint64_t pow10_hi = TABLES.pow10[-decimal_exponent - 1 - POW10_MIN].hi;
		const uint64_t product = Multiply(pow10_hi + 1, binary_significand << shift).hi;
		uint64_t integral = product >> 32;
		const auto fractional = static_cast<uint32_t>(product);
		const auto half_ulp = static_cast<uint32_t>((pow10_hi >> (65 - shift)) + even);
		const bool round_up = static_cast<uint32_t>(fractional + half_ulp) < fractional;
		const bool round_down = half_ulp > fractional;
		integral += round_up;
		const uint32_t offset = TABLES.float_digit_offsets[fractional >> 28];
		int digit = static_cast<int>(static_cast<uint32_t>(fractional + offset) >> 28);
#if defined(__clang__) || defined(__GNUC__)
		__asm__("" : "+r"(digit));
#endif
		return {integral, decimal_exponent, digit, !(round_up || round_down)};
	} else {
#if defined(__x86_64__) && defined(__clang__)
		__asm__("" : "+r"(decimal_exponent));
#endif
		const unsigned shift = TABLES.exponent_shift[raw_exponent];
		const U128 pow10 = TABLES.pow10[-decimal_exponent - 1 - POW10_MIN];
		const U128 product = MultiplyHigh192(pow10.hi, pow10.lo, binary_significand << shift);
		uint64_t integral = product.hi >> EXTRA_SHIFT;
		const uint64_t fractional = product.hi << (64 - EXTRA_SHIFT) | product.lo >> EXTRA_SHIFT;
		const uint64_t half_ulp = (pow10.hi >> (EXTRA_SHIFT + 1 - shift)) + even;
		const bool round_up = fractional + half_ulp < fractional;
		const bool round_down = half_ulp > fractional;
		integral += round_up;
		const uint64_t offset = TABLES.digit_offsets[(product.hi >> (EXTRA_SHIFT - 4)) & 15];
		int digit = static_cast<int>((fractional + offset) >> 60);
#if defined(__clang__) || defined(__GNUC__)
		__asm__("" : "+r"(digit));
#endif
		return {integral, decimal_exponent, digit, !(round_up || round_down)};
	}
}

template <class T>
[[gnu::always_inline]] inline ShortestDecimal Shortest(T value) {
	using TRAITS = Traits<T>;
	const auto bits = std::bit_cast<typename TRAITS::Bits>(value);
	const auto raw_exponent = static_cast<int>((bits >> TRAITS::SIG_BITS) & TRAITS::EXP_MASK);
	const uint64_t significand = bits & ((uint64_t(1) << TRAITS::SIG_BITS) - 1);
	const Decimal decimal = raw_exponent == 0
	                            ? ToDecimal<T>(significand, 1, true)
	                            : ToDecimal<T>(significand | (uint64_t(1) << TRAITS::SIG_BITS), raw_exponent,
	                                           significand != 0);
	const uint64_t last = static_cast<uint64_t>(-static_cast<int>(decimal.has_last_digit) & decimal.last_digit);
	return {decimal.significand * 10 + last, decimal.exponent};
}

[[gnu::always_inline]] inline uint64_t Opaque(uint64_t value) {
#if defined(__clang__) || defined(__GNUC__)
	__asm__("" : "+r"(value));
#endif
	return value;
}

struct Digits {
#if defined(__SSE4_1__)
	__m128i text;
#else
	uint64_t text[2];
#endif
	char seventeenth;
	int count;
	int point;
};

[[gnu::always_inline]] inline uint64_t SwarDigits(uint64_t value) {
	uint64_t y = value + ((uint64_t(1) << 32) - 10000) * ((value * 109951163) >> 40);
	y += ((uint64_t(1) << 16) - 100) * (((y * 5243) >> 19) & 0x7f0000007full);
	y += ((uint64_t(1) << 8) - 10) * (((y * 103) >> 10) & 0xf000f000f000full);
	return __builtin_bswap64(y);
}

#if defined(__SSE4_1__)
[[gnu::always_inline]] inline __m128i SixteenBcdUnordered(uint64_t value) {
	const uint64_t hi = value / 100000000;
	const uint64_t lo = value - hi * 100000000;
	const __m128i x = _mm_set_epi64x(static_cast<int64_t>(lo), static_cast<int64_t>(hi));
	const __m128i y = _mm_add_epi64(
	    x, _mm_mul_epu32(_mm_set1_epi64x((int64_t(1) << 32) - 10000),
	                     _mm_srli_epi64(_mm_mul_epu32(x, _mm_set1_epi64x(109951163)), 40)));
	const __m128i z = _mm_add_epi32(
	    y, _mm_mullo_epi32(_mm_set1_epi32((1 << 16) - 100),
	                       _mm_srli_epi32(_mm_mulhi_epu16(y, _mm_set1_epi32(5243)), 3)));
	return _mm_add_epi16(
	    z, _mm_mullo_epi16(_mm_set1_epi16((1 << 8) - 10), _mm_mulhi_epu16(z, _mm_set1_epi16((1 << 16) / 10 + 1))));
}

[[gnu::always_inline]] inline __m128i SixteenBcd(uint64_t value) {
	return _mm_shuffle_epi8(SixteenBcdUnordered(value),
	                        _mm_load_si128(reinterpret_cast<const __m128i *>(TABLES.reverse_halves)));
}
#endif

[[gnu::always_inline]] inline void SixteenDigits(uint64_t value, Digits &digits) {
#if defined(__SSE4_1__)
	const __m128i bcd = SixteenBcd(value);
	const auto nonzero = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpgt_epi8(bcd, _mm_setzero_si128())));
	digits.count = 32 - std::countl_zero(nonzero);
	digits.text = _mm_or_si128(bcd, _mm_set1_epi8('0'));
#else
	const uint64_t hi = value / 100000000;
	const uint64_t lo = value - hi * 100000000;
	const uint64_t hi_bcd = SwarDigits(hi);
	const uint64_t lo_bcd = SwarDigits(lo);
	digits.count = lo_bcd != 0 ? 16 - (std::countl_zero(lo_bcd) >> 3) : 8 - (std::countl_zero(hi_bcd) >> 3);
	digits.text[0] = hi_bcd | 0x3030303030303030ull;
	digits.text[1] = lo_bcd | 0x3030303030303030ull;
#endif
}

template <class T, uint64_t INTEGER_LIMIT>
[[gnu::always_inline]] inline Digits MakeDigits(typename Traits<T>::Bits bits) {
	using TRAITS = Traits<T>;
	const auto raw_exponent = static_cast<int>((bits >> TRAITS::SIG_BITS) & TRAITS::EXP_MASK);
	const uint64_t significand = bits & ((uint64_t(1) << TRAITS::SIG_BITS) - 1);
	const int fraction_bits = TRAITS::EXP_OFFSET - raw_exponent;
	const uint64_t full = significand | (uint64_t(1) << TRAITS::SIG_BITS);
	const uint64_t integer = full >> (fraction_bits & 63);
	Decimal decimal;
	if (static_cast<unsigned>(fraction_bits) <= TRAITS::SIG_BITS && (integer << fraction_bits) == full &&
	    integer < INTEGER_LIMIT) {
#if defined(__SSE4_1__)
		const __m128i bcd = SixteenBcdUnordered(integer);
		const auto nonzero = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpgt_epi8(bcd, _mm_setzero_si128())));
		const int leading = std::countl_zero((nonzero << 24) | ((nonzero >> 8) << 16));
		Digits digits;
		digits.text = _mm_or_si128(
		    _mm_shuffle_epi8(bcd, _mm_load_si128(reinterpret_cast<const __m128i *>(TABLES.shift_left[leading]))),
		    _mm_set1_epi8('0'));
		digits.count = 16 - leading;
		digits.point = 16 - leading;
		digits.seventeenth = '0';
		return digits;
#else
		int count = ((64 - std::countl_zero(integer)) * 1233 >> 12) + 1;
		count -= integer < POW10S[count - 1];
		constexpr int WINDOW = TRAITS::MAX_DIGITS10 - 1;
		decimal = {integer * POW10S[WINDOW - count], count - TRAITS::MAX_DIGITS10, 0, false};
#endif
	} else if (raw_exponent == 0) [[unlikely]] {
		decimal = ToDecimal<T>(significand, 1, true);
		int count = DecimalExponent(63 - std::countl_zero(decimal.significand | 1), true) + (decimal.significand != 0);
		count += decimal.significand >= POW10S[count];
		const int zeros = TRAITS::MAX_DIGITS10 - 3 - count;
		if (zeros >= 0) {
			const uint64_t padded =
			    decimal.significand * 10 +
			    static_cast<uint64_t>(-static_cast<int>(decimal.has_last_digit) & decimal.last_digit);
			decimal = {padded * POW10S[zeros], decimal.exponent - zeros - 1, 0, false};
		}
	} else {
		decimal = ToDecimal<T>(significand | (uint64_t(1) << TRAITS::SIG_BITS), raw_exponent, significand != 0);
	}
	uint64_t last_mask = Opaque(0 - static_cast<uint64_t>(decimal.has_last_digit));
	const uint64_t last = static_cast<uint64_t>(decimal.last_digit) & last_mask;
	const bool has_extra_digit = decimal.significand >= TRAITS::THRESHOLD;
	const uint64_t extra_mask = Opaque(0 - static_cast<uint64_t>(has_extra_digit));
	int lead = decimal.exponent + TRAITS::MAX_DIGITS10 - 2 + has_extra_digit;
	uint64_t window = (decimal.significand & extra_mask) | ((decimal.significand * 10 + last) & ~extra_mask);
	Digits digits;
	if constexpr (std::is_same_v<T, float>) {
		if (window < 10000000) [[unlikely]] {
			window *= 10;
			last_mask = 0;
			lead--;
		}
		SixteenDigits(window * 100000000 + (last & extra_mask) * 10000000, digits);
		const uint64_t all = 8 + static_cast<uint64_t>(has_extra_digit);
		digits.count = static_cast<int>((all & last_mask) | (static_cast<uint64_t>(digits.count) & ~last_mask));
		digits.seventeenth = '0';
	} else {
		SixteenDigits(window, digits);
		digits.seventeenth = static_cast<char>('0' + (last & extra_mask));
		const uint64_t all = 16 + static_cast<uint64_t>(has_extra_digit);
		digits.count = static_cast<int>((all & last_mask) | (static_cast<uint64_t>(digits.count) & ~last_mask));
	}
	digits.point = lead + 1;
	return digits;
}

[[gnu::always_inline]] inline void Store16(char *out, const Digits &digits) {
#if defined(__SSE4_1__)
	_mm_storeu_si128(reinterpret_cast<__m128i *>(out), digits.text);
#else
	memcpy(out, digits.text, 16);
#endif
}

[[gnu::always_inline]] inline char *WriteWithPoint(char *out, const Digits &digits, int point) {
#if defined(__SSE4_1__)
	const __m128i shuffle = _mm_load_si128(reinterpret_cast<const __m128i *>(TABLES.point_shuffle[point]));
	_mm_storeu_si128(reinterpret_cast<__m128i *>(out), _mm_shuffle_epi8(digits.text, shuffle));
	out[16] = static_cast<char>(_mm_extract_epi8(digits.text, 15));
#else
	char text[16];
	memcpy(text, digits.text, 16);
	memcpy(out, text, 16);
	memmove(out + point + 1, text + point, static_cast<size_t>(16 - point));
#endif
	out[17] = digits.seventeenth;
	out[point] = '.';
	return out;
}

[[gnu::always_inline]] inline char *WriteSignedExponent(char *out, int exponent) {
	const uint64_t sign = exponent < 0 ? '-' : '+';
	const auto k = static_cast<uint32_t>(exponent < 0 ? -exponent : exponent);
	const uint32_t hundreds = (k * 5243) >> 19;
	const uint32_t rest = k - hundreds * 100;
	uint16_t two;
	memcpy(&two, TABLES.exponent_digits + rest * 2, 2);
	const uint32_t drop = 8 * static_cast<uint32_t>(k < 100);
	const uint32_t text = (('0' + hundreds) | (static_cast<uint32_t>(two) << 8)) >> drop;
	const uint64_t word = uint64_t('e') | sign << 8 | static_cast<uint64_t>(text) << 16;
	memcpy(out, &word, 8);
	return out + 5 - static_cast<int>(drop >> 3);
}

[[gnu::always_inline]] inline char *WritePlainExponent(char *out, int exponent) {
	const auto k = static_cast<uint32_t>(exponent < 0 ? -exponent : exponent);
	const uint32_t hundreds = (k * 5243) >> 19;
	const uint32_t rest = k - hundreds * 100;
	uint16_t two;
	memcpy(&two, TABLES.exponent_digits + rest * 2, 2);
	const int length = 1 + (k >= 10) + (k >= 100);
	const uint64_t text = (('0' + hundreds) | (static_cast<uint64_t>(two) << 8)) >> (8 * (3 - length));
	const uint64_t word = exponent < 0 ? uint64_t('e') | uint64_t('-') << 8 | text << 16 : uint64_t('e') | text << 8;
	memcpy(out, &word, 8);
	return out + 1 + (exponent < 0) + length;
}

template <class FORM, class T>
struct Layout;

template <class T>
struct Layout<NumberText::Postgres, T> {
	static constexpr int MIN_POINT = -3;
	static constexpr int MAX_POINT = std::is_same_v<T, float> ? 6 : 15;
	static constexpr bool POINT_ZERO = false;
	static constexpr bool SIGNED_EXPONENT = true;
};

template <class T>
struct Layout<NumberText::DuckDB, T> {
	static constexpr int MIN_POINT = -3;
	static constexpr int MAX_POINT = std::is_same_v<T, float> ? 7 : 16;
	static constexpr bool POINT_ZERO = false;
	static constexpr bool SIGNED_EXPONENT = true;
};

template <class T>
struct Layout<NumberText::Json, T> {
	static constexpr int MIN_POINT = -5;
	static constexpr int MAX_POINT = 21;
	static constexpr bool POINT_ZERO = true;
	static constexpr bool SIGNED_EXPONENT = false;
};

template <class FORM>
[[gnu::noinline]] inline char *WriteSpecial(bool negative, bool nan, bool zero, char *out) {
	if constexpr (std::is_same_v<FORM, NumberText::DuckDB>) {
		*out = '-';
		out += negative;
		memcpy(out, zero ? "0   " : nan ? "nan " : "inf ", 4);
		return out + (zero ? 1 : 3);
	} else {
		if (nan) {
			memcpy(out, "NaN", 3);
			return out + 3;
		}
		*out = '-';
		out += negative;
		if (zero) {
			constexpr bool POINT_ZERO = std::is_same_v<FORM, NumberText::Json>;
			memcpy(out, "0.0", 3);
			return out + (POINT_ZERO ? 3 : 1);
		}
		memcpy(out, "Infinity", 8);
		return out + 8;
	}
}

template <class FORM, class T>
[[gnu::always_inline]] inline char *WriteFloat(T value, char *out) {
	if constexpr (std::is_same_v<FORM, NumberText::Json> && std::is_same_v<T, float>) {
		return WriteFloat<FORM, double>(static_cast<double>(value), out);
	}
	using TRAITS = Traits<T>;
	using LAYOUT = Layout<FORM, T>;
	const auto bits = std::bit_cast<typename TRAITS::Bits>(value);
	const bool negative = (bits >> (sizeof(bits) * 8 - 1)) != 0;
	const auto magnitude = static_cast<typename TRAITS::Bits>(bits << 1);
	const auto raw_exponent = static_cast<int>((bits >> TRAITS::SIG_BITS) & TRAITS::EXP_MASK);
	if (raw_exponent == TRAITS::EXP_MASK || magnitude == 0) [[unlikely]] {
		return WriteSpecial<FORM>(negative, raw_exponent == TRAITS::EXP_MASK && (bits << (sizeof(bits) * 8 - TRAITS::SIG_BITS)) != 0,
		                          magnitude == 0, out);
	}
	constexpr uint64_t INTEGER_LIMIT = POW10S[LAYOUT::MAX_POINT < 16 ? LAYOUT::MAX_POINT : 16];
	const Digits digits = MakeDigits<T, INTEGER_LIMIT>(bits);
	const int point = digits.point;
	const int count = digits.count;
	*out = '-';
	out += negative;
	if (point >= LAYOUT::MIN_POINT && point <= LAYOUT::MAX_POINT) {
		if (point <= 0) {
			memcpy(out, "0.000000", 8);
			char *start = out + 2 - point;
			Store16(start, digits);
			start[16] = digits.seventeenth;
			return start + count;
		}
		if (point >= count) {
			Store16(out, digits);
			out[16] = digits.seventeenth;
			if constexpr (LAYOUT::MAX_POINT > 17) {
				memcpy(out + 17, "00000000", 8);
			}
			if constexpr (LAYOUT::POINT_ZERO) {
				memcpy(out + point, ".0", 2);
				return out + point + 2;
			}
			return out + point;
		}
		return WriteWithPoint(out, digits, point) + count + 1;
	}
	WriteWithPoint(out, digits, 1);
	char *end = out + count + (count > 1);
	if constexpr (LAYOUT::SIGNED_EXPONENT) {
		return WriteSignedExponent(end, point - 1);
	} else {
		return WritePlainExponent(end, point - 1);
	}
}

} // namespace number_text_float
} // namespace duckdb
