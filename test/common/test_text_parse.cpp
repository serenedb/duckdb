#include "catch.hpp"
#include "duckdb/common/text_parse.hpp"

#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <string>

using namespace duckdb;

namespace {

struct Buffer {
	explicit Buffer(const std::string &text) : size(text.size()) {
		memset(bytes, 'x', sizeof(bytes));
		memcpy(bytes, text.data(), text.size());
	}
	const char *Limit() const {
		return bytes + sizeof(bytes);
	}
	char bytes[96];
	idx_t size;
};

template <class FORM, class T>
TextParsed ParseInteger(const std::string &text, T &out) {
	const Buffer buffer(text);
	return TextParse::Integer<FORM>(buffer.bytes, buffer.size, buffer.Limit(), out);
}

template <class FORM, class T>
TextParsed ParseFloat(const std::string &text, T &out, char separator = '.') {
	const Buffer buffer(text);
	return TextParse::Float<FORM>(buffer.bytes, buffer.size, buffer.Limit(), separator, out);
}

template <class FORM, class T>
void RequireInteger(const std::string &text, T expected) {
	INFO(text);
	T out = 0;
	REQUIRE(ParseInteger<FORM>(text, out).failure == TextFailure::NONE);
	REQUIRE(out == expected);
}

template <class FORM, class T>
void RequireIntegerFails(const std::string &text, TextFailure failure) {
	INFO(text);
	T out = 0;
	REQUIRE(ParseInteger<FORM>(text, out).failure == failure);
}

template <class FORM, class T>
void RequireFloat(const std::string &text, T expected) {
	INFO(text);
	T out = 0;
	REQUIRE(ParseFloat<FORM>(text, out).failure == TextFailure::NONE);
	REQUIRE(out == expected);
}

template <class FORM, class T>
void RequireFloatFails(const std::string &text, TextFailure failure) {
	INFO(text);
	T out = 0;
	REQUIRE(ParseFloat<FORM>(text, out).failure == failure);
}

using PG = TextForm::Postgres;
using DUCK = TextForm::DuckDB;
using STRICT = TextForm::DuckDBStrict;

} // namespace

TEST_CASE("Integers parse in DuckDB's form", "[text_parse]") {
	RequireInteger<DUCK, int32_t>("0", 0);
	RequireInteger<DUCK, int32_t>("-0", 0);
	RequireInteger<DUCK, int32_t>("+5", 5);
	RequireInteger<DUCK, int32_t>(" \t12\n ", 12);
	RequireInteger<DUCK, int32_t>("007", 7);
	RequireInteger<DUCK, int32_t>("1_000", 1000);
	RequireInteger<DUCK, int32_t>("0x1F", 31);
	RequireInteger<DUCK, int32_t>(" 0X1f", 31);
	RequireInteger<DUCK, int32_t>("0x1_F", 31);
	RequireInteger<DUCK, int32_t>("0b101", 5);
	RequireInteger<DUCK, int32_t>("1.4", 1);
	RequireInteger<DUCK, int32_t>("1.5", 2);
	RequireInteger<DUCK, int32_t>("-1.5", -2);
	RequireInteger<DUCK, int32_t>("1.", 1);
	RequireInteger<DUCK, int32_t>(".5", 1);
	RequireInteger<DUCK, int32_t>("1e3", 1000);
	RequireInteger<DUCK, int32_t>("1E3 ", 1000);
	RequireInteger<DUCK, int32_t>("1_000.5", 1001);
	RequireInteger<DUCK, int32_t>("2147483647", 2147483647);
	RequireInteger<DUCK, int32_t>("-2147483648", std::numeric_limits<int32_t>::min());
	RequireInteger<DUCK, int64_t>("9223372036854775807", std::numeric_limits<int64_t>::max());
	RequireInteger<DUCK, int64_t>("-9223372036854775808", std::numeric_limits<int64_t>::min());
	RequireInteger<DUCK, int8_t>("-128.4", -128);
	RequireInteger<DUCK, uint32_t>("-0", 0);
	RequireInteger<DUCK, uint32_t>("-00", 0);
	RequireInteger<DUCK, uint32_t>("4294967295", 4294967295U);
	RequireInteger<DUCK, uint64_t>("18446744073709551615", std::numeric_limits<uint64_t>::max());
	for (const std::string text :
	     {"",   " ",    "-",     "+",     "- ",    "+ ",   "_1",  "1_", "1__0", "1 2",  "1x",
	      "0x", "0x_1", "0x10 ", "-0x10", "+0x10", "0o17", "0b2", ".",  "e5",   "1_.5", "1 .5"}) {
		RequireIntegerFails<DUCK, int32_t>(text, TextFailure::SYNTAX);
	}
	RequireIntegerFails<DUCK, int32_t>("2147483648", TextFailure::RANGE);
	RequireIntegerFails<DUCK, int32_t>("-2147483649", TextFailure::RANGE);
	RequireIntegerFails<DUCK, int32_t>("0x80000000", TextFailure::RANGE);
	RequireIntegerFails<DUCK, int8_t>("1000.0", TextFailure::SYNTAX);
	RequireInteger<DUCK, int8_t>("1584.92e-2", 16);
	RequireIntegerFails<DUCK, int8_t>("-128.5", TextFailure::SYNTAX);
	RequireIntegerFails<DUCK, uint32_t>("-1", TextFailure::SYNTAX);
	RequireIntegerFails<DUCK, uint32_t>("-", TextFailure::SYNTAX);
	RequireIntegerFails<DUCK, uint32_t>("-0.0", TextFailure::SYNTAX);
	RequireIntegerFails<DUCK, uint32_t>("4294967296", TextFailure::RANGE);
}

TEST_CASE("Integers parse in DuckDB's strict form", "[text_parse]") {
	RequireInteger<STRICT, int32_t>("0", 0);
	RequireInteger<STRICT, int32_t>("-007", -7);
	RequireInteger<STRICT, int32_t>(" 12 ", 12);
	RequireInteger<STRICT, int32_t>("0x1F", 31);
	RequireInteger<STRICT, int32_t>("0x1_F", 31);
	for (const std::string text : {"+5", "007", "00", "1_000", "1.5", "1.", "1e3", "- "}) {
		RequireIntegerFails<STRICT, int32_t>(text, TextFailure::SYNTAX);
	}
	RequireIntegerFails<STRICT, int32_t>("2147483648", TextFailure::RANGE);
}

TEST_CASE("Integers parse in PostgreSQL's form", "[text_parse]") {
	RequireInteger<PG, int32_t>("+5", 5);
	RequireInteger<PG, int32_t>("\t 12 \r\n", 12);
	RequireInteger<PG, int32_t>("007", 7);
	RequireInteger<PG, int32_t>("0x1F", 31);
	RequireInteger<PG, int32_t>("-0x1F", -31);
	RequireInteger<PG, int32_t>("+0x1F ", 31);
	RequireInteger<PG, int32_t>("0o17", 15);
	RequireInteger<PG, int32_t>("0B101", 5);
	RequireInteger<PG, int32_t>("0x_1F", 31);
	RequireInteger<PG, int32_t>("1_000", 1000);
	RequireInteger<PG, int32_t>("-2147483648", std::numeric_limits<int32_t>::min());
	RequireInteger<PG, int64_t>("-0x8000000000000000", std::numeric_limits<int64_t>::min());
	RequireInteger<PG, int16_t>("-32768", -32768);
	RequireInteger<PG, uint32_t>("-0", 0);
	for (const std::string text :
	     {"", " ", "-", "- ", "_1", "1_", "1__0", "1.5", "1.", ".5", "1e3", "abc", "0x", "0x1G", "1 2", "0o8"}) {
		RequireIntegerFails<PG, int32_t>(text, TextFailure::SYNTAX);
	}
	RequireIntegerFails<PG, int32_t>("2147483648", TextFailure::RANGE);
	RequireIntegerFails<PG, int32_t>("-2147483649", TextFailure::RANGE);
	RequireIntegerFails<PG, int16_t>("32768", TextFailure::RANGE);
	RequireIntegerFails<PG, int64_t>("0x8000000000000000", TextFailure::RANGE);
	RequireIntegerFails<PG, int64_t>("99999999999999999999", TextFailure::RANGE);
	RequireIntegerFails<PG, uint32_t>("-1", TextFailure::RANGE);
}

TEST_CASE("An integer's fast and full parsers agree in every form", "[text_parse]") {
	std::mt19937_64 random(20261203);
	const std::string alphabet = "0000012345678999--+._ exXbBo";
	for (idx_t round = 0; round < 300000; round++) {
		std::string text;
		const idx_t length = random() % 20;
		for (idx_t i = 0; i < length; i++) {
			text += alphabet[random() % alphabet.size()];
		}
		const std::string padded = " " + text;
		INFO(text);
		int64_t fast = 0;
		int64_t full = 0;
		uint32_t fast_unsigned = 0;
		uint32_t full_unsigned = 0;
		REQUIRE(ParseInteger<PG>(text, fast).failure == ParseInteger<PG>(padded, full).failure);
		REQUIRE(fast == full);
		REQUIRE(ParseInteger<DUCK>(text, fast).Ok() == ParseInteger<DUCK>(padded, full).Ok());
		REQUIRE(fast == full);
		REQUIRE(ParseInteger<STRICT>(text, fast).Ok() == ParseInteger<STRICT>(padded, full).Ok());
		REQUIRE(fast == full);
		REQUIRE(ParseInteger<PG>(text, fast_unsigned).failure == ParseInteger<PG>(padded, full_unsigned).failure);
		REQUIRE(fast_unsigned == full_unsigned);
		REQUIRE(ParseInteger<DUCK>(text, fast_unsigned).Ok() == ParseInteger<DUCK>(padded, full_unsigned).Ok());
		REQUIRE(fast_unsigned == full_unsigned);
	}
}

TEST_CASE("Every 16-bit integer round-trips in every form", "[text_parse]") {
	for (int32_t value = std::numeric_limits<int16_t>::min(); value <= std::numeric_limits<int16_t>::max(); value++) {
		const auto text = std::to_string(value);
		RequireInteger<PG, int16_t>(text, static_cast<int16_t>(value));
		RequireInteger<DUCK, int16_t>(text, static_cast<int16_t>(value));
		RequireInteger<STRICT, int16_t>(text, static_cast<int16_t>(value));
	}
	RequireIntegerFails<PG, int16_t>("-32769", TextFailure::RANGE);
	RequireIntegerFails<DUCK, int16_t>("32768", TextFailure::RANGE);
}

TEST_CASE("Floats parse in every form", "[text_parse]") {
	RequireFloat<DUCK, double>("1.5", 1.5);
	RequireFloat<DUCK, double>("+1.5", 1.5);
	RequireFloat<DUCK, double>(" 1.5 ", 1.5);
	RequireFloat<DUCK, double>("1_000.5", 1000.5);
	RequireFloat<DUCK, double>("1.5e-3", 1.5e-3);
	RequireFloat<DUCK, double>("-inf", -std::numeric_limits<double>::infinity());
	RequireFloat<DUCK, double>("1e400", std::numeric_limits<double>::infinity());
	RequireFloat<DUCK, float>("0.25", 0.25F);
	for (const std::string text : {"", " ", "_1", "1__0", "1.5x", "1.5 _", "+-1x"}) {
		RequireFloatFails<DUCK, double>(text, TextFailure::SYNTAX);
	}

	RequireFloat<STRICT, double>(" 2.5", 2.5);
	RequireFloat<STRICT, double>("0.5", 0.5);
	for (const std::string text : {"+1.5", "01.5", "1.5 ", "1_0"}) {
		RequireFloatFails<STRICT, double>(text, TextFailure::SYNTAX);
	}

	RequireFloat<PG, double>("+1.5", 1.5);
	RequireFloat<PG, double>("  -2.5 \n", -2.5);
	RequireFloat<PG, double>("01.5", 1.5);
	RequireFloat<PG, double>("Infinity", std::numeric_limits<double>::infinity());
	RequireFloat<PG, double>("-Infinity", -std::numeric_limits<double>::infinity());
	RequireFloat<PG, double>("+inf", std::numeric_limits<double>::infinity());
	RequireFloat<PG, float>("3.5", 3.5F);
	double nan = 0;
	REQUIRE(ParseFloat<PG>("NaN", nan).Ok());
	REQUIRE(std::isnan(nan));
	for (const std::string text : {"", " ", "1_0", "1.5x", "+-1", "--1", "1 2"}) {
		RequireFloatFails<PG, double>(text, TextFailure::SYNTAX);
	}
	RequireFloatFails<PG, double>("1e400", TextFailure::RANGE);
	RequireFloatFails<PG, float>("1e40", TextFailure::RANGE);
	double comma = 0;
	REQUIRE(ParseFloat<DUCK>("1,25", comma, ',').Ok());
	REQUIRE(comma == 1.25);

	using JSON = TextForm::Json;
	RequireFloat<JSON, double>("-0.5e2", -50.0);
	RequireFloat<JSON, double>("123456789012345678901234567890", 123456789012345678901234567890.0);
	RequireFloat<JSON, double>("0", 0.0);
	for (const std::string text : {"", " 1", "1 ", "+1", "01", ".5", "1.", "inf", "NaN", "1_0"}) {
		RequireFloatFails<JSON, double>(text, TextFailure::SYNTAX);
	}
	RequireFloatFails<JSON, double>("1e400", TextFailure::RANGE);
}

TEST_CASE("A float's fast and full parsers agree in every form", "[text_parse]") {
	std::mt19937_64 random(42);
	const std::string alphabet = "00000123456789--+.e_";
	for (idx_t round = 0; round < 200000; round++) {
		std::string text;
		const idx_t length = random() % 18;
		for (idx_t i = 0; i < length; i++) {
			text += alphabet[random() % alphabet.size()];
		}
		const std::string padded = " " + text;
		INFO(text);
		double fast = 0;
		double full = 0;
		REQUIRE(ParseFloat<PG>(text, fast).Ok() == ParseFloat<PG>(padded, full).Ok());
		REQUIRE((std::isnan(fast) ? std::isnan(full) : fast == full));
		REQUIRE(ParseFloat<DUCK>(text, fast).Ok() == ParseFloat<DUCK>(padded, full).Ok());
		REQUIRE((std::isnan(fast) ? std::isnan(full) : fast == full));
		REQUIRE(ParseFloat<STRICT>(text, fast).Ok() == ParseFloat<STRICT>(padded, full).Ok());
		REQUIRE((std::isnan(fast) ? std::isnan(full) : fast == full));
	}
}

TEST_CASE("Decimals parse with or without the fast path", "[text_parse]") {
	const auto parse = [](const std::string &text, uint32_t width, uint32_t scale, int64_t &out, char separator) {
		const Buffer buffer(text);
		return TextParse::Decimal(buffer.bytes, buffer.size, buffer.Limit(), separator, width, scale, out).Ok();
	};
	int64_t out = 0;
	REQUIRE(parse("1.25", 4, 2, out, '.'));
	REQUIRE(out == 125);
	REQUIRE(parse("-0.5", 4, 2, out, '.'));
	REQUIRE(out == -50);
	REQUIRE(parse("12.345", 4, 2, out, '.'));
	REQUIRE(out == 1235);
	REQUIRE(parse(" 007.5 ", 4, 1, out, '.'));
	REQUIRE(out == 75);
	REQUIRE(parse("1e2", 5, 1, out, '.'));
	REQUIRE(out == 1000);
	REQUIRE(parse("1,5", 4, 2, out, ','));
	REQUIRE(out == 150);
	REQUIRE(parse("99999999999999.9999", 18, 4, out, '.'));
	REQUIRE(out == 999999999999999999LL);
	REQUIRE(parse("1234567e-3", 5, 0, out, '.'));
	REQUIRE(out == 1235);
	REQUIRE(parse("-0.00012345678e6", 6, 2, out, '.'));
	REQUIRE(out == -12346);
	REQUIRE(parse("0.6", 1, 0, out, '.'));
	REQUIRE(out == 1);
	REQUIRE(parse("0.06", 1, 0, out, '.'));
	REQUIRE(out == 0);
	REQUIRE(parse("99.9949999999999999999999999999999999999999999999999999", 4, 2, out, '.'));
	REQUIRE(out == 9999);
	REQUIRE(parse("0.1499999999999999999999999999999999999999999999999999999e1", 2, 0, out, '.'));
	REQUIRE(out == 1);
	REQUIRE(!parse("123.4", 4, 2, out, '.'));
	REQUIRE(!parse("1.2.3", 4, 2, out, '.'));
	REQUIRE(!parse("", 4, 2, out, '.'));
	const auto failure = [](const std::string &text, uint32_t width, uint32_t scale) {
		const Buffer buffer(text);
		int32_t value;
		return TextParse::Decimal(buffer.bytes, buffer.size, buffer.Limit(), '.', width, scale, value).failure;
	};
	REQUIRE(failure("123.4", 4, 2) == TextFailure::RANGE);
	REQUIRE(failure(" -1e9 ", 9, 0) == TextFailure::RANGE);
	REQUIRE(failure("1_000.5", 3, 0) == TextFailure::RANGE);
	REQUIRE(failure("abc", 4, 2) == TextFailure::SYNTAX);
	REQUIRE(failure("1.2.3", 4, 2) == TextFailure::SYNTAX);
	REQUIRE(failure("0x10", 4, 2) == TextFailure::SYNTAX);
	REQUIRE(failure("_1", 4, 2) == TextFailure::SYNTAX);
	REQUIRE(failure("", 4, 2) == TextFailure::SYNTAX);
	REQUIRE(failure("- ", 4, 2) == TextFailure::SYNTAX);
	REQUIRE(failure("1e- ", 4, 2) == TextFailure::SYNTAX);
	REQUIRE(failure("99.995", 4, 2) == TextFailure::RANGE);
	REQUIRE(failure("99.5", 2, 0) == TextFailure::RANGE);
	hugeint_t wide;
	const Buffer buffer("-12345678901234567890.5");
	REQUIRE(TextParse::Decimal(buffer.bytes, buffer.size, buffer.Limit(), '.', 30, 1, wide).Ok());
	REQUIRE(wide == -(hugeint_t(1234567890123456789LL) * hugeint_t(100) + hugeint_t(5)));
}

TEST_CASE("Dates parse in every form", "[text_parse]") {
	const auto parse = [](const std::string &text, auto form, date_t &out) {
		const Buffer buffer(text);
		return TextParse::Date<decltype(form)>(buffer.bytes, buffer.size, out);
	};
	date_t out;
	date_t expected = Date::FromDate(2024, 2, 29);
	for (const std::string text : {"2024-02-29", " 2024-02-29 ", "2024-02-29 10:00:00", "2024-02-29T23:59:59.5"}) {
		INFO(text);
		REQUIRE(parse(text, PG(), out).Ok());
		REQUIRE(out == expected);
		REQUIRE(parse(text, DUCK(), out).Ok());
		REQUIRE(out == expected);
	}
	REQUIRE(parse("2024-02-29", STRICT(), out).Ok());
	REQUIRE(out == expected);
	REQUIRE(parse("2024-02-29 10:00:00", STRICT(), out).failure == TextFailure::SYNTAX);
	REQUIRE(parse("2023-02-29", PG(), out).failure == TextFailure::RANGE);
	REQUIRE(parse("2100-02-29", DUCK(), out).failure == TextFailure::RANGE);
	REQUIRE(parse("2000-02-29", DUCK(), out).Ok());
	REQUIRE(parse("2024-02-29 garbage", DUCK(), out).failure == TextFailure::SYNTAX);
	REQUIRE(parse("garbage", PG(), out).failure == TextFailure::SYNTAX);
	REQUIRE(parse("infinity", PG(), out).Ok());
	REQUIRE(out == date_t::infinity());
	REQUIRE(parse("-infinity", DUCK(), out).Ok());
	REQUIRE(out == date_t::ninfinity());
}

TEST_CASE("Timestamps and times parse in every form", "[text_parse]") {
	const auto parse = [](const std::string &text, auto form, timestamp_t &out) {
		const Buffer buffer(text);
		return TextParse::Timestamp<decltype(form)>(buffer.bytes, buffer.size, out);
	};
	timestamp_t out;
	const auto expected = Timestamp::FromDatetime(Date::FromDate(2024, 2, 29), Time::FromTime(23, 59, 59, 500000));
	for (const std::string text : {"2024-02-29 23:59:59.5", "2024-02-29T23:59:59.500000"}) {
		INFO(text);
		REQUIRE(parse(text, PG(), out).Ok());
		REQUIRE(out == expected);
		REQUIRE(parse(text, DUCK(), out).Ok());
		REQUIRE(out == expected);
		REQUIRE(parse(text, STRICT(), out).Ok());
		REQUIRE(out == expected);
	}
	REQUIRE(parse("2024-02-29 23:59:59.5+00", DUCK(), out).Ok());
	REQUIRE(parse("2024-02-29 23:59:59.5+00", STRICT(), out).failure == TextFailure::OFFSET);
	REQUIRE(parse("2024-02-29 23:59:59.5+00", PG(), out).failure == TextFailure::OFFSET);
	REQUIRE(out == expected);
	REQUIRE(parse("2023-02-29 10:00:00", PG(), out).failure == TextFailure::RANGE);
	REQUIRE(parse("2024-02-29 25:00:00", DUCK(), out).failure != TextFailure::NONE);
	REQUIRE(parse("infinity", PG(), out).Ok());
	REQUIRE(out == timestamp_t::infinity());

	const auto time = [](const std::string &text, auto form, dtime_t &value) {
		const Buffer buffer(text);
		return TextParse::Time<decltype(form)>(buffer.bytes, buffer.size, value);
	};
	dtime_t clock;
	REQUIRE(time("10:11:12.5", PG(), clock).Ok());
	REQUIRE(clock == Time::FromTime(10, 11, 12, 500000));
	REQUIRE(time("10:11:12.5+02", PG(), clock).Ok());
	REQUIRE(clock == Time::FromTime(10, 11, 12, 500000));
	REQUIRE(time("10:11:12", DUCK(), clock).Ok());
	REQUIRE(clock == Time::FromTime(10, 11, 12, 0));
	REQUIRE(time("10:61:00", DUCK(), clock).failure == TextFailure::SYNTAX);
	REQUIRE(time("garbage", PG(), clock).failure == TextFailure::SYNTAX);
}

TEST_CASE("Out-of-range months report their own failure", "[text_parse]") {
	const auto date = [](const std::string &text, auto form) {
		const Buffer buffer(text);
		date_t out;
		return TextParse::Date<decltype(form)>(buffer.bytes, buffer.size, out).failure;
	};
	const auto timestamp = [](const std::string &text, auto form) {
		const Buffer buffer(text);
		timestamp_t out;
		return TextParse::Timestamp<decltype(form)>(buffer.bytes, buffer.size, out).failure;
	};
	REQUIRE(date("2024-00-01", PG()) == TextFailure::MONTH);
	REQUIRE(date("2024-13-01", DUCK()) == TextFailure::MONTH);
	REQUIRE(date("2024-13-01", STRICT()) == TextFailure::MONTH);
	REQUIRE(date("2024-02-30", PG()) == TextFailure::RANGE);
	REQUIRE(date("2024-02", PG()) == TextFailure::SYNTAX);
	REQUIRE(date("2024-13-01 10:00:00", PG()) == TextFailure::MONTH);
	REQUIRE(timestamp("2024-13-01 10:00:00", PG()) == TextFailure::MONTH);
	REQUIRE(timestamp("2024-02-30 10:00:00", DUCK()) == TextFailure::RANGE);
	REQUIRE(timestamp("2024-02-28 10:00:00", DUCK()) == TextFailure::NONE);
}

TEST_CASE("Wide integers parse in every form", "[text_parse]") {
	const auto max = NumericLimits<hugeint_t>::Maximum();
	const auto min = NumericLimits<hugeint_t>::Minimum();
	RequireInteger<PG, hugeint_t>("170141183460469231731687303715884105727", max);
	RequireInteger<DUCK, hugeint_t>("-170141183460469231731687303715884105728", min);
	RequireInteger<STRICT, hugeint_t>("-170141183460469231731687303715884105728", min);
	RequireInteger<PG, hugeint_t>(" +0x7F ", hugeint_t(127));
	RequireInteger<PG, hugeint_t>("-1_000", hugeint_t(-1000));
	RequireInteger<DUCK, hugeint_t>("12", hugeint_t(12));
	RequireInteger<DUCK, hugeint_t>("1.5", hugeint_t(2));
	RequireInteger<DUCK, hugeint_t>("1e20", hugeint_t(100000000000000000LL) * hugeint_t(1000));
	RequireInteger<DUCK, uhugeint_t>("340282366920938463463374607431768211455", NumericLimits<uhugeint_t>::Maximum());
	RequireInteger<DUCK, uhugeint_t>("-0", uhugeint_t(0));
	RequireIntegerFails<PG, hugeint_t>("170141183460469231731687303715884105728", TextFailure::RANGE);
	RequireIntegerFails<PG, hugeint_t>("-170141183460469231731687303715884105729", TextFailure::RANGE);
	RequireIntegerFails<DUCK, uhugeint_t>("340282366920938463463374607431768211456", TextFailure::RANGE);
	RequireIntegerFails<PG, uhugeint_t>("-1", TextFailure::RANGE);
	RequireIntegerFails<STRICT, hugeint_t>("1.5", TextFailure::SYNTAX);
	RequireIntegerFails<PG, hugeint_t>("1.5", TextFailure::SYNTAX);
	RequireIntegerFails<PG, hugeint_t>("abc", TextFailure::SYNTAX);
}

TEST_CASE("Prefix parsers stop after the number", "[text_parse]") {
	const auto integer = [](const std::string &text, int64_t &out) {
		return TextParse::IntegerPrefix(text.data(), text.size(), out);
	};
	int64_t value = 0;
	auto parsed = integer("  -42,7)", value);
	REQUIRE(parsed.Ok());
	REQUIRE(value == -42);
	REQUIRE(parsed.position == 5);
	parsed = integer("+7 8", value);
	REQUIRE(parsed.Ok());
	REQUIRE(value == 7);
	REQUIRE(parsed.position == 2);
	REQUIRE(integer("0x10", value).position == 1);
	REQUIRE(value == 0);
	REQUIRE(integer("1_0", value).position == 1);
	REQUIRE(integer(",", value).failure == TextFailure::SYNTAX);
	REQUIRE(integer("", value).failure == TextFailure::SYNTAX);
	parsed = integer("99999999999999999999,", value);
	REQUIRE(parsed.failure == TextFailure::RANGE);
	REQUIRE(parsed.position == 20);
	int16_t small = 0;
	REQUIRE(TextParse::IntegerPrefix("-32768 1", 8, small).Ok());
	REQUIRE(small == -32768);
	REQUIRE(TextParse::IntegerPrefix("32768", 5, small).failure == TextFailure::RANGE);
	uint16_t offset = 0;
	REQUIRE(TextParse::IntegerPrefix("-0)", 3, offset).Ok());
	REQUIRE(TextParse::IntegerPrefix("-1)", 3, offset).failure == TextFailure::RANGE);

	const auto real = [](const std::string &text, double &out) {
		return TextParse::FloatPrefix(text.data(), text.size(), out);
	};
	double number = 0;
	parsed = real("1.5,2", number);
	REQUIRE(parsed.Ok());
	REQUIRE(number == 1.5);
	REQUIRE(parsed.position == 3);
	parsed = real("+2e3)", number);
	REQUIRE(parsed.Ok());
	REQUIRE(number == 2000);
	REQUIRE(parsed.position == 4);
	parsed = real("-Infinity ", number);
	REQUIRE(parsed.Ok());
	REQUIRE(number == -std::numeric_limits<double>::infinity());
	parsed = real("1e400,", number);
	REQUIRE(parsed.failure == TextFailure::RANGE);
	REQUIRE(parsed.position == 5);
	REQUIRE(real("x", number).failure == TextFailure::SYNTAX);
}

TEST_CASE("Blob text parses in the PostgreSQL and DuckDB forms", "[text_parse]") {
	const auto pg = [](const std::string &text, std::string &out) {
		out.assign(TextParse::BlobCapacity<PG>(text.data(), text.size()), '\0');
		idx_t written = 0;
		const auto parsed = TextParse::Blob<PG>(text.data(), text.size(), &out[0], written);
		out.resize(parsed.Ok() ? written : 0);
		return parsed;
	};
	const auto duck = [](const std::string &text, std::string &out) {
		idx_t bytes = 0;
		const auto sized = TextParse::BlobSize<DUCK>(text.data(), text.size(), bytes);
		if (!sized.Ok()) {
			return sized;
		}
		out.assign(bytes, '\0');
		idx_t written = 0;
		const auto parsed = TextParse::Blob<DUCK>(text.data(), text.size(), &out[0], written);
		REQUIRE(written == bytes);
		return parsed;
	};
	std::string out;
	REQUIRE(pg("\\x41 42\n4a", out).Ok());
	REQUIRE(out == "ABJ");
	REQUIRE(pg("\\x", out).Ok());
	REQUIRE(out.empty());
	REQUIRE(pg("a\\\\b\\101\\377", out).Ok());
	REQUIRE(out == std::string("a\\bA\xff"));
	auto parsed = pg("\\x4G", out);
	REQUIRE(parsed.failure == TextFailure::HEX_DIGIT);
	REQUIRE(parsed.position == 3);
	parsed = pg("\\x41 z", out);
	REQUIRE(parsed.failure == TextFailure::HEX_DIGIT);
	REQUIRE(parsed.position == 5);
	parsed = pg("\\x414", out);
	REQUIRE(parsed.failure == TextFailure::ODD_DIGITS);
	REQUIRE(parsed.position == 4);
	REQUIRE(pg("a\\9", out).failure == TextFailure::ESCAPE);
	REQUIRE(pg("\\400", out).failure == TextFailure::ESCAPE);
	REQUIRE(pg("\\08", out).failure == TextFailure::ESCAPE);

	REQUIRE(duck("a\\x41\\xFFz", out).Ok());
	REQUIRE(out == std::string("aA\xffz"));
	REQUIRE(duck("\\\\x41", out).failure == TextFailure::ESCAPE);
	parsed = duck("ab\\x4", out);
	REQUIRE(parsed.failure == TextFailure::UNTERMINATED);
	REQUIRE(parsed.position == 2);
	parsed = duck("a\\xZZ", out);
	REQUIRE(parsed.failure == TextFailure::ESCAPE);
	REQUIRE(parsed.position == 1);
	parsed = duck("a\xc3\xa9", out);
	REQUIRE(parsed.failure == TextFailure::NON_ASCII);
	REQUIRE(parsed.position == 1);
}

TEST_CASE("Nanosecond times and coarse timestamps parse through the same cores", "[text_parse]") {
	const Buffer time("10:11:12.123456789+02");
	dtime_ns_t nanos;
	REQUIRE(TextParse::Time<PG>(time.bytes, time.size, nanos).Ok());
	REQUIRE(nanos.value == (((10 * 60 + 11) * 60 + 12) * 1000000000LL + 123456789));
	REQUIRE(TextParse::Time<DUCK>(time.bytes, time.size, nanos).Ok());
	const Buffer midnight("24:00:00");
	REQUIRE(TextParse::Time<DUCK>(midnight.bytes, midnight.size, nanos).Ok());
	REQUIRE(nanos.value == 24 * 60 * 60 * 1000000000LL);
	const Buffer past_midnight("24:00:00.000000001");
	REQUIRE(!TextParse::Time<DUCK>(past_midnight.bytes, past_midnight.size, nanos).Ok());
	REQUIRE(!TextParse::Time<PG>(past_midnight.bytes, past_midnight.size, nanos).Ok());
	const Buffer stamp("2024-02-29 23:59:59.987654321");
	timestamp_ns_t ns;
	REQUIRE(TextParse::Timestamp<PG>(stamp.bytes, stamp.size, ns).Ok());
	REQUIRE(ns.value % 1000000000LL == 987654321);
	timestamp_ms_t ms;
	REQUIRE(TextParse::Timestamp<DUCK>(stamp.bytes, stamp.size, ms).Ok());
	timestamp_sec_t sec;
	REQUIRE(TextParse::Timestamp<STRICT>(stamp.bytes, stamp.size, sec).Ok());
	REQUIRE((ms.value + 500) / 1000 == sec.value);
}
