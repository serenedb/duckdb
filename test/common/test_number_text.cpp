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
	char exact[64];
	for (auto value : EdgeValues()) {
		REQUIRE(std::string(buffer, ARCH::WriteUnsigned(value, buffer)) == Expected(value));
		const auto signed_value = static_cast<int64_t>(value);
		REQUIRE(std::string(buffer, ARCH::WriteSigned(signed_value, buffer)) == Expected(signed_value));
		if (signed_value >= 0) {
			REQUIRE(std::string(buffer, NumberText::NonNegative<ARCH>::WriteSigned(signed_value, buffer)) ==
			        Expected(signed_value));
		}
		const auto digits = NumberText::Digits(value);
		memset(exact, '#', sizeof(exact));
		REQUIRE(ARCH::WriteUnsignedExact(value, digits, exact + 16) == exact + 16 + digits);
		REQUIRE(std::string(exact + 16, digits) == Expected(value));
		REQUIRE(std::string(exact, 16) == std::string(16, '#'));
		REQUIRE(std::string(exact + 16 + digits, sizeof(exact) - 16 - digits) ==
		        std::string(sizeof(exact) - 16 - digits, '#'));
	}
}

template <class T>
std::string WriteChosen(const std::vector<T> &values) {
	const auto choice = NumberText::ChooseIntegers<T>(values.size(), [&](idx_t i) { return values[i]; });
	return NumberText::WithIntegers<T>(choice, [&](auto arch) {
		using ARCH = decltype(arch);
		std::string text;
		char buffer[NumberText::SLACK];
		for (const auto value : values) {
			if constexpr (std::is_signed<T>::value) {
				text.append(buffer, ARCH::WriteSigned(value, buffer));
			} else {
				text.append(buffer, ARCH::WriteUnsigned(value, buffer));
			}
			text += ',';
		}
		return text;
	});
}

template <class T>
std::string WriteExpected(const std::vector<T> &values) {
	std::string text;
	for (const auto value : values) {
		if constexpr (std::is_signed<T>::value) {
			text += Expected(static_cast<int64_t>(value)) + ',';
		} else {
			text += Expected(static_cast<uint64_t>(value)) + ',';
		}
	}
	return text;
}

} // namespace

TEST_CASE("Every integer writer prints what std::to_chars prints", "[formats]") {
	CheckIntegers<NumberText::Portable>();
	CheckIntegers<NumberText::Default>();
#if DUCKDB_NUMBER_TEXT_SIMD
	CheckIntegers<NumberText::Tree>();
	CheckIntegers<NumberText::Mixed>();
#endif
#if defined(__x86_64__)
	if (NumberText::HasIfma()) {
		CheckIntegers<NumberText::Ifma>();
		CheckIntegers<NumberText::IfmaMixed>();
	}
#endif
	char buffer[NumberText::SLACK];
	for (auto value : EdgeValues()) {
		REQUIRE(std::string(buffer, NumberText::WriteUnsigned(value, buffer)) == Expected(value));
		const auto signed_value = static_cast<int64_t>(value);
		REQUIRE(std::string(buffer, NumberText::WriteSigned(signed_value, buffer)) == Expected(signed_value));
	}
}

TEST_CASE("A batch's integer writer follows its digit lengths and signs", "[formats]") {
	const std::vector<int64_t> uniform(100, 123456);
	std::vector<int64_t> alternating;
	for (int i = 0; i < 100; i++) {
		alternating.push_back(i % 2 ? 7 : 1234567890123);
	}
	auto with_negative = uniform;
	with_negative.back() = -5;
	const std::vector<uint64_t> unsigned_values {0, 9, 10, std::numeric_limits<uint64_t>::max()};

	auto uniform_choice = NumberText::ChooseIntegers<int64_t>(uniform.size(), [&](idx_t i) { return uniform[i]; });
	REQUIRE(!uniform_choice.mixed);
	REQUIRE(uniform_choice.non_negative);
	const auto alternating_choice =
	    NumberText::ChooseIntegers<int64_t>(alternating.size(), [&](idx_t i) { return alternating[i]; });
	REQUIRE(alternating_choice.mixed);
	const auto negative_choice =
	    NumberText::ChooseIntegers<int64_t>(with_negative.size(), [&](idx_t i) { return with_negative[i]; });
	REQUIRE(!negative_choice.non_negative);
	uniform_choice.Merge(negative_choice);
	REQUIRE(!uniform_choice.non_negative);
	uniform_choice.Merge(alternating_choice);
	REQUIRE(uniform_choice.mixed);

	REQUIRE(WriteChosen(uniform) == WriteExpected(uniform));
	REQUIRE(WriteChosen(alternating) == WriteExpected(alternating));
	REQUIRE(WriteChosen(with_negative) == WriteExpected(with_negative));
	REQUIRE(WriteChosen(unsigned_values) == WriteExpected(unsigned_values));
	const std::vector<int8_t> small {-128, -1, 0, 1, 127};
	REQUIRE(WriteChosen(small) == WriteExpected(small));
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
