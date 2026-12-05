#include "duckdb/common/types/uhugeint.hpp"
#include "duckdb/common/bit_utils.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/windows_undefs.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/operator/cast_operators.hpp"

#include <cmath>
#include <limits>

namespace duckdb {

//===--------------------------------------------------------------------===//
// String Conversion
//===--------------------------------------------------------------------===//
const uhugeint_t Uhugeint::POWERS_OF_TEN[] {uhugeint_t(0ULL, 1ULL),
                                            uhugeint_t(0ULL, 10ULL),
                                            uhugeint_t(0ULL, 100ULL),
                                            uhugeint_t(0ULL, 1000ULL),
                                            uhugeint_t(0ULL, 10000ULL),
                                            uhugeint_t(0ULL, 100000ULL),
                                            uhugeint_t(0ULL, 1000000ULL),
                                            uhugeint_t(0ULL, 10000000ULL),
                                            uhugeint_t(0ULL, 100000000ULL),
                                            uhugeint_t(0ULL, 1000000000ULL),
                                            uhugeint_t(0ULL, 10000000000ULL),
                                            uhugeint_t(0ULL, 100000000000ULL),
                                            uhugeint_t(0ULL, 1000000000000ULL),
                                            uhugeint_t(0ULL, 10000000000000ULL),
                                            uhugeint_t(0ULL, 100000000000000ULL),
                                            uhugeint_t(0ULL, 1000000000000000ULL),
                                            uhugeint_t(0ULL, 10000000000000000ULL),
                                            uhugeint_t(0ULL, 100000000000000000ULL),
                                            uhugeint_t(0ULL, 1000000000000000000ULL),
                                            uhugeint_t(0ULL, 10000000000000000000ULL),
                                            uhugeint_t(5ULL, 7766279631452241920ULL),
                                            uhugeint_t(54ULL, 3875820019684212736ULL),
                                            uhugeint_t(542ULL, 1864712049423024128ULL),
                                            uhugeint_t(5421ULL, 200376420520689664ULL),
                                            uhugeint_t(54210ULL, 2003764205206896640ULL),
                                            uhugeint_t(542101ULL, 1590897978359414784ULL),
                                            uhugeint_t(5421010ULL, 15908979783594147840ULL),
                                            uhugeint_t(54210108ULL, 11515845246265065472ULL),
                                            uhugeint_t(542101086ULL, 4477988020393345024ULL),
                                            uhugeint_t(5421010862ULL, 7886392056514347008ULL),
                                            uhugeint_t(54210108624ULL, 5076944270305263616ULL),
                                            uhugeint_t(542101086242ULL, 13875954555633532928ULL),
                                            uhugeint_t(5421010862427ULL, 9632337040368467968ULL),
                                            uhugeint_t(54210108624275ULL, 4089650035136921600ULL),
                                            uhugeint_t(542101086242752ULL, 4003012203950112768ULL),
                                            uhugeint_t(5421010862427522ULL, 3136633892082024448ULL),
                                            uhugeint_t(54210108624275221ULL, 12919594847110692864ULL),
                                            uhugeint_t(542101086242752217ULL, 68739955140067328ULL),
                                            uhugeint_t(5421010862427522170ULL, 687399551400673280ULL)};

string Uhugeint::ToString(uhugeint_t input) {
	char buffer[NumericLimits<uhugeint_t>::Digits()];
	auto end = buffer + sizeof(buffer);
	auto start = NumericHelper::FormatUnsigned(input, end);
	return string(start, end);
}

//===--------------------------------------------------------------------===//
// Cast/Conversion
//===--------------------------------------------------------------------===//
template <class REAL_T>
bool CastUhugeintToFloating(uhugeint_t input, REAL_T &result) {
	static constexpr REAL_T TWO_TO_THE_64 = REAL_T(18446744073709551616.0);
	if (std::numeric_limits<REAL_T>::digits >= 64) {
		// Both halves convert exactly, so the sum is the only rounding.
		result = REAL_T(input.upper) * TWO_TO_THE_64 + REAL_T(input.lower);
		return true;
	}
	if (input.upper == 0) {
		result = REAL_T(input.lower);
		return true;
	}
	// The top 64 bits with every lower bit folded into the last one round to the mantissa as the whole value does.
	const auto leading = CountZeros<uint64_t>::Leading(input.upper);
	// The lower half shifts in two steps because a shift by 64, when leading is 0, is undefined.
	const uint64_t top =
	    (input.upper << leading) | ((input.lower >> 1) >> (63 - leading)) | uint64_t((input.lower << leading) != 0);
	result = REAL_T(top) * REAL_T(uint64_t(1) << (63 - leading)) * REAL_T(2);
	return true;
}

template <>
bool Uhugeint::TryCast(uhugeint_t input, float &result) {
	return CastUhugeintToFloating<float>(input, result);
}

template <>
bool Uhugeint::TryCast(uhugeint_t input, double &result) {
	return CastUhugeintToFloating<double>(input, result);
}

template <>
bool Uhugeint::TryCast(uhugeint_t input, long double &result) {
	return CastUhugeintToFloating<long double>(input, result);
}

template <>
bool Uhugeint::TryConvert(const char *value, uhugeint_t &result) {
	auto len = strlen(value);
	string_t string_val(value, UnsafeNumericCast<uint32_t>(len));
	return TryCast::Operation<string_t, uhugeint_t>(string_val, result, true);
}

template <>
bool Uhugeint::TryConvert(float value, uhugeint_t &result) {
	return Uhugeint::TryConvert(double(value), result);
}

template <class REAL_T>
bool ConvertFloatingToUhugeint(REAL_T value, uhugeint_t &result) {
	if (!Value::IsFinite<REAL_T>(value)) {
		return false;
	}
	if (value < 0 || value >= 340282366920938463463374607431768211456.0) {
		return false;
	}
	static constexpr REAL_T TWO_TO_THE_64 = REAL_T(18446744073709551616.0);
	result.lower = static_cast<uint64_t>(std::fmod(value, TWO_TO_THE_64));
	result.upper = static_cast<uint64_t>(value / TWO_TO_THE_64);
	return true;
}

template <>
bool Uhugeint::TryConvert(double value, uhugeint_t &result) {
	return ConvertFloatingToUhugeint<double>(value, result);
}

template <>
bool Uhugeint::TryConvert(long double value, uhugeint_t &result) {
	return ConvertFloatingToUhugeint<long double>(value, result);
}

//===--------------------------------------------------------------------===//
// uhugeint_t operators
//===--------------------------------------------------------------------===//
uhugeint_t::operator hugeint_t() const {
	return {static_cast<int64_t>(this->upper), this->lower};
}

string uhugeint_t::ToString() const {
	return Uhugeint::ToString(*this);
}

} // namespace duckdb
