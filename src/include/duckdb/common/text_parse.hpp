//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/text_parse.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/operator/coarsen_timestamp.hpp"
#include "duckdb/common/operator/decimal_cast_operators.hpp"
#include "duckdb/common/operator/integer_cast_operator.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/swar.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/text_form.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/string_type.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "fast_float/fast_float.h"

#include <bit>
#include <cstring>
#include <type_traits>

namespace duckdb {

inline uint64_t PowerOfTen(idx_t exponent) {
	return static_cast<uint64_t>(NumericHelper::POWERS_OF_TEN[exponent]);
}

inline bool DigitsAreValid(uint64_t chunk) {
	const uint64_t high = chunk & 0xF0F0F0F0F0F0F0F0ULL;
	const uint64_t carried = ((chunk + 0x0606060606060606ULL) & 0xF0F0F0F0F0F0F0F0ULL) >> 4;
	return (high | carried) == 0x3333333333333333ULL;
}

inline uint64_t EightDigits(uint64_t chunk) {
	chunk = (chunk & 0x0F0F0F0F0F0F0F0FULL) * 2561 >> 8;
	chunk = (chunk & 0x00FF00FF00FF00FFULL) * 6553601 >> 16;
	return (chunk & 0x0000FFFF0000FFFFULL) * 42949672960001ULL >> 32;
}

[[gnu::always_inline]] inline bool ChunkDigits(uint64_t chunk, idx_t count, uint64_t &out) {
	if (count < 8) {
		chunk = (chunk << ((8 - count) * 8)) | (0x3030303030303030ULL >> (count * 8));
	}
	if (!DigitsAreValid(chunk)) {
		return false;
	}
	out = EightDigits(chunk);
	return true;
}

[[gnu::always_inline]] inline bool SwarDigits(const char *value, idx_t count, uint64_t &out) {
	uint64_t chunk;
	memcpy(&chunk, value, sizeof(chunk));
	return ChunkDigits(chunk, count, out);
}

inline bool ScalarDigits(const char *value, idx_t count, uint64_t &out) {
	uint64_t result = 0;
	for (idx_t pos = 0; pos < count; pos++) {
		const auto digit = static_cast<uint8_t>(value[pos] - '0');
		if (digit > 9) {
			return false;
		}
		result = result * 10 + digit;
	}
	out = result;
	return true;
}

[[gnu::always_inline]] inline idx_t FindByte(const char *value, idx_t size, const char *limit, char byte) {
	const uint64_t pattern = SwarWord::Repeat(static_cast<uint8_t>(byte));
	for (idx_t pos = 0; pos < size; pos += 8) {
		if (value + pos + 8 > limit) {
			for (; pos < size; pos++) {
				if (value[pos] == byte) {
					return pos;
				}
			}
			return size;
		}
		uint64_t chunk;
		memcpy(&chunk, value + pos, sizeof(chunk));
		const uint64_t found = SwarWord::MaybeZeroBytes(chunk ^ pattern);
		if (found) {
			return MinValue<idx_t>(pos + (std::countr_zero(found) >> 3), size);
		}
	}
	return size;
}

[[gnu::always_inline]] inline bool ParseDigits(const char *value, idx_t count, const char *limit, uint64_t &out) {
	if (count == 0 || count > 16) {
		return false;
	}
	if (count <= 8) {
		return value + 8 <= limit ? SwarDigits(value, count, out) : ScalarDigits(value, count, out);
	}
	uint64_t high;
	uint64_t low;
	if (!SwarDigits(value, count - 8, high) || !SwarDigits(value + count - 8, 8, low)) {
		return false;
	}
	out = high * 100000000ULL + low;
	return true;
}

template <class T>
[[gnu::always_inline]] inline bool FastInteger(const char *value, idx_t size, const char *limit, T &out) {
	if (size == 0) {
		return false;
	}
	idx_t pos = 0;
	bool negative = false;
	if (std::is_signed<T>::value && value[0] == '-') {
		negative = true;
		pos = 1;
	}
	uint64_t result;
	if (!ParseDigits(value + pos, size - pos, limit, result)) {
		return false;
	}
	if (negative) {
		if (result > static_cast<uint64_t>(NumericLimits<T>::Maximum()) + 1) {
			return false;
		}
		out = static_cast<T>(-static_cast<int64_t>(result));
		return true;
	}
	if (result > static_cast<uint64_t>(NumericLimits<T>::Maximum())) {
		return false;
	}
	out = static_cast<T>(result);
	return true;
}

struct SplitNumber {
	const char *digits;
	idx_t remaining;
	idx_t integer_digits;
	idx_t fraction_digits;
	bool negative;
	bool dot;
};

[[gnu::always_inline]] inline bool SplitDecimalDigits(const char *value, idx_t size, const char *limit, char separator,
                                                      SplitNumber &split) {
	if (size == 0) {
		return false;
	}
	idx_t pos = 0;
	split.negative = false;
	if (value[0] == '-') {
		split.negative = true;
		pos = 1;
	}
	split.digits = value + pos;
	split.remaining = size - pos;
	split.integer_digits = FindByte(split.digits, split.remaining, limit, separator);
	split.dot = split.integer_digits < split.remaining;
	split.fraction_digits = split.dot ? split.remaining - split.integer_digits - 1 : 0;
	return split.integer_digits != 0 && !(split.dot && split.fraction_digits == 0);
}

[[gnu::always_inline]] inline bool JoinedDigits(const SplitNumber &split, const char *limit, uint64_t &out) {
	const char *digits = split.digits;
	if (split.dot && split.remaining <= 9 && digits + 8 <= limit) {
		uint64_t chunk;
		memcpy(&chunk, digits, sizeof(chunk));
		const uint64_t integer_bytes = ~uint64_t(0) >> (64 - 8 * split.integer_digits);
		chunk = (chunk & integer_bytes) | ((chunk >> 8) & ~integer_bytes);
		if (split.remaining == 9) {
			chunk = (chunk & 0x00FFFFFFFFFFFFFFULL) | (static_cast<uint64_t>(static_cast<uint8_t>(digits[8])) << 56);
		}
		return ChunkDigits(chunk, split.remaining - 1, out);
	}
	uint64_t integer;
	if (!ParseDigits(digits, split.integer_digits, limit, integer)) {
		return false;
	}
	uint64_t fraction = 0;
	if (split.dot && !ParseDigits(digits + split.integer_digits + 1, split.fraction_digits, limit, fraction)) {
		return false;
	}
	out = integer * PowerOfTen(split.fraction_digits) + fraction;
	return true;
}

template <class T>
[[gnu::always_inline]] inline bool FastDecimal(const char *value, idx_t size, const char *limit, T &out, char separator,
                                               uint8_t width, uint8_t scale) {
	SplitNumber split;
	if (width > 18 || !SplitDecimalDigits(value, size, limit, separator, split) ||
	    split.integer_digits > static_cast<idx_t>(width - scale) || split.fraction_digits > scale) {
		return false;
	}
	uint64_t joined;
	if (!JoinedDigits(split, limit, joined)) {
		return false;
	}
	const auto result = static_cast<int64_t>(joined * PowerOfTen(scale - split.fraction_digits));
	out = static_cast<T>(split.negative ? -result : result);
	return true;
}

[[gnu::always_inline]] inline bool FastDouble(const char *value, idx_t size, const char *limit, double &out,
                                              char separator) {
	SplitNumber split;
	if (!SplitDecimalDigits(value, size, limit, separator, split) ||
	    split.integer_digits + split.fraction_digits > 15) {
		return false;
	}
	uint64_t mantissa;
	if (!JoinedDigits(split, limit, mantissa)) {
		return false;
	}
	const double magnitude = static_cast<double>(mantissa) / NumericHelper::DOUBLE_POWERS_OF_TEN[split.fraction_digits];
	out = split.negative ? -magnitude : magnitude;
	return true;
}

[[gnu::always_inline]] inline bool FastDate(const char *value, idx_t size, date_t &out) {
	if (size != 10) {
		return false;
	}
	uint64_t head;
	uint64_t tail;
	memcpy(&head, value, sizeof(head));
	memcpy(&tail, value + 2, sizeof(tail));
	if (((head >> 32) & 0xFF) != '-' || (head >> 56) != '-') {
		return false;
	}
	const uint64_t digits =
	    (head & 0x00000000FFFFFFFFULL) | ((head >> 8) & 0x0000FFFF00000000ULL) | (tail & 0xFFFF000000000000ULL);
	if (!DigitsAreValid(digits)) {
		return false;
	}
	const uint64_t numbers = digits & 0x0F0F0F0F0F0F0F0FULL;
	const uint64_t pairs = (numbers * 10 + (numbers >> 8)) & 0x00FF00FF00FF00FFULL;
	int32_t year = static_cast<int32_t>((pairs & 0xFF) * 100 + ((pairs >> 16) & 0xFF));
	const auto month = static_cast<uint32_t>((pairs >> 32) & 0xFF);
	const auto day = static_cast<uint32_t>(pairs >> 48);
	if (year == 0 || month == 0 || month > 12 || day == 0) {
		return false;
	}
	const auto shifted = static_cast<uint32_t>(year - (Date::EPOCH_YEAR - Date::YEAR_INTERVAL));
	if (shifted < 2 * Date::YEAR_INTERVAL) {
		const bool late = shifted >= Date::YEAR_INTERVAL;
		const uint32_t index = late ? shifted - Date::YEAR_INTERVAL : shifted;
		const int32_t year_days = Date::CUMULATIVE_YEAR_DAYS[index];
		const bool leap_year = Date::CUMULATIVE_YEAR_DAYS[index + 1] - year_days == 366;
		const int32_t *cumulative = leap_year ? Date::CUMULATIVE_LEAP_DAYS : Date::CUMULATIVE_DAYS;
		if (day > static_cast<uint32_t>(cumulative[month] - cumulative[month - 1])) {
			return false;
		}
		const int32_t year_start = late ? year_days : year_days - Date::DAYS_PER_YEAR_INTERVAL;
		out = date_t(year_start + cumulative[month - 1] + static_cast<int32_t>(day) - 1);
		return true;
	}
	const bool leap = (year % 4 == 0) && (year % 100 != 0 || year % 400 == 0);
	static constexpr uint8_t DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	if (day > DAYS[month - 1] + (month == 2 && leap)) {
		return false;
	}
	year -= month <= 2;
	const int32_t era = year / 400;
	const auto year_of_era = static_cast<uint32_t>(year - era * 400);
	const uint32_t day_of_year = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
	const uint32_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
	out = date_t(era * 146097 + static_cast<int32_t>(day_of_era) - 719468);
	return true;
}

[[gnu::always_inline]] inline bool FastTimestamp(const char *value, idx_t size, timestamp_t &out) {
	static constexpr idx_t SECONDS_END = 19;
	static constexpr idx_t MAX_FRACTION = 6;
	if (size < SECONDS_END || (size > SECONDS_END && (size == SECONDS_END + 1 || value[SECONDS_END] != '.' ||
	                                                  size > SECONDS_END + 1 + MAX_FRACTION))) {
		return false;
	}
	if (value[10] != ' ' && value[10] != 'T') {
		return false;
	}
	date_t date;
	if (!FastDate(value, 10, date)) {
		return false;
	}
	uint64_t clock;
	memcpy(&clock, value + 11, sizeof(clock));
	static constexpr uint64_t COLONS = 0x0000FF0000FF0000ULL;
	if ((clock & COLONS) != 0x00003A00003A0000ULL) {
		return false;
	}
	const uint64_t digits = (clock & ~COLONS) | 0x0000300000300000ULL;
	if (!DigitsAreValid(digits)) {
		return false;
	}
	const uint64_t numbers = digits & 0x0F0F0F0F0F0F0F0FULL;
	const auto hour = static_cast<int64_t>((numbers & 0xFF) * 10 + ((numbers >> 8) & 0xFF));
	const auto minute = static_cast<int64_t>(((numbers >> 24) & 0xFF) * 10 + ((numbers >> 32) & 0xFF));
	const auto second = static_cast<int64_t>(((numbers >> 48) & 0xFF) * 10 + (numbers >> 56));
	if (hour > 23 || minute > 59 || second > 59) {
		return false;
	}
	int64_t micros = 0;
	idx_t pos = SECONDS_END + 1;
	for (; pos < size; pos++) {
		const auto digit = static_cast<uint8_t>(value[pos] - '0');
		if (digit > 9) {
			return false;
		}
		micros = micros * 10 + digit;
	}
	static constexpr int64_t SCALE[] = {1000000, 100000, 10000, 1000, 100, 10, 1};
	micros *= SCALE[size > SECONDS_END ? size - SECONDS_END - 1 : 0];
	out = timestamp_t(static_cast<int64_t>(date.days) * Interval::MICROS_PER_DAY +
	                  ((hour * 60 + minute) * 60 + second) * Interval::MICROS_PER_SEC + micros);
	return true;
}

struct TextParse {
	template <class FORM>
	static constexpr bool STRICT_FORM = std::is_same<FORM, TextForm::DuckDBStrict>::value;
	template <class FORM>
	static constexpr bool POSTGRES_FORM = std::is_same<FORM, TextForm::Postgres>::value;
	template <class FORM>
	static constexpr bool JSON_FORM = std::is_same<FORM, TextForm::Json>::value;
	template <class FORM>
	static constexpr bool TIMESTAMP_STRICT = STRICT_FORM<FORM> || POSTGRES_FORM<FORM>;

	static const char *Limit(const string_t &text) {
		const auto size = text.GetSize();
		return text.GetData() + (size <= string_t::INLINE_LENGTH ? string_t::INLINE_LENGTH : size);
	}

	template <class FN>
	static auto WithDuckDBForm(bool strict, FN &&fn) {
		if (strict) {
			return fn(TextForm::DuckDBStrict());
		}
		return fn(TextForm::DuckDB());
	}

	template <class T>
	static constexpr bool WIDE_INTEGER = std::is_same<T, hugeint_t>::value || std::is_same<T, uhugeint_t>::value;
	template <class T>
	static constexpr bool INTEGER = (std::is_integral<T>::value && !std::is_same<T, bool>::value) || WIDE_INTEGER<T>;
	template <class T>
	static constexpr bool SIGNED_INTEGER = std::is_same<T, hugeint_t>::value || std::is_signed<T>::value;

	template <class FORM, class T>
	[[gnu::always_inline]] static TextParsed Integer(const char *value, idx_t size, const char *limit, T &out) {
		static_assert(INTEGER<T>, "Integer parses integers");
		if (!(STRICT_FORM<FORM> && LeadingZero(value, size))) {
			if constexpr (WIDE_INTEGER<T>) {
				typename std::conditional<SIGNED_INTEGER<T>, int64_t, uint64_t>::type narrow;
				if (FastInteger(value, size, limit, narrow)) {
					out = T(narrow);
					return Parsed(size);
				}
			} else if (FastInteger<T>(value, size, limit, out)) {
				return Parsed(size);
			}
		}
		return IntegerSlow<FORM, T, false>(value, size, out);
	}

	template <class T>
	static TextParsed IntegerPrefix(const char *value, idx_t size, T &out) {
		return IntegerSlow<TextForm::Postgres, T, true>(value, size, out);
	}

	template <class T>
	[[gnu::noinline]] static TextParsed FloatPrefix(const char *value, idx_t size, T &out) {
		const fast_float::parse_options options(fast_float::chars_format::general |
		                                        fast_float::chars_format::allow_leading_plus |
		                                        fast_float::chars_format::skip_white_space);
		const auto parsed = fast_float::from_chars_advanced(value, value + size, out, options);
		const auto position = static_cast<idx_t>(parsed.ptr - value);
		if (parsed.ec == std::errc::result_out_of_range) {
			return Failed(TextFailure::RANGE, position);
		}
		if (parsed.ec != std::errc()) {
			return Failed(TextFailure::SYNTAX, position);
		}
		return Parsed(position);
	}

	static bool WideIntegerWithFraction(const char *value, idx_t size, hugeint_t &out);
	static bool WideIntegerWithFraction(const char *value, idx_t size, uhugeint_t &out);

	template <class FORM, class T>
	[[gnu::always_inline]] static TextParsed Float(const char *value, idx_t size, const char *limit, char separator,
	                                               T &out) {
		if constexpr (std::is_same<T, double>::value && !JSON_FORM<FORM>) {
			if (!(STRICT_FORM<FORM> && LeadingZero(value, size)) && FastDouble(value, size, limit, out, separator)) {
				return Parsed(size);
			}
		}
		return FloatSlow<FORM, T>(value, size, separator, out);
	}

	template <class FORM, class T>
	[[gnu::always_inline]] static TextParsed Number(const char *value, idx_t size, const char *limit, char separator,
	                                                T &out) {
		if constexpr (INTEGER<T>) {
			return Integer<FORM>(value, size, limit, out);
		} else {
			return Float<FORM>(value, size, limit, separator, out);
		}
	}

	template <class T>
	[[gnu::always_inline]] static TextParsed Decimal(const char *value, idx_t size, const char *limit, char separator,
	                                                 uint8_t width, uint8_t scale, T &out) {
		if constexpr (sizeof(T) <= sizeof(int64_t)) {
			if (FastDecimal<T>(value, size, limit, out, separator, width, scale)) {
				return Parsed(size);
			}
		}
		return DecimalSlow<T>(value, size, separator, width, scale, out);
	}

	static bool DecimalSyntax(const char *value, idx_t size, char separator) {
		DecimalSyntaxData syntax;
		if (separator == ',') {
			return TryIntegerCast<DecimalSyntaxData, true, true, DecimalSyntaxOperation, false, ','>(value, size,
			                                                                                         syntax, false);
		}
		return TryIntegerCast<DecimalSyntaxData, true, true, DecimalSyntaxOperation, false>(value, size, syntax, false);
	}

	template <class FORM>
	[[gnu::always_inline]] static TextParsed Date(const char *value, idx_t size, date_t &out) {
		if (FastDate(value, size, out)) {
			return Parsed(size);
		}
		return DateSlow<FORM>(value, size, out);
	}

	template <class FORM>
	[[gnu::always_inline]] static TextParsed Timestamp(const char *value, idx_t size, timestamp_t &out) {
		if (FastTimestamp(value, size, out)) {
			return Parsed(size);
		}
		return TimestampSlow<FORM>(value, size, out);
	}

	template <class FORM>
	[[gnu::noinline]] static TextParsed Timestamp(const char *value, idx_t size, timestamp_ns_t &out) {
		bool month_range = false;
		return TimestampFailure(
		    duckdb::Timestamp::TryConvertTimestamp(value, size, out, false, TIMESTAMP_STRICT<FORM>, &month_range),
		    month_range, size);
	}

	template <class FORM, class T>
	static TextParsed Timestamp(const char *value, idx_t size, T &out) {
		static_assert(std::is_same<T, timestamp_ms_t>::value || std::is_same<T, timestamp_sec_t>::value,
		              "Timestamp parses timestamps");
		timestamp_t micros;
		const auto parsed = Timestamp<FORM>(value, size, micros);
		if (parsed.Ok() || parsed.failure == TextFailure::OFFSET) {
			out = CoarsenTimestamp::Operation<timestamp_t, T>(micros);
		}
		return parsed;
	}

	template <class FORM, class T>
	[[gnu::noinline]] static TextParsed Time(const char *value, idx_t size, T &out) {
		static_assert(std::is_same<T, dtime_t>::value || std::is_same<T, dtime_ns_t>::value, "Time parses times");
		constexpr bool NANOS = std::is_same<T, dtime_ns_t>::value;
		idx_t pos = 0;
		int32_t nanos = 0;
		dtime_t micros;
		if constexpr (POSTGRES_FORM<FORM>) {
			dtime_tz_t time;
			bool has_offset = false;
			if (!duckdb::Time::TryConvertTimeTZ(value, size, pos, time, has_offset, true, NANOS ? &nanos : nullptr)) {
				return Failed(TextFailure::SYNTAX, pos);
			}
			micros = time.time();
		} else if (!duckdb::Time::TryConvertTime(value, size, pos, micros, STRICT_FORM<FORM>,
		                                         NANOS ? &nanos : nullptr)) {
			return Failed(TextFailure::SYNTAX, pos);
		}
		if constexpr (NANOS) {
			out = dtime_ns_t(micros.value * Interval::NANOS_PER_MICRO + nanos);
		} else {
			out = micros;
		}
		return Parsed(size);
	}

	template <class FORM>
	static idx_t BlobCapacity(const char *value, idx_t size) {
		if constexpr (POSTGRES_FORM<FORM>) {
			if (PostgresHexBlob(value, size)) {
				return (size - 2) / 2;
			}
		}
		return size;
	}

	template <class FORM>
	static TextParsed BlobSize(const char *value, idx_t size, idx_t &bytes) {
		return BlobScan<FORM, false>(value, size, nullptr, bytes);
	}

	template <class FORM>
	static TextParsed Blob(const char *value, idx_t size, char *out, idx_t &bytes) {
		return BlobScan<FORM, true>(value, size, out, bytes);
	}

private:
	struct DecimalSyntaxData {};

	struct DecimalSyntaxOperation {
		template <class T, bool NEGATIVE>
		static bool HandleDigit(T &state, uint8_t digit) {
			return true;
		}

		template <class T, bool NEGATIVE>
		static bool HandleHexDigit(T &state, uint8_t digit) {
			return false;
		}

		template <class T, bool NEGATIVE>
		static bool HandleBinaryDigit(T &state, uint8_t digit) {
			return false;
		}

		template <class T, bool NEGATIVE>
		static bool HandleExponent(T &state, int32_t exponent) {
			return true;
		}

		template <class T, bool NEGATIVE, bool ALLOW_EXPONENT>
		static bool HandleDecimal(T &state, uint8_t digit) {
			return true;
		}

		template <class T, bool NEGATIVE>
		static bool Finalize(T &state) {
			return true;
		}
	};

	static TextParsed Parsed(idx_t size) {
		return {TextFailure::NONE, size};
	}

	static TextParsed Failed(TextFailure failure, idx_t position) {
		return {failure, position};
	}

	[[gnu::always_inline]] static bool LeadingZero(const char *value, idx_t size) {
		return size > 1 && value[0] == '0' && StringUtil::CharacterIsDigit(value[1]);
	}

	static uint64_t DigitIn(char c, uint64_t base) {
		const auto lower = static_cast<uint8_t>(c | 0x20);
		const uint64_t digit = StringUtil::CharacterIsDigit(c) ? static_cast<uint64_t>(c - '0')
		                       : lower >= 'a' && lower <= 'f'  ? static_cast<uint64_t>(lower - 'a' + 10)
		                                                       : base;
		return digit < base ? digit : base;
	}

	template <class T>
	using IntegerMagnitude = typename std::conditional<WIDE_INTEGER<T>, unsigned __int128, uint64_t>::type;

	template <class T>
	static IntegerMagnitude<T> IntegerBound(bool negative) {
		using M = IntegerMagnitude<T>;
		M maximum;
		if constexpr (std::is_same<T, hugeint_t>::value) {
			maximum = (M(1) << 127) - 1;
		} else if constexpr (std::is_same<T, uhugeint_t>::value) {
			maximum = ~M(0);
		} else {
			maximum = static_cast<M>(NumericLimits<T>::Maximum());
		}
		if (!negative) {
			return maximum;
		}
		return SIGNED_INTEGER<T> ? maximum + 1 : M(0);
	}

	template <class T>
	static void StoreInteger(IntegerMagnitude<T> magnitude, bool negative, T &out) {
		const auto value = negative ? IntegerMagnitude<T>(0) - magnitude : magnitude;
		if constexpr (std::is_same<T, hugeint_t>::value) {
			out = hugeint_t(static_cast<int64_t>(static_cast<uint64_t>(value >> 64)), static_cast<uint64_t>(value));
		} else if constexpr (std::is_same<T, uhugeint_t>::value) {
			out = uhugeint_t(static_cast<uint64_t>(value >> 64), static_cast<uint64_t>(value));
		} else {
			out = static_cast<T>(value);
		}
	}

	template <class FORM, class T, bool PREFIX>
	[[gnu::noinline]] static TextParsed IntegerSlow(const char *value, idx_t size, T &out) {
		constexpr bool POSTGRES = POSTGRES_FORM<FORM>;
		constexpr bool STRICT = STRICT_FORM<FORM>;
		using M = IntegerMagnitude<T>;
		const char *const end = value + size;
		const char *ptr = value;
		while (ptr != end && StringUtil::CharacterIsSpace(*ptr)) {
			ptr++;
		}
		if (ptr == end) {
			return Failed(TextFailure::SYNTAX, size);
		}
		const bool sign = *ptr == '-' || *ptr == '+';
		const bool negative = *ptr == '-';
		if (sign) {
			if (STRICT && !negative) {
				return Failed(TextFailure::SYNTAX, ptr - value);
			}
			ptr++;
		}
		if constexpr (!POSTGRES && !SIGNED_INTEGER<T>) {
			if (negative) {
				const char *const zeros = ptr;
				while (ptr != end && *ptr == '0') {
					ptr++;
				}
				if (ptr != end || ptr == zeros) {
					return Failed(TextFailure::SYNTAX, ptr - value);
				}
				out = T(0);
				return Parsed(size);
			}
		}
		uint64_t base = 10;
		if (!PREFIX && (POSTGRES || !sign) && end - ptr > 1 && ptr[0] == '0') {
			const char kind = static_cast<char>(ptr[1] | 0x20);
			if (kind == 'x') {
				base = 16;
			} else if (kind == 'b') {
				base = 2;
			} else if (POSTGRES && kind == 'o') {
				base = 8;
			} else if (STRICT && StringUtil::CharacterIsDigit(ptr[1])) {
				return Failed(TextFailure::SYNTAX, ptr + 1 - value);
			}
			if (base != 10) {
				ptr += 2;
			}
		}
		const M bound = IntegerBound<T>(negative);
		const char *const first = ptr;
		M magnitude = 0;
		while (ptr != end) {
			const uint64_t digit = DigitIn(*ptr, base);
			if (digit != base) {
				if (__builtin_mul_overflow(magnitude, base, &magnitude) ||
				    __builtin_add_overflow(magnitude, digit, &magnitude) || magnitude > bound) {
					if constexpr (PREFIX) {
						while (ptr != end && StringUtil::CharacterIsDigit(*ptr)) {
							ptr++;
						}
					} else if constexpr (!POSTGRES && !STRICT) {
						if (base == 10 && HasFraction(ptr, end)) {
							return IntegerWithFraction<T>(value, size, out);
						}
					}
					return Failed(TextFailure::RANGE, ptr - value);
				}
				ptr++;
				continue;
			}
			if (!PREFIX && *ptr == '_' && (ptr != first || (POSTGRES && base != 10)) && (!STRICT || base != 10)) {
				ptr++;
				if (ptr == end || DigitIn(*ptr, base) == base) {
					return Failed(TextFailure::SYNTAX, ptr - value);
				}
				continue;
			}
			break;
		}
		if constexpr (!POSTGRES) {
			if (base == 10 && ptr != end && (*ptr == '.' || (*ptr | 0x20) == 'e')) {
				if (STRICT) {
					return Failed(TextFailure::SYNTAX, ptr - value);
				}
				return IntegerWithFraction<T>(value, size, out);
			}
		}
		if (ptr == first) {
			return Failed(TextFailure::SYNTAX, ptr - value);
		}
		if constexpr (PREFIX) {
			StoreInteger<T>(magnitude, negative, out);
			return Parsed(ptr - value);
		}
		if (POSTGRES || base == 10) {
			while (ptr != end && StringUtil::CharacterIsSpace(*ptr)) {
				ptr++;
			}
		}
		if (ptr != end) {
			return Failed(TextFailure::SYNTAX, ptr - value);
		}
		StoreInteger<T>(magnitude, negative, out);
		return Parsed(size);
	}

	static bool HasFraction(const char *ptr, const char *end) {
		for (; ptr != end; ptr++) {
			if (*ptr == '.' || (*ptr | 0x20) == 'e') {
				return true;
			}
		}
		return false;
	}

	template <class T>
	static TextParsed IntegerWithFraction(const char *value, idx_t size, T &out) {
		if constexpr (WIDE_INTEGER<T>) {
			return WideIntegerWithFraction(value, size, out) ? Parsed(size) : Failed(TextFailure::SYNTAX, size);
		} else {
			IntegerDecimalCastData<T> data;
			if (!TryIntegerCast<IntegerDecimalCastData<T>, std::is_signed<T>::value, true, IntegerDecimalCastOperation>(
			        value, size, data, false)) {
				return Failed(TextFailure::SYNTAX, size);
			}
			out = static_cast<T>(data.result);
			return Parsed(size);
		}
	}

	static bool PostgresHexBlob(const char *value, idx_t size) {
		return size >= 2 && value[0] == '\\' && value[1] == 'x';
	}

	static int HexValue(char c) {
		return Blob::HEX_MAP[static_cast<uint8_t>(c)];
	}

	static bool OctalDigit(char c, char last) {
		return c >= '0' && c <= last;
	}

	template <class FORM, bool WRITE>
	static TextParsed BlobScan(const char *value, idx_t size, char *out, idx_t &bytes) {
		static_assert(!JSON_FORM<FORM>, "JSON has no blob text");
		idx_t written = 0;
		const auto emit = [&](char byte) {
			if constexpr (WRITE) {
				out[written] = byte;
			}
			written++;
		};
		if constexpr (POSTGRES_FORM<FORM>) {
			if (PostgresHexBlob(value, size)) {
				for (idx_t i = 2; i < size;) {
					const char c = value[i];
					if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
						i++;
						continue;
					}
					const int high = HexValue(c);
					if (high < 0) {
						return Failed(TextFailure::HEX_DIGIT, i);
					}
					if (i + 1 == size) {
						return Failed(TextFailure::ODD_DIGITS, i);
					}
					const int low = HexValue(value[i + 1]);
					if (low < 0) {
						return Failed(TextFailure::HEX_DIGIT, i + 1);
					}
					emit(static_cast<char>((high << 4) + low));
					i += 2;
				}
				bytes = written;
				return Parsed(size);
			}
			for (idx_t i = 0; i < size;) {
				if (value[i] != '\\') {
					emit(value[i]);
					i++;
					continue;
				}
				if (i + 1 < size && value[i + 1] == '\\') {
					emit('\\');
					i += 2;
					continue;
				}
				if (i + 3 >= size || !OctalDigit(value[i + 1], '3') || !OctalDigit(value[i + 2], '7') ||
				    !OctalDigit(value[i + 3], '7')) {
					return Failed(TextFailure::ESCAPE, i);
				}
				emit(static_cast<char>(((value[i + 1] - '0') << 6) | ((value[i + 2] - '0') << 3) |
				                       (value[i + 3] - '0')));
				i += 4;
			}
		} else {
			for (idx_t i = 0; i < size; i++) {
				const auto byte = static_cast<uint8_t>(value[i]);
				if (byte == '\\') {
					if (i + 3 >= size) {
						return Failed(TextFailure::UNTERMINATED, i);
					}
					const int high = HexValue(value[i + 2]);
					const int low = HexValue(value[i + 3]);
					if (value[i + 1] != 'x' || high < 0 || low < 0) {
						return Failed(TextFailure::ESCAPE, i);
					}
					emit(static_cast<char>((high << 4) + low));
					i += 3;
				} else if (byte <= 127) {
					emit(static_cast<char>(byte));
				} else {
					return Failed(TextFailure::NON_ASCII, i);
				}
			}
		}
		bytes = written;
		return Parsed(size);
	}

	template <class FORM, class T>
	[[gnu::noinline]] static TextParsed FloatSlow(const char *value, idx_t size, char separator, T &out) {
		const char *const end = value + size;
		if constexpr (JSON_FORM<FORM>) {
			const auto parsed = fast_float::from_chars(value, end, out, fast_float::chars_format::json);
			if (parsed.ptr != end || (parsed.ec != std::errc() && parsed.ec != std::errc::result_out_of_range)) {
				return Failed(TextFailure::SYNTAX, parsed.ptr - value);
			}
			if (parsed.ec == std::errc::result_out_of_range) {
				return Failed(TextFailure::RANGE, size);
			}
			return Parsed(size);
		} else if constexpr (POSTGRES_FORM<FORM>) {
			const fast_float::parse_options options(fast_float::chars_format::general |
			                                            fast_float::chars_format::allow_leading_plus |
			                                            fast_float::chars_format::skip_white_space,
			                                        separator);
			const auto parsed = fast_float::from_chars_advanced(value, end, out, options);
			const char *ptr = parsed.ptr;
			if (parsed.ec != std::errc() && parsed.ec != std::errc::result_out_of_range) {
				return Failed(TextFailure::SYNTAX, ptr - value);
			}
			while (ptr != end && StringUtil::CharacterIsSpace(*ptr)) {
				ptr++;
			}
			if (ptr != end) {
				return Failed(TextFailure::SYNTAX, ptr - value);
			}
			if (parsed.ec == std::errc::result_out_of_range) {
				return Failed(TextFailure::RANGE, parsed.ptr - value);
			}
			return Parsed(size);
		} else {
			constexpr bool STRICT = STRICT_FORM<FORM>;
			const char *ptr = value;
			while (ptr != end && StringUtil::CharacterIsSpace(*ptr)) {
				ptr++;
			}
			if (ptr == end) {
				return Failed(TextFailure::SYNTAX, size);
			}
			if (*ptr == '+') {
				if (STRICT) {
					return Failed(TextFailure::SYNTAX, ptr - value);
				}
				ptr++;
			}
			if (STRICT && LeadingZero(ptr, end - ptr)) {
				return Failed(TextFailure::SYNTAX, ptr + 1 - value);
			}
			const fast_float::parse_options options(fast_float::chars_format::general, separator);
			const auto parsed = fast_float::from_chars_advanced(ptr, end, out, options);
			const bool number = parsed.ec == std::errc() || parsed.ec == std::errc::result_out_of_range;
			const char *stop = parsed.ptr;
			if (number && !STRICT) {
				while (stop != end && StringUtil::CharacterIsSpace(*stop)) {
					stop++;
				}
			}
			if (number && stop == end) {
				return Parsed(size);
			}
			if (STRICT || !memchr(ptr, '_', static_cast<size_t>(end - ptr))) {
				return Failed(TextFailure::SYNTAX, stop - value);
			}
			string digits;
			digits.reserve(static_cast<size_t>(end - ptr));
			for (auto it = ptr; it != end; it++) {
				if (*it != '_') {
					digits += *it;
					continue;
				}
				if (it == ptr || it + 1 == end || !StringUtil::CharacterIsDigit(it[-1]) ||
				    !StringUtil::CharacterIsDigit(it[1])) {
					return Failed(TextFailure::SYNTAX, it - value);
				}
			}
			const auto stripped = FloatSlow<FORM, T>(digits.data(), digits.size(), separator, out);
			return stripped.Ok() ? Parsed(size) : Failed(stripped.failure, size);
		}
	}

	template <class T>
	[[gnu::noinline]] static TextParsed DecimalSlow(const char *value, idx_t size, char separator, uint8_t width,
	                                                uint8_t scale, T &out) {
		const bool parsed = separator == ',' ? TryDecimalStringCast<T, ','>(value, size, out, width, scale)
		                                     : TryDecimalStringCast<T>(value, size, out, width, scale);
		if (parsed) {
			return Parsed(size);
		}
		return Failed(DecimalSyntax(value, size, separator) ? TextFailure::RANGE : TextFailure::SYNTAX, size);
	}

	static TextParsed DateFailure(DateCastResult result, bool month_range, idx_t position) {
		if (result != DateCastResult::ERROR_RANGE) {
			return Failed(TextFailure::SYNTAX, position);
		}
		return Failed(month_range ? TextFailure::MONTH : TextFailure::RANGE, position);
	}

	static TextParsed TimestampFailure(TimestampCastResult result, bool month_range, idx_t size) {
		switch (result) {
		case TimestampCastResult::SUCCESS:
			return Parsed(size);
		case TimestampCastResult::STRICT_UTC:
			return Failed(TextFailure::OFFSET, size);
		case TimestampCastResult::ERROR_RANGE:
			return Failed(month_range ? TextFailure::MONTH : TextFailure::RANGE, size);
		default:
			return Failed(TextFailure::SYNTAX, size);
		}
	}

	static TextParsed DateEra(const char *value, idx_t size, date_t &out) {
		bool bc = false;
		idx_t length = size;
		if (!duckdb::Date::TryCutEra(value, length, bc) || !bc) {
			return Parsed(size);
		}
		const auto result = duckdb::Date::TryConvertToBC(out);
		return result == DateCastResult::SUCCESS ? Parsed(size) : DateFailure(result, false, size);
	}

	template <class FORM>
	[[gnu::noinline]] static TextParsed DateSlow(const char *value, idx_t size, date_t &out) {
		constexpr bool STRICT = STRICT_FORM<FORM>;
		idx_t pos = 0;
		bool special = false;
		bool month_range = false;
		const auto result = duckdb::Date::TryConvertDate(value, size, pos, out, special, STRICT, false, &month_range);
		const idx_t date_end = pos;
		if (result == DateCastResult::SUCCESS) {
			while (pos < size && StringUtil::CharacterIsSpace(value[pos])) {
				pos++;
			}
			if (pos == size) {
				return Parsed(size);
			}
		}
		if (STRICT || result != DateCastResult::SUCCESS) {
			return result == DateCastResult::SUCCESS ? Parsed(size) : DateFailure(result, month_range, pos);
		}
		timestamp_t timestamp;
		auto timestamp_result =
		    duckdb::Timestamp::TryConvertTimestamp(value, size, timestamp, false, nullptr, false, &month_range);
		if (timestamp_result == TimestampCastResult::SUCCESS) {
			return DateEra(value, size, out);
		}
		if (timestamp_result == TimestampCastResult::ERROR_RANGE) {
			string placeholder = "2000-01-01";
			placeholder.append(value + date_end, size - date_end);
			timestamp_result = duckdb::Timestamp::TryConvertTimestamp(placeholder.c_str(), placeholder.size(),
			                                                          timestamp, false, nullptr, false);
			if (timestamp_result == TimestampCastResult::SUCCESS) {
				return DateEra(value, size, out);
			}
		}
		if (timestamp_result != TimestampCastResult::ERROR_RANGE) {
			return Failed(TextFailure::SYNTAX, date_end);
		}
		return Failed(month_range ? TextFailure::MONTH : TextFailure::RANGE, date_end);
	}

	template <class FORM>
	[[gnu::noinline]] static TextParsed TimestampSlow(const char *value, idx_t size, timestamp_t &out) {
		bool month_range = false;
		return TimestampFailure(duckdb::Timestamp::TryConvertTimestamp(value, size, out, false, nullptr,
		                                                               TIMESTAMP_STRICT<FORM>, &month_range),
		                        month_range, size);
	}
};

} // namespace duckdb
