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

TEST_CASE("Shortest decimals round trip", "[formats]") {
	std::mt19937_64 rng(11);
	for (int i = 0; i < 100000; i++) {
		double value;
		const uint64_t bits = rng() & ~(uint64_t(1) << 63);
		memcpy(&value, &bits, sizeof(value));
		if (!std::isfinite(value) || value == 0) {
			continue;
		}
		const auto decimal = NumberText::Shortest(value);
		const auto text = std::to_string(decimal.significand) + "e" + std::to_string(decimal.exponent);
		double parsed;
		std::from_chars(text.data(), text.data() + text.size(), parsed);
		REQUIRE(parsed == value);
		const auto single = static_cast<float>(value);
		if (std::isfinite(single) && single != 0) {
			const auto narrow = NumberText::Shortest(single);
			const auto narrow_text = std::to_string(narrow.significand) + "e" + std::to_string(narrow.exponent);
			float narrow_parsed;
			std::from_chars(narrow_text.data(), narrow_text.data() + narrow_text.size(), narrow_parsed);
			REQUIRE(narrow_parsed == single);
		}
	}
}
