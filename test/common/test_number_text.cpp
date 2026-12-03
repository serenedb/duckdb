#include "catch.hpp"
#include "duckdb/common/number_text.hpp"

#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace duckdb;

namespace {

std::vector<uint64_t> EdgeValues() {
	std::vector<uint64_t> values {0, 1, 9, std::numeric_limits<uint64_t>::max(),
	                              std::numeric_limits<uint64_t>::max() - 1};
	uint64_t power = 1;
	for (int digits = 0; digits < 20; digits++) {
		for (uint64_t delta = 0; delta < 3; delta++) {
			values.push_back(power + delta);
			values.push_back(power - delta);
		}
		power *= 10;
	}
	for (int bit = 0; bit < 64; bit++) {
		values.push_back(uint64_t(1) << bit);
		values.push_back((uint64_t(1) << bit) - 1);
	}
	std::mt19937_64 rng(7);
	for (int i = 0; i < 200000; i++) {
		values.push_back(rng() >> (rng() % 64));
	}
	return values;
}

std::string Expected(uint64_t value) {
	char buffer[32];
	return std::string(buffer, std::to_chars(buffer, buffer + sizeof(buffer), value).ptr);
}

std::string Expected(int64_t value) {
	char buffer[32];
	return std::string(buffer, std::to_chars(buffer, buffer + sizeof(buffer), value).ptr);
}

template <class ARCH>
void CheckIntegers() {
	char buffer[NumberText::SLACK];
	for (auto value : EdgeValues()) {
		REQUIRE(std::string(buffer, ARCH::WriteUnsigned(value, buffer)) == Expected(value));
		const auto signed_value = static_cast<int64_t>(value);
		REQUIRE(std::string(buffer, ARCH::WriteSigned(signed_value, buffer)) == Expected(signed_value));
	}
}

} // namespace

TEST_CASE("Every integer writer prints what std::to_chars prints", "[formats]") {
	CheckIntegers<NumberText::Portable>();
#if defined(__x86_64__)
	if (NumberText::HasIfma()) {
		CheckIntegers<NumberText::Ifma>();
	}
#endif
	char buffer[NumberText::SLACK];
	for (auto value : EdgeValues()) {
		REQUIRE(std::string(buffer, NumberText::WriteUnsigned(value, buffer)) == Expected(value));
		const auto signed_value = static_cast<int64_t>(value);
		REQUIRE(std::string(buffer, NumberText::WriteSigned(signed_value, buffer)) == Expected(signed_value));
	}
}

template <class FORM, class T>
void CheckFloatRoundTrip(T value) {
	char buffer[NumberText::SLACK];
	const std::string text(buffer, NumberText::WriteFloat<FORM>(value, buffer));
	T parsed;
	const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
	REQUIRE(result.ec == std::errc());
	REQUIRE(result.ptr == text.data() + text.size());
	REQUIRE(parsed == value);
}

template <class FORM, class T>
std::string FloatText(T value) {
	char buffer[NumberText::SLACK];
	return std::string(buffer, NumberText::WriteFloat<FORM>(value, buffer));
}

TEST_CASE("Every float layout writes its own notation", "[formats]") {
	const double inf = std::numeric_limits<double>::infinity();
	const double nan = std::numeric_limits<double>::quiet_NaN();
	REQUIRE(FloatText<NumberText::Postgres>(1.0) == "1");
	REQUIRE(FloatText<NumberText::Postgres>(0.1) == "0.1");
	REQUIRE(FloatText<NumberText::Postgres>(0.0001) == "0.0001");
	REQUIRE(FloatText<NumberText::Postgres>(1.5e-5) == "1.5e-05");
	REQUIRE(FloatText<NumberText::Postgres>(1e-7) == "1e-07");
	REQUIRE(FloatText<NumberText::Postgres>(123456789012345.0) == "123456789012345");
	REQUIRE(FloatText<NumberText::Postgres>(1e15) == "1e+15");
	REQUIRE(FloatText<NumberText::Postgres>(1e20) == "1e+20");
	REQUIRE(FloatText<NumberText::Postgres>(1.25e300) == "1.25e+300");
	REQUIRE(FloatText<NumberText::Postgres>(-0.0) == "-0");
	REQUIRE(FloatText<NumberText::Postgres>(nan) == "NaN");
	REQUIRE(FloatText<NumberText::Postgres>(inf) == "Infinity");
	REQUIRE(FloatText<NumberText::Postgres>(-inf) == "-Infinity");
	REQUIRE(FloatText<NumberText::Postgres>(0.1f) == "0.1");
	REQUIRE(FloatText<NumberText::Postgres>(123456.5f) == "123456.5");
	REQUIRE(FloatText<NumberText::Postgres>(1e6f) == "1e+06");
	REQUIRE(FloatText<NumberText::Postgres>(16777216.0f) == "1.6777216e+07");
	REQUIRE(FloatText<NumberText::DuckDB>(1.0) == "1");
	REQUIRE(FloatText<NumberText::DuckDB>(0.0001) == "0.0001");
	REQUIRE(FloatText<NumberText::DuckDB>(1e-5) == "1e-05");
	REQUIRE(FloatText<NumberText::DuckDB>(1234567890123456.0) == "1234567890123456");
	REQUIRE(FloatText<NumberText::DuckDB>(1e16) == "1e+16");
	REQUIRE(FloatText<NumberText::DuckDB>(-0.0) == "-0");
	REQUIRE(FloatText<NumberText::DuckDB>(nan) == "nan");
	REQUIRE(FloatText<NumberText::DuckDB>(-inf) == "-inf");
	REQUIRE(FloatText<NumberText::DuckDB>(1234567.0f) == "1234567");
	REQUIRE(FloatText<NumberText::DuckDB>(1e7f) == "1e+07");
	REQUIRE(FloatText<NumberText::Json>(1.0) == "1.0");
	REQUIRE(FloatText<NumberText::Json>(-0.0) == "-0.0");
	REQUIRE(FloatText<NumberText::Json>(0.000001) == "0.000001");
	REQUIRE(FloatText<NumberText::Json>(1e-7) == "1e-7");
	REQUIRE(FloatText<NumberText::Json>(1e20) == "100000000000000000000.0");
	REQUIRE(FloatText<NumberText::Json>(1e21) == "1e21");
	REQUIRE(FloatText<NumberText::Json>(1.5e300) == "1.5e300");
	REQUIRE(FloatText<NumberText::Json>(nan) == "NaN");
	REQUIRE(FloatText<NumberText::Json>(-inf) == "-Infinity");
}

TEST_CASE("Every float layout round trips", "[formats]") {
	std::mt19937_64 rng(11);
	for (int i = 0; i < 100000; i++) {
		double value;
		const uint64_t bits = rng();
		memcpy(&value, &bits, sizeof(value));
		if (!std::isfinite(value)) {
			continue;
		}
		CheckFloatRoundTrip<NumberText::Postgres>(value);
		CheckFloatRoundTrip<NumberText::DuckDB>(value);
		CheckFloatRoundTrip<NumberText::Json>(value);
		const auto single = static_cast<float>(value);
		if (std::isfinite(single)) {
			CheckFloatRoundTrip<NumberText::Postgres>(single);
			CheckFloatRoundTrip<NumberText::DuckDB>(single);
		}
	}
}
