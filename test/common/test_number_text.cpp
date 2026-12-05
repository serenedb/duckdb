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

std::string ExpectedWide(unsigned __int128 value) {
	std::string text;
	do {
		text.insert(text.begin(), static_cast<char>('0' + static_cast<int>(value % 10)));
		value /= 10;
	} while (value != 0);
	return text;
}

std::string ExpectedDecimal(__int128 value, int scale) {
	const bool negative = value < 0;
	std::string digits = ExpectedWide(negative ? 0 - static_cast<unsigned __int128>(value) : value);
	if (scale > 0) {
		if (static_cast<int>(digits.size()) <= scale) {
			digits.insert(digits.begin(), scale + 1 - digits.size(), '0');
		}
		digits.insert(digits.end() - scale, '.');
	}
	return negative ? "-" + digits : digits;
}

template <class ARCH>
void CheckDecimals() {
	char exact[64];
	const auto values = EdgeValues();
	for (size_t index = 0; index < values.size() && index < 4000; index++) {
		const auto raw = values[index];
		for (uint8_t scale = 0; scale <= 18; scale++) {
			const auto bound = static_cast<int64_t>(NumberText::POW10[18]) - 1;
			for (const int64_t value :
			     {static_cast<int64_t>(raw % uint64_t(bound)), -static_cast<int64_t>(raw % uint64_t(bound))}) {
				const auto size = NumberText::DecimalSize(value, scale);
				memset(exact, '#', sizeof(exact));
				REQUIRE(NumberText::WriteDecimalWith<ARCH>(value, scale, exact + 16) == exact + 16 + size);
				REQUIRE(std::string(exact + 16, size) == ExpectedDecimal(value, scale));
				REQUIRE(std::string(exact, 16) == std::string(16, '#'));
				REQUIRE(std::string(exact + 16 + size, sizeof(exact) - 16 - size) ==
				        std::string(sizeof(exact) - 16 - size, '#'));
			}
		}
	}
}

template <class ARCH>
void CheckSixteenDigits() {
	for (auto value : EdgeValues()) {
		value %= 10000000000000000ULL;
		const std::string digits = Expected(value);
		const std::string padded = std::string(16 - digits.size(), '0') + digits;
		auto text = ARCH::SixteenDigits(value);
		REQUIRE(std::string(reinterpret_cast<const char *>(&text), 16) == padded);
		text = ARCH::SixteenDigits(value / 100000000, value % 100000000);
		REQUIRE(std::string(reinterpret_cast<const char *>(&text), 16) == padded);
		int significant;
		text = ARCH::SixteenDigits(value / 100000000, value % 100000000, significant);
		REQUIRE(std::string(reinterpret_cast<const char *>(&text), 16) == padded);
		REQUIRE(significant == static_cast<int>(padded.find_last_not_of('0') + 1));
	}
}

std::vector<__int128> WideEdgeValues() {
	std::vector<__int128> values;
	unsigned __int128 power = 1;
	for (int digits = 0; digits <= 38; digits++) {
		for (int delta = -2; delta <= 2; delta++) {
			values.push_back(static_cast<__int128>(power + delta));
			values.push_back(-static_cast<__int128>(power + delta));
		}
		power *= 10;
	}
	for (int bit = 0; bit < 127; bit++) {
		values.push_back(static_cast<__int128>(1) << bit);
		values.push_back((static_cast<__int128>(1) << bit) - 1);
		values.push_back(-(static_cast<__int128>(1) << bit));
	}
	values.push_back(static_cast<__int128>(~static_cast<unsigned __int128>(0) >> 1));
	values.push_back(-static_cast<__int128>(~static_cast<unsigned __int128>(0) >> 1) - 1);
	std::mt19937_64 rng(13);
	for (int i = 0; i < 100000; i++) {
		const auto bits = static_cast<int>(rng() % 128);
		const auto value = (static_cast<unsigned __int128>(rng()) << 64 | rng()) >> (127 - bits);
		values.push_back(rng() % 2 ? static_cast<__int128>(value) : -static_cast<__int128>(value));
	}
	return values;
}

template <class ARCH>
void CheckWide() {
	const auto limit = static_cast<__int128>(number_text_digits::WIDE_POWERS.value[38]);
	char buffer[NumberText::SLACK];
	for (const auto value : WideEdgeValues()) {
		const hugeint_t huge(static_cast<int64_t>(value >> 64), static_cast<uint64_t>(value));
		const auto bits = static_cast<unsigned __int128>(value);
		REQUIRE(std::string(buffer, NumberText::WriteSignedWith<ARCH>(huge, buffer)) == ExpectedDecimal(value, 0));
		REQUIRE(std::string(buffer, NumberText::WriteUnsignedWith<ARCH>(
		                                {static_cast<uint64_t>(bits >> 64), static_cast<uint64_t>(bits)}, buffer)) ==
		        ExpectedWide(bits));
		if (value >= limit || value <= -limit) {
			continue;
		}
		for (uint8_t scale = 0; scale <= 38; scale++) {
			const std::string expected = ExpectedDecimal(value, scale);
			REQUIRE(std::string(buffer, NumberText::WriteDecimalWith<ARCH>(huge, scale, buffer)) == expected);
			REQUIRE(NumberText::DecimalSize(huge, scale) == expected.size());
		}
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

TEST_CASE("Every integer writer prints decimals at their exact length", "[formats]") {
	CheckDecimals<NumberText::Portable>();
	CheckDecimals<NumberText::Default>();
#if DUCKDB_NUMBER_TEXT_SIMD
	CheckDecimals<NumberText::Tree>();
	CheckDecimals<NumberText::Mixed>();
#endif
#if defined(__x86_64__)
	if (NumberText::HasIfma()) {
		CheckDecimals<NumberText::Ifma>();
		CheckDecimals<NumberText::IfmaMixed>();
	}
#endif
}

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

TEST_CASE("Every writer turns sixteen digits into the same text", "[formats]") {
	CheckSixteenDigits<NumberText::Portable>();
#if DUCKDB_NUMBER_TEXT_SIMD
	CheckSixteenDigits<NumberText::Tree>();
	CheckSixteenDigits<NumberText::Mixed>();
#endif
#if defined(__x86_64__)
	if (NumberText::HasIfma()) {
		CheckSixteenDigits<NumberText::Ifma>();
		CheckSixteenDigits<NumberText::IfmaMixed>();
	}
#endif
}

TEST_CASE("Every writer prints 128-bit integers and decimals in pieces of sixteen digits", "[formats]") {
	CheckWide<NumberText::Portable>();
#if DUCKDB_NUMBER_TEXT_SIMD
	CheckWide<NumberText::Tree>();
	CheckWide<NumberText::Mixed>();
#endif
#if defined(__x86_64__)
	if (NumberText::HasIfma()) {
		CheckWide<NumberText::Ifma>();
		CheckWide<NumberText::IfmaMixed>();
	}
#endif
	char buffer[NumberText::SLACK];
	for (const auto value : WideEdgeValues()) {
		const hugeint_t huge(static_cast<int64_t>(value >> 64), static_cast<uint64_t>(value));
		const auto bits = static_cast<unsigned __int128>(value);
		REQUIRE(std::string(buffer, NumberText::WriteSigned(huge, buffer)) == ExpectedDecimal(value, 0));
		const uhugeint_t unsigned_huge(static_cast<uint64_t>(bits >> 64), static_cast<uint64_t>(bits));
		REQUIRE(std::string(buffer, NumberText::WriteUnsigned(unsigned_huge, buffer)) == ExpectedWide(bits));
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
