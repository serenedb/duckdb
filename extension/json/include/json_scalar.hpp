//===----------------------------------------------------------------------===//
//                         DuckDB
//
// json_scalar.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/bignum.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/operator/decimal_cast_operators.hpp"

#include <string_view>

namespace duckdb {

struct JsonScalar {
	enum class Kind : uint8_t { BOOLEAN, SIGNED, UNSIGNED, DOUBLE, TEXT, OTHER };

	Kind kind = Kind::OTHER;
	bool boolean = false;
	int64_t signed_integer = 0;
	uint64_t unsigned_integer = 0;
	double real = 0;
	std::string_view text;

	string_t Text() const {
		return string_t(text.data(), UnsafeNumericCast<uint32_t>(text.size()));
	}
};

template <class T>
bool JsonScalarNumber(const JsonScalar &scalar, bool strict, T &result) {
	switch (scalar.kind) {
	case JsonScalar::Kind::BOOLEAN:
		return TryCast::Operation<bool, T>(scalar.boolean, result, strict);
	case JsonScalar::Kind::SIGNED:
		return TryCast::Operation<int64_t, T>(scalar.signed_integer, result, strict);
	case JsonScalar::Kind::UNSIGNED:
		return TryCast::Operation<uint64_t, T>(scalar.unsigned_integer, result, strict);
	case JsonScalar::Kind::DOUBLE:
		return TryCast::Operation<double, T>(scalar.real, result, strict);
	case JsonScalar::Kind::TEXT:
		return TryCast::Operation<string_t, T>(scalar.Text(), result, strict);
	default:
		return false;
	}
}

template <class T>
bool JsonScalarDecimal(const JsonScalar &scalar, CastParameters &parameters, uint32_t width, uint32_t scale,
                       Vector &vector, T &result) {
	const auto cast = [&](auto input) {
		return VectorDecimalCast::Operation<TryCastToDecimal, decltype(input), T>(input, result, vector, parameters,
		                                                                          width, scale);
	};
	switch (scalar.kind) {
	case JsonScalar::Kind::BOOLEAN:
		return cast(scalar.boolean);
	case JsonScalar::Kind::SIGNED:
		return cast(scalar.signed_integer);
	case JsonScalar::Kind::UNSIGNED:
		return cast(scalar.unsigned_integer);
	case JsonScalar::Kind::DOUBLE:
		return cast(scalar.real);
	case JsonScalar::Kind::TEXT:
		return cast(scalar.Text());
	default:
		return false;
	}
}

} // namespace duckdb
