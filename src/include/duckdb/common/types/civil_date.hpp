//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/types/civil_date.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/likely.hpp"
#include "duckdb/common/typedefs.hpp"
#include "fmt/format.h"

#include <cstdint>
#include <cstring>

namespace duckdb {

struct CivilDate {
	int32_t year;
	uint32_t month;
	uint32_t day;
};

//! The 32-bit conversion is valid for days in [-CIVIL_FAST_RANGE, CIVIL_FAST_RANGE) (roughly +/- 1.4 million years)
static constexpr int32_t CIVIL_FAST_RANGE = 536000000;
static constexpr int32_t CIVIL_FOUR_DIGIT_MIN_DAYS = -719162;
static constexpr int32_t CIVIL_FOUR_DIGIT_MAX_DAYS = 2932896;
static constexpr int64_t CIVIL_MICROS_PER_DAY = 86400000000;
static constexpr int64_t CIVIL_NANOS_PER_DAY = CIVIL_MICROS_PER_DAY * 1000;
static constexpr idx_t CIVIL_TIMESTAMP_MAX_LENGTH = sizeof("9999-12-31 23:59:59.999999999") - 1;

//! Days since 1970-01-01 to a civil date, using the Euclidean affine functions of Neri & Schneider (2022).
//! The computation uses a calendar that starts on March 1st, so January and February belong to the previous year.
//! ERA_SHIFT (in 400-year eras) makes the shifted day number non-negative and keeps 4 * N + 3 in range.
template <class UINT, uint64_t ERA_SHIFT>
constexpr CivilDate ShiftedDaysToCivil(int32_t days) noexcept {
	constexpr UINT DAY_SHIFT = 719468 + 146097 * ERA_SHIFT;
	const UINT n1 = 4 * (static_cast<UINT>(static_cast<int64_t>(days)) + DAY_SHIFT) + 3;
	const UINT century = n1 / 146097;
	const uint32_t n2 = 4 * (static_cast<uint32_t>(n1 % 146097) / 4) + 3;
	const uint64_t p2 = uint64_t {2939745} * n2;
	const uint32_t year_of_century = static_cast<uint32_t>(p2 >> 32);
	const uint32_t day_of_year = static_cast<uint32_t>(p2) / 2939745 / 4;
	const uint32_t n3 = 2141 * day_of_year + 197913;
	const uint32_t month = n3 >> 16;
	const uint32_t day = (n3 & 0xFFFF) / 2141;
	const uint32_t jan_feb = day_of_year >= 306;
	return {static_cast<int32_t>(static_cast<int64_t>(100 * century + year_of_century + jan_feb) -
	                             static_cast<int64_t>(400 * ERA_SHIFT)),
	        jan_feb ? month - 12 : month, day + 1};
}

constexpr CivilDate DaysToCivilFast(int32_t days) noexcept {
	return ShiftedDaysToCivil<uint32_t, 3670>(days);
}

constexpr CivilDate DaysToCivil(int32_t days) noexcept {
	if (DUCKDB_LIKELY(static_cast<uint32_t>(days) + static_cast<uint32_t>(CIVIL_FAST_RANGE) <
	                  static_cast<uint32_t>(2 * CIVIL_FAST_RANGE))) {
		return DaysToCivilFast(days);
	}
	return ShiftedDaysToCivil<uint64_t, 14704>(days);
}

inline char *WriteDigitPair(char *out, uint32_t value) {
	memcpy(out, fmt::detail::digits2(value), 2);
	return out + 2;
}

inline idx_t WriteCivilDate(char *out, uint32_t year, uint32_t month, uint32_t day) {
	WriteDigitPair(out, year / 100);
	WriteDigitPair(out + 2, year % 100);
	out[4] = '-';
	WriteDigitPair(out + 5, month);
	out[7] = '-';
	WriteDigitPair(out + 8, day);
	return 10;
}

inline idx_t FormatCivilDate(char *out, int32_t days) {
	const auto date = DaysToCivilFast(days);
	return WriteCivilDate(out, static_cast<uint32_t>(date.year), date.month, date.day);
}

template <int64_t PER_DAY>
constexpr void SplitCivilDays(int64_t value, int64_t offset, int64_t &days, int64_t &time) {
	days = value / PER_DAY;
	time = value % PER_DAY;
	if (time < 0) {
		time += PER_DAY;
		--days;
	}
	time += offset;
	if (time >= PER_DAY) {
		time -= PER_DAY;
		++days;
	} else if (time < 0) {
		time += PER_DAY;
		--days;
	}
}

//! A timestamp of a four-digit year as text, its fraction without trailing zeros; 0 outside those years
template <uint32_t FRACTION_DIGITS>
idx_t FormatCivilTimestamp(char *out, int64_t days, uint64_t time) {
	constexpr uint64_t PER_SECOND = FRACTION_DIGITS == 9 ? 1000000000 : 1000000;
	if (days < CIVIL_FOUR_DIGIT_MIN_DAYS || days > CIVIL_FOUR_DIGIT_MAX_DAYS) {
		return 0;
	}
	FormatCivilDate(out, static_cast<int32_t>(days));
	out[10] = ' ';
	const auto seconds = static_cast<uint32_t>(time / PER_SECOND);
	auto fraction = time % PER_SECOND;
	WriteDigitPair(out + 11, seconds / 3600);
	out[13] = ':';
	WriteDigitPair(out + 14, seconds / 60 % 60);
	out[16] = ':';
	WriteDigitPair(out + 17, seconds % 60);
	if (fraction == 0) {
		return 19;
	}
	out[19] = '.';
	char *digits = out + 20;
	if constexpr (FRACTION_DIGITS == 9) {
		*digits++ = static_cast<char>('0' + fraction / 100000000);
		fraction %= 100000000;
		digits = WriteDigitPair(digits, static_cast<uint32_t>(fraction / 1000000));
		fraction %= 1000000;
	}
	WriteDigitPair(digits, static_cast<uint32_t>(fraction / 10000));
	WriteDigitPair(digits + 2, static_cast<uint32_t>(fraction / 100 % 100));
	WriteDigitPair(digits + 4, static_cast<uint32_t>(fraction % 100));
	idx_t size = 20 + FRACTION_DIGITS;
	while (out[size - 1] == '0') {
		--size;
	}
	return size;
}

inline idx_t FormatCivilMicros(char *out, int64_t micros) {
	int64_t days;
	int64_t time;
	SplitCivilDays<CIVIL_MICROS_PER_DAY>(micros, 0, days, time);
	return FormatCivilTimestamp<6>(out, days, static_cast<uint64_t>(time));
}

} // namespace duckdb
