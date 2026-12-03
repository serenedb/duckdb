#include "duckdb/common/number_text.hpp"

#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "number_text_float.hpp"

#include <absl/strings/numbers.h>
#include <bit>
#include <cmath>
#include <charconv>
#include <cstring>
#include <string_view>

namespace duckdb {

#if defined(__x86_64__)
static const bool HAS_IFMA = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512vl") &&
                             __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512dq") &&
                             __builtin_cpu_supports("avx512ifma");
#endif

bool NumberText::HasIfma() {
#if defined(__x86_64__)
	return HAS_IFMA;
#else
	return false;
#endif
}

char *NumberText::Portable::WriteUnsigned(uint64_t value, char *out) {
	return absl::numbers_internal::FastIntToBuffer(value, out);
}

char *NumberText::WriteUnsigned(uint64_t value, char *out) {
#if defined(__x86_64__)
	if (HAS_IFMA) {
		return Ifma::WriteUnsignedOutOfLine(value, out);
	}
#endif
	return Default::WriteUnsigned(value, out);
}

char *NumberText::WriteSigned(int64_t value, char *out) {
#if defined(__x86_64__)
	if (HAS_IFMA) {
		return Ifma::WriteSignedOutOfLine(value, out);
	}
#endif
	return Default::WriteSigned(value, out);
}

char *NumberText::WriteUnsigned(uhugeint_t value, char *out) {
	return absl::numbers_internal::FastIntToBuffer(absl::MakeUint128(value.upper, value.lower), out);
}

char *NumberText::WriteSigned(hugeint_t value, char *out) {
	return absl::numbers_internal::FastIntToBuffer(absl::MakeInt128(value.upper, value.lower), out);
}

template <class T>
char *NumberText::WriteDecimal(T value, uint8_t width, uint8_t scale, char *out) {
	if constexpr (std::is_same<T, hugeint_t>::value) {
		const auto length = DecimalToString::DecimalLength<T>(value, width, scale);
		DecimalToString::FormatDecimal<T>(value, width, scale, out, NumericCast<idx_t>(length));
		return out + length;
	} else {
		return WriteDecimalWith<Default>(value, scale, out);
	}
}

template char *NumberText::WriteDecimal<int16_t>(int16_t value, uint8_t width, uint8_t scale, char *out);
template char *NumberText::WriteDecimal<int32_t>(int32_t value, uint8_t width, uint8_t scale, char *out);
template char *NumberText::WriteDecimal<int64_t>(int64_t value, uint8_t width, uint8_t scale, char *out);
template char *NumberText::WriteDecimal<hugeint_t>(hugeint_t value, uint8_t width, uint8_t scale, char *out);

#if defined(__x86_64__)
template <class FORM, class T>
DUCKDB_IFMA_TARGET static char *WriteFloatIfma(T value, char *out) {
	return number_text_float::WriteFloat<FORM, NumberText::Ifma>(value, out);
}
#endif

template <class FORM, class T>
static char *WriteFloatOf(T value, char *out) {
#if defined(__x86_64__)
	if (HAS_IFMA) {
		return WriteFloatIfma<FORM>(value, out);
	}
#endif
	return number_text_float::WriteFloat<FORM, NumberText::Default>(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::Postgres, double>(double value, char *out) {
	return WriteFloatOf<Postgres>(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::Postgres, float>(float value, char *out) {
	return WriteFloatOf<Postgres>(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::DuckDB, double>(double value, char *out) {
	return WriteFloatOf<DuckDB>(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::DuckDB, float>(float value, char *out) {
	return WriteFloatOf<DuckDB>(value, out);
}

template <>
char *NumberText::WriteFloat<NumberText::Json, double>(double value, char *out) {
	return WriteFloatOf<Json>(value, out);
}

#if defined(__x86_64__)
DUCKDB_IFMA_TARGET char *NumberText::Ifma::WriteUnsignedOutOfLine(uint64_t value, char *out) {
	return WriteUnsigned(value, out);
}

DUCKDB_IFMA_TARGET char *NumberText::Ifma::WriteSignedOutOfLine(int64_t value, char *out) {
	return WriteSigned(value, out);
}
#endif

} // namespace duckdb
