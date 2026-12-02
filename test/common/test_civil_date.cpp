#include "catch.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/types/civil_date.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"

#include <cstdio>
#include <random>

using namespace duckdb;

namespace {

string ReferenceDate(int32_t days) {
	int32_t year, month, day;
	Date::Convert(date_t(days), year, month, day);
	char text[32];
	snprintf(text, sizeof(text), "%04d-%02d-%02d", year, month, day);
	return text;
}

string ReferenceTimestamp(int64_t days, uint64_t time, uint64_t per_second, int digits) {
	const auto seconds = time / per_second;
	auto text = ReferenceDate(static_cast<int32_t>(days));
	char clock[64];
	snprintf(clock, sizeof(clock), " %02llu:%02llu:%02llu", static_cast<unsigned long long>(seconds / 3600),
	         static_cast<unsigned long long>(seconds / 60 % 60), static_cast<unsigned long long>(seconds % 60));
	text += clock;
	if (const auto fraction = time % per_second) {
		char digits_text[16];
		snprintf(digits_text, sizeof(digits_text), ".%0*llu", digits, static_cast<unsigned long long>(fraction));
		string part = digits_text;
		while (part.back() == '0') {
			part.pop_back();
		}
		text += part;
	}
	return text;
}

} // namespace

TEST_CASE("Civil dates round-trip through the calendar tables over their whole range", "[civil]") {
	constexpr int32_t min_days = -NumericLimits<int32_t>::Maximum() + 1;
	constexpr int32_t max_days = NumericLimits<int32_t>::Maximum() - 1;
	std::mt19937_64 rng(5);
	vector<int32_t> days = {min_days,
	                        min_days + 1,
	                        -CIVIL_FAST_RANGE - 1,
	                        -CIVIL_FAST_RANGE,
	                        -1,
	                        0,
	                        1,
	                        59,
	                        60,
	                        365,
	                        366,
	                        11016,
	                        11017,
	                        CIVIL_FOUR_DIGIT_MIN_DAYS,
	                        CIVIL_FOUR_DIGIT_MAX_DAYS,
	                        CIVIL_FAST_RANGE - 1,
	                        CIVIL_FAST_RANGE,
	                        max_days - 1,
	                        max_days};
	const auto range = uint64_t(int64_t(max_days) - min_days + 1);
	for (idx_t i = 0; i < 200000; i++) {
		days.push_back(static_cast<int32_t>(min_days + int64_t(rng() % range)));
	}
	for (int32_t d = -800000; d < 800000; d++) {
		days.push_back(d);
	}
	for (const auto d : days) {
		const auto civil = DaysToCivil(d);
		INFO("days " << d << " = " << civil.year << "-" << civil.month << "-" << civil.day);
		REQUIRE(Date::IsValid(civil.year, static_cast<int32_t>(civil.month), static_cast<int32_t>(civil.day)));
		REQUIRE(Date::FromDate(civil.year, static_cast<int32_t>(civil.month), static_cast<int32_t>(civil.day)).days ==
		        d);
	}
}

TEST_CASE("Dates and timestamps of four-digit years format like their fields", "[civil]") {
	std::mt19937_64 rng(9);
	const auto range = uint64_t(CIVIL_FOUR_DIGIT_MAX_DAYS) - CIVIL_FOUR_DIGIT_MIN_DAYS + 1;
	for (idx_t i = 0; i < 100000; i++) {
		const auto days = CIVIL_FOUR_DIGIT_MIN_DAYS + static_cast<int32_t>(rng() % range);
		char text[DateToStringCast::MAX_LENGTH];
		REQUIRE(string(text, DateToStringCast::Write(date_t(days), text)) == ReferenceDate(days));

		uint64_t micros = rng() % CIVIL_MICROS_PER_DAY;
		if (i % 3 == 0) {
			micros -= micros % 1000000;
		} else if (i % 3 == 1) {
			micros -= micros % 1000;
		}
		const auto timestamp = timestamp_t(int64_t(days) * CIVIL_MICROS_PER_DAY + int64_t(micros));
		char stamp[TimestampToStringCast::MAX_LENGTH];
		REQUIRE(string(stamp, TimestampToStringCast::Write(timestamp, stamp)) ==
		        ReferenceTimestamp(days, micros, 1000000, 6));

		const auto ns_days = static_cast<int32_t>(rng() % 213500) - 106750;
		uint64_t nanos = rng() % CIVIL_NANOS_PER_DAY;
		if (i % 4 == 0) {
			nanos -= nanos % 1000;
		}
		const auto timestamp_ns = timestamp_ns_t(int64_t(ns_days) * CIVIL_NANOS_PER_DAY + int64_t(nanos));
		REQUIRE(string(stamp, TimestampToStringCast::Write(timestamp_ns, stamp)) ==
		        ReferenceTimestamp(ns_days, nanos, 1000000000, 9));
	}
}
