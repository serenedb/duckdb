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
	RequireIntegerFails<DUCK, int8_t>("1000.0", TextFailure::RANGE);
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
	const auto parse = [](const std::string &text, uint8_t width, uint8_t scale, int64_t &out, char separator) {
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
	REQUIRE(!parse("123.4", 4, 2, out, '.'));
	REQUIRE(!parse("1.2.3", 4, 2, out, '.'));
	REQUIRE(!parse("", 4, 2, out, '.'));
	const auto failure = [](const std::string &text, uint8_t width, uint8_t scale) {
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
