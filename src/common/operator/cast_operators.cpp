#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/function/cast/wide_decimal_cast.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/common/hugeint.hpp"
#include "duckdb/common/operator/string_cast.hpp"
#include "duckdb/common/operator/numeric_cast.hpp"
#include "duckdb/common/operator/decimal_cast_operators.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/operator/coarsen_timestamp.hpp"
#include "duckdb/common/operator/subtract.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "fmt/compile.h"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/common/types.hpp"
#include "fast_float/fast_float.h"
#include "duckdb/common/types/bit.hpp"
#include "duckdb/common/types/bignum.hpp"
#include "duckdb/common/uint128_arithmetic.hpp"
#include "duckdb/common/types/decimal_helper.hpp"
#include "duckdb/common/text_parse.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"

#include <cctype>
#include <cmath>
#include <cstdlib>

namespace duckdb {

void TryCast::ThrowUnimplemented(PhysicalType source, PhysicalType target, optional_ptr<CastParameters> parameters) {
	throw UnimplementedErrorMessage(source, target, parameters);
}

ConversionException TryCast::UnimplementedErrorMessage(PhysicalType source, PhysicalType target,
                                                       optional_ptr<CastParameters> parameters) {
	QueryLocation query_location;
	if (parameters) {
		query_location = parameters->query_location;
		if (parameters->cast_source && parameters->cast_target) {
			auto &source_expr = *parameters->cast_source;
			auto &target_expr = *parameters->cast_target;
			return ConversionException(
			    query_location, UnimplementedCastMessage(source_expr.GetReturnType(), target_expr.GetReturnType()));
		}
	}
	return ConversionException(query_location, "Unimplemented type for cast (%s -> %s)", source, target);
}

string TryCast::UnimplementedCastMessage(const LogicalType &source, const LogicalType &target) {
	return StringUtil::Format("Unimplemented type for cast (%s -> %s)", source, target);
}

//===--------------------------------------------------------------------===//
// Cast bool -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(bool input, bool &result, bool strict) {
	return NumericTryCast::Operation<bool, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<bool, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<bool, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<bool, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<bool, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<bool, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<bool, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<bool, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<bool, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<bool, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<bool, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, float &result, bool strict) {
	return NumericTryCast::Operation<bool, float>(input, result, strict);
}

template <>
bool TryCast::Operation(bool input, double &result, bool strict) {
	return NumericTryCast::Operation<bool, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast int8_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(int8_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<int8_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<int8_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, float &result, bool strict) {
	return NumericTryCast::Operation<int8_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(int8_t input, double &result, bool strict) {
	return NumericTryCast::Operation<int8_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast int16_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(int16_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<int16_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<int16_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, float &result, bool strict) {
	return NumericTryCast::Operation<int16_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(int16_t input, double &result, bool strict) {
	return NumericTryCast::Operation<int16_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast int32_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(int32_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<int32_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<int32_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, float &result, bool strict) {
	return NumericTryCast::Operation<int32_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(int32_t input, double &result, bool strict) {
	return NumericTryCast::Operation<int32_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast int64_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(int64_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<int64_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<int64_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, float &result, bool strict) {
	return NumericTryCast::Operation<int64_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(int64_t input, double &result, bool strict) {
	return NumericTryCast::Operation<int64_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast hugeint_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(hugeint_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, float &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(hugeint_t input, double &result, bool strict) {
	return NumericTryCast::Operation<hugeint_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast uhugeint_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(uhugeint_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, float &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(uhugeint_t input, double &result, bool strict) {
	return NumericTryCast::Operation<uhugeint_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast uint8_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(uint8_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, float &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(uint8_t input, double &result, bool strict) {
	return NumericTryCast::Operation<uint8_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast uint16_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(uint16_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, float &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(uint16_t input, double &result, bool strict) {
	return NumericTryCast::Operation<uint16_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast uint32_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(uint32_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, float &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(uint32_t input, double &result, bool strict) {
	return NumericTryCast::Operation<uint32_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast uint64_t -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(uint64_t input, bool &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, float &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, float>(input, result, strict);
}

template <>
bool TryCast::Operation(uint64_t input, double &result, bool strict) {
	return NumericTryCast::Operation<uint64_t, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast float -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(float input, bool &result, bool strict) {
	return NumericTryCast::Operation<float, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<float, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<float, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<float, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<float, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<float, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<float, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<float, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<float, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<float, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<float, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, float &result, bool strict) {
	return NumericTryCast::Operation<float, float>(input, result, strict);
}

template <>
bool TryCast::Operation(float input, double &result, bool strict) {
	return NumericTryCast::Operation<float, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast double -> Numeric
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(double input, bool &result, bool strict) {
	return NumericTryCast::Operation<double, bool>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, int8_t &result, bool strict) {
	return NumericTryCast::Operation<double, int8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, int16_t &result, bool strict) {
	return NumericTryCast::Operation<double, int16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, int32_t &result, bool strict) {
	return NumericTryCast::Operation<double, int32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, int64_t &result, bool strict) {
	return NumericTryCast::Operation<double, int64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, hugeint_t &result, bool strict) {
	return NumericTryCast::Operation<double, hugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, uhugeint_t &result, bool strict) {
	return NumericTryCast::Operation<double, uhugeint_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, uint8_t &result, bool strict) {
	return NumericTryCast::Operation<double, uint8_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, uint16_t &result, bool strict) {
	return NumericTryCast::Operation<double, uint16_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, uint32_t &result, bool strict) {
	return NumericTryCast::Operation<double, uint32_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, uint64_t &result, bool strict) {
	return NumericTryCast::Operation<double, uint64_t>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, float &result, bool strict) {
	return NumericTryCast::Operation<double, float>(input, result, strict);
}

template <>
bool TryCast::Operation(double input, double &result, bool strict) {
	return NumericTryCast::Operation<double, double>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast String -> Numeric
//===--------------------------------------------------------------------===//

template <class T>
static bool TryParseNumber(string_t input, T &result, bool strict, char separator) {
	return TextParse::WithDuckDBForm(strict, [&](auto form) {
		return TextParse::Number<decltype(form)>(input.GetData(), input.GetSize(), TextParse::Limit(input), separator,
		                                         result)
		    .Ok();
	});
}

template <>
bool TryCast::Operation(string_t input, bool &result, bool strict) {
	auto input_data = reinterpret_cast<const char *>(input.GetData());
	auto input_size = input.GetSize();
	return TryCastStringBool(input_data, input_size, result, strict);
}
template <>
bool TryCast::Operation(string_t input, int8_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}
template <>
bool TryCast::Operation(string_t input, int16_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}
template <>
bool TryCast::Operation(string_t input, int32_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}
template <>
bool TryCast::Operation(string_t input, int64_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}

template <>
bool TryCast::Operation(string_t input, uint8_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}
template <>
bool TryCast::Operation(string_t input, uint16_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}
template <>
bool TryCast::Operation(string_t input, uint32_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}
template <>
bool TryCast::Operation(string_t input, uint64_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}

template <>
bool TryCast::Operation(string_t input, float &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}

template <>
bool TryCast::Operation(string_t input, double &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}

template <>
bool TryCastErrorMessageCommaSeparated::Operation(string_t input, float &result, CastParameters &parameters) {
	if (!TryParseNumber(input, result, parameters.strict, ',')) {
		HandleCastError::AssignError(StringUtil::Format("Could not cast string to float: \"%s\"", input.GetString()),
		                             parameters);
		return false;
	}
	return true;
}

template <>
bool TryCastErrorMessageCommaSeparated::Operation(string_t input, double &result, CastParameters &parameters) {
	if (!TryParseNumber(input, result, parameters.strict, ',')) {
		HandleCastError::AssignError(StringUtil::Format("Could not cast string to double: \"%s\"", input.GetString()),
		                             parameters);
		return false;
	}
	return true;
}

//===--------------------------------------------------------------------===//
// Cast From Date
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(date_t input, date_t &result, bool strict) {
	result = input;
	return true;
}

template <>
bool TryCast::Operation(date_t input, timestamp_t &result, bool strict) {
	if (input == date_t::infinity()) {
		result = timestamp_t::infinity();
		return true;
	} else if (input == date_t::ninfinity()) {
		result = timestamp_t::ninfinity();
		return true;
	}
	return Timestamp::TryFromDatetime(input, Time::FromTime(0, 0, 0), result);
}

//===--------------------------------------------------------------------===//
// Cast From Time
//===--------------------------------------------------------------------===//
template <typename SRC, typename DST>
static bool TryCastTimeBase(const SRC &input, DST &result, bool strict = true) {
	if (SRC::PRECISION == DST::PRECISION || !input.IsFinite()) {
		result.value = input.value;
		return true;
	} else if (SRC::PRECISION < DST::PRECISION) {
		const int64_t scaling = DST::PRECISION / SRC::PRECISION;
		return TryMultiplyOperator::Operation(input.value, scaling, result.value);
	} else {
		//	Round away from the epoch.
		//	Scale first so we don't overflow.
		const int64_t power_of_ten = SRC::PRECISION / DST::PRECISION;
		const int64_t scaling = power_of_ten / 2;
		result.value = input.value / scaling; // NOLINT: power_of_ten >= 10 so scaling >= 5
		if (result.value < 0) {
			--result.value;
		} else {
			++result.value;
		}
		result.value /= 2;
		return true;
	}
}

template <typename SRC, typename DST>
static DST CastTimeBase(const SRC &input) {
	DST result;
	if (!TryCastTimeBase(input, result)) {
		throw ConversionException("Could not convert time to higher precision.");
	}
	return result;
}

template <>
bool TryCast::Operation(dtime_t input, dtime_t &result, bool strict) {
	return TryCastTimeBase<dtime_t, dtime_t>(input, result, strict);
}

template <>
bool TryCast::Operation(dtime_ns_t input, dtime_ns_t &result, bool strict) {
	return TryCastTimeBase<dtime_ns_t, dtime_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(dtime_ns_t input, dtime_t &result, bool strict) {
	return TryCastTimeBase<dtime_ns_t, dtime_t>(input, result, strict);
}

template <>
bool TryCast::Operation(dtime_t input, dtime_ns_t &result, bool strict) {
	return TryCastTimeBase<dtime_t, dtime_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(dtime_t input, dtime_tz_t &result, bool strict) {
	result = dtime_tz_t(input, 0);
	return true;
}

//===--------------------------------------------------------------------===//
// Cast From Time With Time Zone (Offset)
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(dtime_tz_t input, dtime_tz_t &result, bool strict) {
	result = input;
	return true;
}

template <>
bool TryCast::Operation(dtime_tz_t input, dtime_t &result, bool strict) {
	result = input.time();
	return true;
}

//===--------------------------------------------------------------------===//
// Cast From Timestamps
//===--------------------------------------------------------------------===//
template <typename SRC, typename DST>
static bool TryCastTimestampBase(const SRC &input, DST &result, bool strict = true) {
	if constexpr (SRC::PRECISION > DST::PRECISION) {
		result = CoarsenTimestamp::Operation<SRC, DST>(input);
		return CoarsenTimestamp::InRange<SRC>(result);
	}
	if (SRC::PRECISION == DST::PRECISION || !input.IsFinite()) {
		result.value = input.value;
		return true;
	}
	const int64_t scaling = DST::PRECISION / SRC::PRECISION;
	return TryMultiplyOperator::Operation(input.value, scaling, result.value);
}

template <typename SRC, typename DST>
static DST CastTimestampOperation(const SRC &input, const string &error_message) {
	DST result;
	if (!TryCast::Operation(input, result)) {
		throw ConversionException(error_message);
	}
	return result;
}

template <typename SRC, typename DST>
static DST CastTimestampPrecisionOperation(const SRC &input) {
	return CastTimestampOperation<SRC, DST>(input, "Could not convert Timestamp to higher precision.");
}

template <typename SRC, typename DST>
static DST CastTimestampTargetOperation(const SRC &input) {
	return CastTimestampOperation<SRC, DST>(
	    input, StringUtil::Format("Could not convert Timestamp to %s.", TypeIdToString(GetTypeId<DST>())));
}

template <typename SRC>
static dtime_t CastTimestampTimeOperation(const SRC &input) {
	return Timestamp::GetTime(CastTimestampPrecisionOperation<SRC, timestamp_t>(input));
}

static dtime_ns_t CastTimestampNsTimeNsOperation(timestamp_ns_t input) {
	dtime_ns_t result;
	if (TryCast::Operation(input, result)) {
		return result;
	}
	return Timestamp::GetTimeNs(input);
}

template <>
bool TryCast::Operation(timestamp_t input, date_t &result, bool strict) {
	result = Timestamp::GetDate(input);
	return true;
}

template <>
bool TryCast::Operation(timestamp_t input, dtime_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	result = Timestamp::GetTime(input);
	return true;
}

template <>
bool TryCast::Operation(timestamp_t input, dtime_tz_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	result = dtime_tz_t(Timestamp::GetTime(input), 0);
	return true;
}

template <>
bool TryCast::Operation(timestamp_t input, timestamp_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_t, timestamp_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_sec_t input, date_t &result, bool strict) {
	timestamp_t us;
	if (!TryCast::Operation<timestamp_sec_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	result = Timestamp::GetDate(us);
	return true;
}

template <>
bool TryCast::Operation(timestamp_sec_t input, dtime_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	timestamp_t us;
	if (!TryCast::Operation<timestamp_sec_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	result = Timestamp::GetTime(us);
	return true;
}

template <>
bool TryCast::Operation(timestamp_sec_t input, timestamp_sec_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_sec_t, timestamp_sec_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_t input, timestamp_sec_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_t, timestamp_sec_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ms_t input, date_t &result, bool strict) {
	timestamp_t us;
	if (!TryCast::Operation<timestamp_ms_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	result = Timestamp::GetDate(us);
	return true;
}

template <>
bool TryCast::Operation(timestamp_ms_t input, dtime_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	timestamp_t us;
	if (!TryCast::Operation<timestamp_ms_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	result = Timestamp::GetTime(us);
	return true;
}

template <>
bool TryCast::Operation(timestamp_ms_t input, timestamp_ms_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ms_t, timestamp_ms_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_t input, timestamp_ms_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_t, timestamp_ms_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ns_t input, date_t &result, bool strict) {
	timestamp_t us;
	if (!TryCast::Operation<timestamp_ns_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	result = Timestamp::GetDate(us);
	return true;
}

template <>
bool TryCast::Operation(timestamp_ns_t input, dtime_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	timestamp_t us;
	if (!TryCast::Operation<timestamp_ns_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	result = Timestamp::GetTime(us);
	return true;
}

template <>
bool TryCast::Operation(timestamp_ns_t input, dtime_ns_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	result = Timestamp::GetTimeNs(input);
	return true;
}

template <>
bool TryCast::Operation(timestamp_ns_t input, timestamp_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ns_t, timestamp_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_t input, timestamp_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_t, timestamp_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_t input, timestamp_tz_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_t, timestamp_tz_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_t input, dtime_tz_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	result = dtime_tz_t(Timestamp::GetTime(timestamp_t(input)), 0);
	return true;
}

template <>
bool TryCast::Operation(timestamp_tz_t input, timestamp_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_t, timestamp_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_t input, timestamp_sec_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_t, timestamp_sec_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_t input, timestamp_ms_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_t, timestamp_ms_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_t input, timestamp_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_t, timestamp_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_ns_t input, timestamp_tz_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_ns_t, timestamp_tz_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_ns_t input, dtime_tz_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	dtime_t time;
	if (!TryCast::Operation(timestamp_ns_t(input), time, strict)) {
		return false;
	}
	result = dtime_tz_t(time, 0);
	return true;
}

template <>
bool TryCast::Operation(timestamp_tz_ns_t input, timestamp_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_ns_t, timestamp_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ns_t input, timestamp_tz_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ns_t, timestamp_tz_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_ns_t input, timestamp_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_ns_t, timestamp_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_ns_t input, timestamp_ms_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_ns_t, timestamp_ms_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_ns_t input, timestamp_sec_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_ns_t, timestamp_sec_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_t input, timestamp_tz_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_t, timestamp_tz_t>(input, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast from Interval
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(interval_t input, interval_t &result, bool strict) {
	result = input;
	return true;
}

//===--------------------------------------------------------------------===//
// Non-Standard Timestamps
//===--------------------------------------------------------------------===//
template <>
duckdb::string_t CastFromTimestampNS::Operation(duckdb::timestamp_ns_t input, StringHeap &heap) {
	return StringCast::Operation<timestamp_ns_t>(input, heap);
}
template <>
duckdb::string_t CastFromTimestampMS::Operation(duckdb::timestamp_ms_t input, StringHeap &heap) {
	return StringCast::Operation<timestamp_t>(Cast::Operation<timestamp_ms_t, timestamp_t>(input), heap);
}
template <>
duckdb::string_t CastFromTimestampSec::Operation(duckdb::timestamp_sec_t input, StringHeap &heap) {
	return StringCast::Operation<timestamp_t>(Cast::Operation<timestamp_sec_t, timestamp_t>(input), heap);
}

template <>
timestamp_ms_t Cast::Operation(timestamp_t input) {
	return CastTimestampPrecisionOperation<timestamp_t, timestamp_ms_t>(input);
}

template <>
timestamp_ns_t Cast::Operation(timestamp_t input) {
	return CastTimestampPrecisionOperation<timestamp_t, timestamp_ns_t>(input);
}

template <>
timestamp_sec_t Cast::Operation(timestamp_t input) {
	return CastTimestampPrecisionOperation<timestamp_t, timestamp_sec_t>(input);
}

template <>
dtime_t Cast::Operation(timestamp_t input) {
	return Timestamp::GetTime(input);
}

template <>
dtime_tz_t Cast::Operation(timestamp_t input) {
	return dtime_tz_t(Timestamp::GetTime(input), 0);
}

template <>
dtime_tz_t Cast::Operation(timestamp_tz_t input) {
	return dtime_tz_t(Timestamp::GetTime(timestamp_t(input)), 0);
}

template <>
dtime_tz_t Cast::Operation(timestamp_tz_ns_t input) {
	return dtime_tz_t(CastTimestampTimeOperation(timestamp_ns_t(input)), 0);
}

template <>
timestamp_t Cast::Operation(timestamp_ms_t input) {
	return CastTimestampPrecisionOperation<timestamp_ms_t, timestamp_t>(input);
}

template <>
date_t Cast::Operation(timestamp_ms_t input) {
	return CastTimestampTargetOperation<timestamp_ms_t, date_t>(input);
}

template <>
dtime_t Cast::Operation(timestamp_ms_t input) {
	return CastTimestampTimeOperation(input);
}

template <>
timestamp_ns_t Cast::Operation(timestamp_ms_t input) {
	return CastTimestampPrecisionOperation<timestamp_ms_t, timestamp_ns_t>(input);
}

template <>
bool TryCast::Operation(timestamp_ms_t input, timestamp_sec_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ms_t, timestamp_sec_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ms_t input, timestamp_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ms_t, timestamp_ns_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ns_t input, timestamp_ms_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ns_t, timestamp_ms_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ns_t input, timestamp_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ns_t, timestamp_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ms_t input, timestamp_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ms_t, timestamp_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_sec_t input, timestamp_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_sec_t, timestamp_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_sec_t input, timestamp_ms_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_sec_t, timestamp_ms_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_sec_t input, timestamp_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_sec_t, timestamp_ns_t>(input, result, strict);
}

template <>
timestamp_t Cast::Operation(timestamp_ns_t input) {
	return CastTimestampPrecisionOperation<timestamp_ns_t, timestamp_t>(input);
}

template <>
timestamp_t Cast::Operation(timestamp_sec_t input) {
	return CastTimestampPrecisionOperation<timestamp_sec_t, timestamp_t>(input);
}

template <>
date_t Cast::Operation(timestamp_ns_t input) {
	return CastTimestampTargetOperation<timestamp_ns_t, date_t>(input);
}

template <>
dtime_t Cast::Operation(timestamp_ns_t input) {
	return CastTimestampTimeOperation(input);
}

template <>
dtime_ns_t Cast::Operation(timestamp_ns_t input) {
	return CastTimestampNsTimeNsOperation(input);
}

template <>
timestamp_ms_t Cast::Operation(timestamp_sec_t input) {
	return CastTimestampPrecisionOperation<timestamp_sec_t, timestamp_ms_t>(input);
}

template <>
timestamp_ns_t Cast::Operation(timestamp_sec_t input) {
	return CastTimestampPrecisionOperation<timestamp_sec_t, timestamp_ns_t>(input);
}

template <>
date_t Cast::Operation(timestamp_sec_t input) {
	return CastTimestampTargetOperation<timestamp_sec_t, date_t>(input);
}

template <>
dtime_t Cast::Operation(timestamp_sec_t input) {
	return CastTimestampTimeOperation(input);
}

//===--------------------------------------------------------------------===//
// Cast To Timestamp
//===--------------------------------------------------------------------===//
template <class T>
static bool TryParseTimestamp(string_t input, T &result, bool strict) {
	const auto failure = TextParse::WithDuckDBForm(strict, [&](auto form) {
		                     return TextParse::Timestamp<decltype(form)>(input.GetData(), input.GetSize(), result);
	                     }).failure;
	return failure == TextFailure::NONE || failure == TextFailure::OFFSET;
}

template <>
bool TryCast::Operation(string_t input, timestamp_ms_t &result, bool strict) {
	return TryParseTimestamp(input, result, strict);
}

template <>
bool TryCast::Operation(string_t input, timestamp_sec_t &result, bool strict) {
	return TryParseTimestamp(input, result, strict);
}

template <>
bool TryCast::Operation(date_t input, timestamp_ns_t &result, bool strict) {
	timestamp_t us;
	if (!TryCast::Operation<date_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	return TryCastTimestampBase<timestamp_t, timestamp_ns_t>(us, result, strict);
}

template <>
bool TryCast::Operation(date_t input, timestamp_ms_t &result, bool strict) {
	timestamp_t us;
	if (!TryCast::Operation<date_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	return TryCastTimestampBase<timestamp_t, timestamp_ms_t>(us, result, strict);
}

template <>
bool TryCast::Operation(date_t input, timestamp_sec_t &result, bool strict) {
	timestamp_t us;
	if (!TryCast::Operation<date_t, timestamp_t>(input, us, strict)) {
		return false;
	}
	return TryCastTimestampBase<timestamp_t, timestamp_sec_t>(us, result, strict);
}

//===--------------------------------------------------------------------===//
// Cast From Blob
//===--------------------------------------------------------------------===//
template <>
string_t CastFromBlob::Operation(string_t input, StringHeap &heap) {
	idx_t result_size = Blob::GetStringSize(input);

	string_t result = heap.EmptyString(result_size);
	Blob::ToString(input, result.GetDataWriteable());
	result.Finalize();

	return result;
}

template <>
bool TryCastBlobToBit::Operation(string_t input, string_t &result, Vector &result_vector, CastParameters &parameters) {
	result = StringVector::EmptyString(result_vector, input.GetSize() + 1);
	Bit::BlobToBit(input, result);
	result.Finalize();
	return true;
}

//===--------------------------------------------------------------------===//
// Cast From Bit
//===--------------------------------------------------------------------===//
template <>
string_t CastFromBitToString::Operation(string_t input, StringHeap &heap) {
	idx_t result_size = Bit::BitLength(input);
	string_t result = heap.EmptyString(result_size);
	Bit::ToString(input, result.GetDataWriteable());
	result.Finalize();

	return result;
}

//===--------------------------------------------------------------------===//
// Cast From Pointer
//===--------------------------------------------------------------------===//
template <>
string_t CastFromPointer::Operation(uintptr_t input, StringHeap &heap) {
	char buffer[2 + 2 * sizeof(uintptr_t)];
	const auto result = duckdb_fmt::format_to_n(buffer, sizeof(buffer), FMT_COMPILE("0x{:x}"), input);
	return heap.AddString(buffer, result.size);
}

//===--------------------------------------------------------------------===//
// Cast To Pointer
//===--------------------------------------------------------------------===//
template <>
uintptr_t CastToPointer::Operation(string_t input) {
	auto data = input.GetData();
	auto size = input.GetSize();
	if (size < 3 || data[0] != '0' || (data[1] != 'x' && data[1] != 'X')) {
		throw ConversionException("Could not convert string '%s' to a pointer", input.GetString());
	}
	uint64_t address = 0;
	for (idx_t i = 2; i < size; i++) {
		if (!StringUtil::CharacterIsHex(data[i]) || address > (NumericLimits<uint64_t>::Maximum() >> 4)) {
			throw ConversionException("Could not convert string '%s' to a pointer", input.GetString());
		}
		address = (address << 4) | StringUtil::GetHexValue(data[i]);
	}
	return NumericCast<uintptr_t>(address);
}

//===--------------------------------------------------------------------===//
// Cast From Pointer
//===--------------------------------------------------------------------===//
template <>
string_t CastFromType::Operation(string_t input, StringHeap &heap) {
	MemoryStream stream(data_ptr_cast(input.GetDataWriteable()), input.GetSize());
	BinaryDeserializer deserializer(stream);
	try {
		auto type = LogicalType::Deserialize(deserializer);
		return heap.AddString(type.ToString());
	} catch (std::exception &ex) {
		// TODO: Format better error here?
		return heap.AddString(ex.what());
	}
}

//===--------------------------------------------------------------------===//
// Cast To Blob
//===--------------------------------------------------------------------===//
template <>
bool TryCastToBlob::Operation(string_t input, string_t &result, Vector &result_vector, CastParameters &parameters) {
	const idx_t capacity = input.GetSize();
	result = StringVector::EmptyString(result_vector, capacity);
	idx_t result_size;
	if (!Blob::TryToBlob(input, data_ptr_cast(result.GetDataWriteable()), result_size, parameters)) {
		return false;
	}
	result.SetSizeAndFinalize(UnsafeNumericCast<uint32_t>(result_size), capacity);
	return true;
}

//===--------------------------------------------------------------------===//
// Cast To Bit
//===--------------------------------------------------------------------===//
template <>
bool TryCastToBit::Operation(string_t input, string_t &result, Vector &result_vector, CastParameters &parameters) {
	idx_t result_size;
	if (!Bit::TryGetBitStringSize(input, result_size, parameters.error_message)) {
		return false;
	}

	result = StringVector::EmptyString(result_vector, result_size);
	if (!Bit::ToBit(input, result, parameters.error_message)) {
		return false;
	}
	result.Finalize();
	return true;
}

template <>
bool CastFromBitToNumeric::Operation(string_t input, bool &result, CastParameters &parameters) {
	uint8_t value;
	bool success = CastFromBitToNumeric::Operation(input, value, parameters);
	result = (value > 0);
	return (success);
}

template <>
bool CastFromBitToNumeric::Operation(string_t input, hugeint_t &result, CastParameters &parameters) {
	if (input.GetSize() - 1 > sizeof(hugeint_t)) {
		HandleCastError::AssignError("Bitstring doesn't fit inside of " + TypeIdToString(GetTypeId<hugeint_t>()),
		                             parameters);
		return false;
	}
	Bit::BitToNumeric(input, result);
	return (true);
}

template <>
bool CastFromBitToNumeric::Operation(string_t input, uhugeint_t &result, CastParameters &parameters) {
	if (input.GetSize() - 1 > sizeof(uhugeint_t)) {
		HandleCastError::AssignError("Bitstring doesn't fit inside of " + TypeIdToString(GetTypeId<uhugeint_t>()),
		                             parameters);
		return false;
	}
	Bit::BitToNumeric(input, result);
	return (true);
}

//===--------------------------------------------------------------------===//
// Cast From UUID
//===--------------------------------------------------------------------===//
template <>
string_t CastFromUUID::Operation(hugeint_t input, StringHeap &heap) {
	string_t result = heap.EmptyString(36);
	UUID::ToString(input, result.GetDataWriteable());
	result.Finalize();
	return result;
}

//===--------------------------------------------------------------------===//
// Cast From UUID To Blob
//===--------------------------------------------------------------------===//
template <>
string_t CastFromUUIDToBlob::Operation(hugeint_t input, StringHeap &heap) {
	// UUID is 16 bytes (128 bits)
	string_t result = heap.EmptyString(16);
	auto data = result.GetDataWriteable();

	// Use the utility function from BaseUUID
	BaseUUID::ToBlob(input, data_ptr_cast(data));

	result.Finalize();
	return result;
}

//===--------------------------------------------------------------------===//
// Cast To UUID
//===--------------------------------------------------------------------===//
template <>
bool TryCastToUUID::Operation(string_t input, hugeint_t &result, Vector &result_vector, CastParameters &parameters) {
	return UUID::FromString(input, result, parameters.strict);
}

//===--------------------------------------------------------------------===//
// Cast Blob To UUID
//===--------------------------------------------------------------------===//
template <>
bool TryCastBlobToUUID::Operation(string_t input, hugeint_t &result, Vector &result_vector,
                                  CastParameters &parameters) {
	// BLOB must be exactly 16 bytes for UUID
	if (input.GetSize() != 16) {
		HandleCastError::AssignError("BLOB must be exactly 16 bytes to convert to UUID", parameters);
		return false;
	}

	auto data = const_data_ptr_cast(input.GetData());

	// Use the utility function from BaseUUID
	result = BaseUUID::FromBlob(data);

	return true;
}

template <>
bool TryCastBlobToUUID::Operation(string_t input, hugeint_t &result, bool strict) {
	// BLOB must be exactly 16 bytes for UUID
	if (input.GetSize() != 16) {
		return false;
	}

	auto data = const_data_ptr_cast(input.GetData());

	// Use the utility function from BaseUUID
	result = BaseUUID::FromBlob(data);

	return true;
}

//===--------------------------------------------------------------------===//
// Cast From UUID To UHUGEINT
//===--------------------------------------------------------------------===//
template <>
uhugeint_t CastFromUUIDToUHugeint::Operation(hugeint_t input) {
	return BaseUUID::ToUHugeint(input);
}

//===--------------------------------------------------------------------===//
// Cast From UHUGEINT To UUID
//===--------------------------------------------------------------------===//
template <>
hugeint_t CastFromUHugeintToUUID::Operation(uhugeint_t input) {
	return BaseUUID::FromUHugeint(input);
}

//===--------------------------------------------------------------------===//
// Cast To Geometry
//===--------------------------------------------------------------------===//
template <>
bool TryCastToGeometry::Operation(string_t input, string_t &result, Vector &result_vector, CastParameters &parameters) {
	auto &heap = StringVector::GetStringHeap(result_vector);
	if (!parameters.error_message) {
		// Pass the query location of the cast source if available.
		return Geometry::FromString(input, result, heap, parameters.strict,
		                            parameters.cast_source ? parameters.cast_source->GetQueryLocation()
		                                                   : QueryLocation());
	}
	// the caller collects errors (e.g. TRY_CAST) - report malformed WKT as a cast error
	string error_message;
	if (Geometry::TryFromString(input, result, heap, error_message)) {
		return true;
	}
	HandleCastError::AssignError(error_message, parameters);
	return false;
}

template <>
bool TryCastToGeography::Operation(string_t input, string_t &result, Vector &result_vector,
                                   CastParameters &parameters) {
	// Parse the WKT text into WKB, then validate the canonical GEOGRAPHY coordinate ranges.
	if (!TryCastToGeometry::Operation(input, result, result_vector, parameters)) {
		return false;
	}
	if (!Geometry::IsValidGeography(result)) {
		HandleCastError::AssignError("Geometry coordinates are outside the canonical GEOGRAPHY ranges "
		                             "(longitude/X must be within [-180, 180], latitude/Y within [-90, 90])",
		                             parameters);
		return false;
	}
	return true;
}

//===--------------------------------------------------------------------===//
// Cast To Date
//===--------------------------------------------------------------------===//
static TextParsed TryConvertDateCast(string_t input, date_t &result, bool strict) {
	return TextParse::WithDuckDBForm(
	    strict, [&](auto form) { return TextParse::Date<decltype(form)>(input.GetData(), input.GetSize(), result); });
}

template <>
bool TryCastErrorMessage::Operation(string_t input, date_t &result, CastParameters &parameters) {
	switch (TryConvertDateCast(input, result, parameters.strict).failure) {
	case TextFailure::NONE:
		return true;
	case TextFailure::RANGE:
	case TextFailure::MONTH:
		HandleCastError::AssignError(Date::RangeError(input), parameters);
		return false;
	default:
		HandleCastError::AssignError(Date::FormatError(input), parameters);
		return false;
	}
}

template <>
bool TryCast::Operation(string_t input, date_t &result, bool strict) {
	return TryConvertDateCast(input, result, strict).Ok();
}

template <>
date_t Cast::Operation(string_t input) {
	date_t result;
	switch (TryConvertDateCast(input, result, false).failure) {
	case TextFailure::NONE:
		return result;
	case TextFailure::RANGE:
	case TextFailure::MONTH:
		throw ConversionException(Date::RangeError(input));
	default:
		throw ConversionException(Date::FormatError(input));
	}
}

//===--------------------------------------------------------------------===//
// Cast To Time
//===--------------------------------------------------------------------===//
template <>
bool TryCastErrorMessage::Operation(string_t input, dtime_t &result, CastParameters &parameters) {
	if (!TryCast::Operation<string_t, dtime_t>(input, result, parameters.strict)) {
		HandleCastError::AssignError(Time::ConversionError(input), parameters);
		return false;
	}
	return true;
}

template <>
bool TryCast::Operation(string_t input, dtime_t &result, bool strict) {
	return TextParse::WithDuckDBForm(strict, [&](auto form) {
		return TextParse::Time<decltype(form)>(input.GetData(), input.GetSize(), result).Ok();
	});
}

template <>
dtime_t Cast::Operation(string_t input) {
	return Time::FromCString(input.GetData(), input.GetSize());
}

//===--------------------------------------------------------------------===//
// Cast To Time (ns)
//===--------------------------------------------------------------------===//
template <>
bool TryCastErrorMessage::Operation(string_t input, dtime_ns_t &result, CastParameters &parameters) {
	if (!TryCast::Operation<string_t, dtime_ns_t>(input, result, parameters.strict)) {
		HandleCastError::AssignError(Time::ConversionError(input), parameters);
		return false;
	}
	return true;
}

template <>
bool TryCast::Operation(string_t input, dtime_ns_t &result, bool strict) {
	return TextParse::WithDuckDBForm(strict, [&](auto form) {
		return TextParse::Time<decltype(form)>(input.GetData(), input.GetSize(), result).Ok();
	});
}

template <>
dtime_ns_t Cast::Operation(string_t input) {
	dtime_ns_t result;
	if (!TryCast::Operation(input, result, false)) {
		throw ConversionException(Time::ConversionError(input));
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Cast To TimeTZ
//===--------------------------------------------------------------------===//
template <>
bool TryCastErrorMessage::Operation(string_t input, dtime_tz_t &result, CastParameters &parameters) {
	if (!TryCast::Operation<string_t, dtime_tz_t>(input, result, parameters.strict)) {
		HandleCastError::AssignError(Time::ConversionError(input), parameters);
		return false;
	}
	return true;
}

template <>
bool TryCast::Operation(string_t input, dtime_tz_t &result, bool strict) {
	idx_t pos;
	bool has_offset;
	return Time::TryConvertTimeTZ(input.GetData(), input.GetSize(), pos, result, has_offset, strict);
}

template <>
dtime_tz_t Cast::Operation(string_t input) {
	dtime_tz_t result;
	if (!TryCast::Operation(input, result, false)) {
		throw ConversionException(Time::ConversionError(input));
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Cast To Timestamp
//===--------------------------------------------------------------------===//
static TextParsed TryConvertTimestampCast(string_t input, timestamp_t &result, bool strict) {
	return TextParse::WithDuckDBForm(strict, [&](auto form) {
		return TextParse::Timestamp<decltype(form)>(input.GetData(), input.GetSize(), result);
	});
}

template <>
bool TryCastErrorMessage::Operation(string_t input, timestamp_t &result, CastParameters &parameters) {
	switch (TryConvertTimestampCast(input, result, parameters.strict).failure) {
	case TextFailure::NONE:
	case TextFailure::OFFSET:
		return true;
	case TextFailure::RANGE:
	case TextFailure::MONTH:
		HandleCastError::AssignError(Timestamp::RangeError(input), parameters);
		return false;
	default:
		HandleCastError::AssignError(Timestamp::FormatError(input), parameters);
		return false;
	}
}

template <>
bool TryCastErrorMessage::Operation(string_t input, timestamp_tz_t &result, CastParameters &parameters) {
	timestamp_t us;
	switch (Timestamp::TryConvertTimestamp(input.GetData(), input.GetSize(), us, true, nullptr, parameters.strict)) {
	case TimestampCastResult::SUCCESS:
	case TimestampCastResult::STRICT_UTC:
		return TryCastTimestampBase<timestamp_t, timestamp_tz_t>(us, result, true);
		;
	case TimestampCastResult::ERROR_INCORRECT_FORMAT:
		HandleCastError::AssignError(Timestamp::FormatError(input), parameters);
		break;
	case TimestampCastResult::ERROR_NON_UTC_TIMEZONE:
		HandleCastError::AssignError(Timestamp::UnsupportedTimezoneError(input), parameters);
		break;
	case TimestampCastResult::ERROR_RANGE:
		HandleCastError::AssignError(Timestamp::RangeError(input), parameters);
		break;
	}
	return false;
}

template <>
bool TryCastErrorMessage::Operation(string_t input, timestamp_tz_ns_t &result, CastParameters &parameters) {
	timestamp_ns_t ns;
	switch (Timestamp::TryConvertTimestamp(input.GetData(), input.GetSize(), ns, true, parameters.strict)) {
	case TimestampCastResult::SUCCESS:
	case TimestampCastResult::STRICT_UTC:
		return TryCastTimestampBase<timestamp_ns_t, timestamp_tz_ns_t>(ns, result, true);
	case TimestampCastResult::ERROR_INCORRECT_FORMAT:
		HandleCastError::AssignError(Timestamp::FormatError(input), parameters);
		break;
	case TimestampCastResult::ERROR_NON_UTC_TIMEZONE:
		HandleCastError::AssignError(Timestamp::UnsupportedTimezoneError(input), parameters);
		break;
	case TimestampCastResult::ERROR_RANGE:
		HandleCastError::AssignError(Timestamp::RangeError(input), parameters);
		break;
	}
	return false;
}

static bool TimestampParsed(TimestampCastResult result) {
	return result == TimestampCastResult::SUCCESS || result == TimestampCastResult::STRICT_UTC;
}

template <>
bool TryCast::Operation(string_t input, timestamp_t &result, bool strict) {
	const auto failure = TryConvertTimestampCast(input, result, strict).failure;
	return failure == TextFailure::NONE || failure == TextFailure::OFFSET;
}

template <>
bool TryCast::Operation(string_t input, timestamp_ns_t &result, bool strict) {
	return TryParseTimestamp(input, result, strict);
}

template <>
bool TryCast::Operation(string_t input, timestamp_tz_t &result, bool strict) {
	timestamp_t us;
	return TimestampParsed(
	           Timestamp::TryConvertTimestamp(input.GetData(), input.GetSize(), us, true, nullptr, strict)) &&
	       TryCastTimestampBase<timestamp_t, timestamp_tz_t>(us, result, strict);
}

template <>
bool TryCast::Operation(string_t input, timestamp_tz_ns_t &result, bool strict) {
	timestamp_ns_t ns;
	return TimestampParsed(Timestamp::TryConvertTimestamp(input.GetData(), input.GetSize(), ns, true, strict)) &&
	       TryCastTimestampBase<timestamp_ns_t, timestamp_tz_ns_t>(ns, result, strict);
}

template <>
timestamp_t Cast::Operation(string_t input) {
	return Timestamp::FromCString(input.GetData(), input.GetSize(), false);
}

template <>
timestamp_tz_t Cast::Operation(string_t input) {
	const auto us = Timestamp::FromCString(input.GetData(), input.GetSize(), true);
	return CastTimestampPrecisionOperation<timestamp_t, timestamp_tz_t>(us);
}

template <>
timestamp_tz_ns_t Cast::Operation(string_t input) {
	int32_t nanos;
	const auto us = Timestamp::FromCString(input.GetData(), input.GetSize(), true, &nanos);
	timestamp_ns_t ns;
	if (!Timestamp::TryFromTimestampNanos(us, nanos, ns)) {
		throw ConversionException(Timestamp::RangeError(input));
	}
	return CastTimestampPrecisionOperation<timestamp_ns_t, timestamp_tz_ns_t>(ns);
}

template <>
timestamp_ns_t Cast::Operation(string_t input) {
	int32_t nanos;
	const auto ts = Timestamp::FromCString(input.GetData(), input.GetSize(), false, &nanos);
	timestamp_ns_t result;
	if (!Timestamp::TryFromTimestampNanos(ts, nanos, result)) {
		throw ConversionException(Timestamp::RangeError(input));
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Cast From Interval
//===--------------------------------------------------------------------===//
template <>
bool TryCastErrorMessage::Operation(string_t input, interval_t &result, CastParameters &parameters) {
	return Interval::FromCString(input.GetData(), input.GetSize(), result, parameters.error_message, parameters.strict);
}

//===--------------------------------------------------------------------===//
// Cast to hugeint / uhugeint
//===--------------------------------------------------------------------===//
template <>
bool TryCast::Operation(string_t input, hugeint_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}

template <>
bool TryCast::Operation(string_t input, uhugeint_t &result, bool strict) {
	return TryParseNumber(input, result, strict, '.');
}

//===--------------------------------------------------------------------===//
// Decimal String Cast
//===--------------------------------------------------------------------===//

template <class T>
static bool TryParseDecimal(string_t input, T &result, CastParameters &parameters, uint32_t width, uint32_t scale,
                            char separator) {
	if (TextParse::Decimal(input.GetData(), input.GetSize(), TextParse::Limit(input), separator, width, scale, result)
	        .Ok()) {
		return true;
	}
	HandleCastError::AssignStringToDecimalError(input, width, scale, separator, parameters);
	return false;
}

template <>
bool TryCastToDecimal::Operation(string_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, '.');
}

template <>
bool TryCastToDecimal::Operation(string_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, '.');
}

template <>
bool TryCastToDecimal::Operation(string_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, '.');
}

template <>
bool TryCastToDecimal::Operation(string_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, '.');
}

template <>
bool TryCastToDecimalCommaSeparated::Operation(string_t input, int16_t &result, CastParameters &parameters,
                                               uint32_t width, uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, ',');
}

template <>
bool TryCastToDecimalCommaSeparated::Operation(string_t input, int32_t &result, CastParameters &parameters,
                                               uint32_t width, uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, ',');
}

template <>
bool TryCastToDecimalCommaSeparated::Operation(string_t input, int64_t &result, CastParameters &parameters,
                                               uint32_t width, uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, ',');
}

template <>
bool TryCastToDecimalCommaSeparated::Operation(string_t input, hugeint_t &result, CastParameters &parameters,
                                               uint32_t width, uint32_t scale) {
	return TryParseDecimal(input, result, parameters, width, scale, ',');
}

template <>
string_t StringCastFromDecimal::Operation(int16_t input, uint32_t width, uint32_t scale, StringHeap &heap) {
	return DecimalToString::Format<int16_t>(input, width, scale, heap);
}

template <>
string_t StringCastFromDecimal::Operation(int32_t input, uint32_t width, uint32_t scale, StringHeap &heap) {
	return DecimalToString::Format<int32_t>(input, width, scale, heap);
}

template <>
string_t StringCastFromDecimal::Operation(int64_t input, uint32_t width, uint32_t scale, StringHeap &heap) {
	return DecimalToString::Format<int64_t>(input, width, scale, heap);
}

template <>
string_t StringCastFromDecimal::Operation(hugeint_t input, uint32_t width, uint32_t scale, StringHeap &heap) {
	return DecimalToString::Format<hugeint_t>(input, width, scale, heap);
}

template <>
string_t StringCastFromDecimal::Operation(bignum_t input, uint32_t width, uint32_t scale, StringHeap &heap) {
	return heap.AddString(Decimal::ToString(input, width, scale));
}

//===--------------------------------------------------------------------===//
// Decimal Casts
//===--------------------------------------------------------------------===//
// Decimal <-> Bool
//===--------------------------------------------------------------------===//
template <class T, class OP = NumericHelper>
bool TryCastBoolToDecimal(bool input, T &result, CastParameters &parameters, uint32_t width, uint32_t scale) {
	// a decimal without integer digits cannot hold true
	if (input && width <= scale) {
		string error = StringUtil::Format("Could not cast value true to DECIMAL(%d,%d)", width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = UnsafeNumericCast<T>(input ? OP::POWERS_OF_TEN[scale] : 0);
	return true;
}

template <>
bool TryCastToDecimal::Operation(bool input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBoolToDecimal<int16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(bool input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBoolToDecimal<int32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(bool input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBoolToDecimal<int64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(bool input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBoolToDecimal<hugeint_t, Hugeint>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(int16_t input, bool &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCast::Operation<int16_t, bool>(input, result);
}

template <>
bool TryCastFromDecimal::Operation(int32_t input, bool &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCast::Operation<int32_t, bool>(input, result);
}

template <>
bool TryCastFromDecimal::Operation(int64_t input, bool &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCast::Operation<int64_t, bool>(input, result);
}

template <>
bool TryCastFromDecimal::Operation(hugeint_t input, bool &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCast::Operation<hugeint_t, bool>(input, result);
}

//===--------------------------------------------------------------------===//
// Numeric -> Decimal Cast
//===--------------------------------------------------------------------===//
struct SignedToDecimalOperator {
	template <class SRC, class DST>
	static bool Operation(SRC input, DST max_width) {
		return int64_t(input) >= int64_t(max_width) || int64_t(input) <= int64_t(-max_width);
	}
};

struct UnsignedToDecimalOperator {
	template <class SRC, class DST>
	static bool Operation(SRC input, DST max_width) {
		return uint64_t(input) >= uint64_t(max_width);
	}
};

template <class SRC, class DST, class OP = SignedToDecimalOperator>
bool StandardNumericToDecimalCast(SRC input, DST &result, CastParameters &parameters, uint32_t width, uint32_t scale) {
	// check for overflow
	DST max_width = UnsafeNumericCast<DST>(NumericHelper::POWERS_OF_TEN[width - scale]);
	if (OP::template Operation<SRC, DST>(input, max_width)) {
		string error = StringUtil::Format("Could not cast value %d to DECIMAL(%d,%d)", input, width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = UnsafeNumericCast<DST>(DST(input) * NumericHelper::POWERS_OF_TEN[scale]);
	return true;
}

template <class SRC>
bool NumericToHugeDecimalCast(SRC input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                              uint32_t scale) {
	// check for overflow
	hugeint_t max_width = Hugeint::POWERS_OF_TEN[width - scale];
	hugeint_t hinput = Hugeint::Convert(input);
	if (hinput >= max_width || hinput <= -max_width) {
		string error = StringUtil::Format("Could not cast value %s to DECIMAL(%d,%d)", hinput.ToString(), width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = hinput * Hugeint::POWERS_OF_TEN[scale];
	return true;
}

//===--------------------------------------------------------------------===//
// Cast int8_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(int8_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int8_t, int16_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int8_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int8_t, int32_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int8_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int8_t, int64_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int8_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<int8_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Cast int16_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(int16_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int16_t, int16_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int16_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int16_t, int32_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int16_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int16_t, int64_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int16_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<int16_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Cast int32_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(int32_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int32_t, int16_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int32_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int32_t, int32_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int32_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int32_t, int64_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int32_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<int32_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Cast int64_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(int64_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int64_t, int16_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int64_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int64_t, int32_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int64_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<int64_t, int64_t>(input, result, parameters, width, scale);
}
template <>
bool TryCastToDecimal::Operation(int64_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<int64_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Cast uint8_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(uint8_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint8_t, int16_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                 scale);
}
template <>
bool TryCastToDecimal::Operation(uint8_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint8_t, int32_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                 scale);
}
template <>
bool TryCastToDecimal::Operation(uint8_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint8_t, int64_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                 scale);
}
template <>
bool TryCastToDecimal::Operation(uint8_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<uint8_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Cast uint16_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(uint16_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint16_t, int16_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint16_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint16_t, int32_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint16_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint16_t, int64_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint16_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<uint16_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Cast uint32_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(uint32_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint32_t, int16_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint32_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint32_t, int32_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint32_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint32_t, int64_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint32_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<uint32_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Cast uint64_t -> Decimal
//===--------------------------------------------------------------------===//
template <>
bool TryCastToDecimal::Operation(uint64_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint64_t, int16_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint64_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint64_t, int32_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint64_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return StandardNumericToDecimalCast<uint64_t, int64_t, UnsignedToDecimalOperator>(input, result, parameters, width,
	                                                                                  scale);
}
template <>
bool TryCastToDecimal::Operation(uint64_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return NumericToHugeDecimalCast<uint64_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Hugeint -> Decimal Cast
//===--------------------------------------------------------------------===//
template <class DST>
bool HugeintToDecimalCast(hugeint_t input, DST &result, CastParameters &parameters, uint32_t width, uint32_t scale) {
	// check for overflow
	hugeint_t max_width = Hugeint::POWERS_OF_TEN[width - scale];
	if (input >= max_width || input <= -max_width) {
		string error = StringUtil::Format("Could not cast value %s to DECIMAL(%d,%d)", input.ToString(), width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = Hugeint::Cast<DST>(input * Hugeint::POWERS_OF_TEN[scale]);
	return true;
}

template <>
bool TryCastToDecimal::Operation(hugeint_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return HugeintToDecimalCast<int16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(hugeint_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return HugeintToDecimalCast<int32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(hugeint_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return HugeintToDecimalCast<int64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(hugeint_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return HugeintToDecimalCast<hugeint_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Uhugeint -> Decimal Cast
//===--------------------------------------------------------------------===//
template <class DST>
bool UhugeintToDecimalCast(uhugeint_t input, DST &result, CastParameters &parameters, uint32_t width, uint32_t scale) {
	// check for overflow
	uhugeint_t max_width = Uhugeint::POWERS_OF_TEN[width - scale];
	if (input >= max_width) {
		string error = StringUtil::Format("Could not cast value %s to DECIMAL(%d,%d)", input.ToString(), width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = Uhugeint::Cast<DST>(input * Uhugeint::POWERS_OF_TEN[scale]);
	return true;
}

template <>
bool TryCastToDecimal::Operation(uhugeint_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return UhugeintToDecimalCast<int16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uhugeint_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return UhugeintToDecimalCast<int32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uhugeint_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return UhugeintToDecimalCast<int64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uhugeint_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return UhugeintToDecimalCast<hugeint_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Float/Double -> Decimal Cast
//===--------------------------------------------------------------------===//
template <class SRC, class DST>
bool DoubleToDecimalCast(SRC input, DST &result, CastParameters &parameters, uint32_t width, uint32_t scale) {
	double value = input * NumericHelper::DOUBLE_POWERS_OF_TEN[scale];
	double roundedValue = RoundToNearestAwayFromZero(value);
	if (roundedValue <= -NumericHelper::DOUBLE_POWERS_OF_TEN[width] ||
	    roundedValue >= NumericHelper::DOUBLE_POWERS_OF_TEN[width] || !Value::IsFinite(roundedValue)) {
		string error = StringUtil::Format("Could not cast value %f to DECIMAL(%d,%d)", input, width, scale);
		HandleCastError::AssignError(error, parameters,
		                             Value::IsNan(input) ? HandleCastError::FEATURE_NOT_SUPPORTED
		                                                 : HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	// For some reason PG does not use statistical rounding here (even though it _does_ for integers...)
	result = Cast::Operation<double, DST>(roundedValue);
	return true;
}

template <>
bool TryCastToDecimal::Operation(float input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<float, int16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(float input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<float, int32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(float input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<float, int64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(float input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<float, hugeint_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(double input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<double, int16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(double input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<double, int32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(double input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<double, int64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(double input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return DoubleToDecimalCast<double, hugeint_t>(input, result, parameters, width, scale);
}

//===--------------------------------------------------------------------===//
// Decimal -> Numeric Cast
//===--------------------------------------------------------------------===//
template <class SRC, class DST>
bool TryCastDecimalToNumeric(SRC input, DST &result, CastParameters &parameters, uint32_t scale) {
	// Round away from 0.
	const auto power = NumericHelper::POWERS_OF_TEN[scale];
	// https://graphics.stanford.edu/~seander/bithacks.html#ConditionalNegate
	const auto fNegate = int64_t(input < 0);
	const auto rounding = ((power ^ -fNegate) + fNegate) / 2;
	const auto scaled_value = (input + rounding) / power;
	if (!TryCast::Operation<SRC, DST>(UnsafeNumericCast<SRC>(scaled_value), result)) {
		string error = StringUtil::Format("Failed to cast decimal value %d to type %s", scaled_value, GetTypeId<DST>());
		HandleCastError::AssignError(error, parameters);
		return false;
	}
	return true;
}

template <class DST>
bool TryCastHugeDecimalToNumeric(hugeint_t input, DST &result, CastParameters &parameters, uint32_t scale) {
	const auto power = Hugeint::POWERS_OF_TEN[scale];
	const auto rounding = ((input < 0) ? -power : power) / 2;
	auto scaled_value = (input + rounding) / power;
	if (!TryCast::Operation<hugeint_t, DST>(scaled_value, result)) {
		string error = StringUtil::Format("Failed to cast decimal value %s to type %s",
		                                  ConvertToString::Operation(scaled_value), GetTypeId<DST>());
		HandleCastError::AssignError(error, parameters);
		return false;
	}
	return true;
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> int8_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, int8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, int8_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, int8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, int8_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, int8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, int8_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, int8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<int8_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> int16_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, int16_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, int16_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, int16_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<int16_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> int32_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, int32_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, int32_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, int32_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<int32_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> int64_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, int64_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, int64_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, int64_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<int64_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> uint8_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, uint8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, uint8_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, uint8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, uint8_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, uint8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, uint8_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, uint8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<uint8_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> uint16_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, uint16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, uint16_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, uint16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, uint16_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, uint16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, uint16_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, uint16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<uint16_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> uint32_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, uint32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, uint32_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, uint32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, uint32_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, uint32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, uint32_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, uint32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<uint32_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> uint64_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, uint64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, uint64_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, uint64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, uint64_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, uint64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, uint64_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, uint64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<uint64_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> hugeint_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, hugeint_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, hugeint_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, hugeint_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<hugeint_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Cast Decimal -> uhugeint_t
//===--------------------------------------------------------------------===//
template <>
bool TryCastFromDecimal::Operation(int16_t input, uhugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int16_t, uhugeint_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int32_t input, uhugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int32_t, uhugeint_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(int64_t input, uhugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToNumeric<int64_t, uhugeint_t>(input, result, parameters, scale);
}
template <>
bool TryCastFromDecimal::Operation(hugeint_t input, uhugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastHugeDecimalToNumeric<uhugeint_t>(input, result, parameters, scale);
}

//===--------------------------------------------------------------------===//
// Decimal -> Float/Double Cast
//===--------------------------------------------------------------------===//
template <class SRC, class DST>
static bool IsRepresentableExactly(SRC input, DST);

template <>
bool IsRepresentableExactly(int16_t input, float dst) {
	return true;
}

const int64_t MAX_INT_REPRESENTABLE_IN_FLOAT = 0x001000000LL;
const int64_t MAX_INT_REPRESENTABLE_IN_DOUBLE = 0x0020000000000000LL;

template <>
bool IsRepresentableExactly(int32_t input, float dst) {
	return (input <= MAX_INT_REPRESENTABLE_IN_FLOAT && input >= -MAX_INT_REPRESENTABLE_IN_FLOAT);
}

template <>
bool IsRepresentableExactly(int64_t input, float dst) {
	return (input <= MAX_INT_REPRESENTABLE_IN_FLOAT && input >= -MAX_INT_REPRESENTABLE_IN_FLOAT);
}

template <>
bool IsRepresentableExactly(hugeint_t input, float dst) {
	return (input <= MAX_INT_REPRESENTABLE_IN_FLOAT && input >= -MAX_INT_REPRESENTABLE_IN_FLOAT);
}

template <>
bool IsRepresentableExactly(int16_t input, double dst) {
	return true;
}

template <>
bool IsRepresentableExactly(int32_t input, double dst) {
	return true;
}

template <>
bool IsRepresentableExactly(int64_t input, double dst) {
	return (input <= MAX_INT_REPRESENTABLE_IN_DOUBLE && input >= -MAX_INT_REPRESENTABLE_IN_DOUBLE);
}

template <>
bool IsRepresentableExactly(hugeint_t input, double dst) {
	return (input <= MAX_INT_REPRESENTABLE_IN_DOUBLE && input >= -MAX_INT_REPRESENTABLE_IN_DOUBLE);
}

template <class SRC, class DST>
static bool CanUseDecimalFloatingPointFastPath(SRC input, uint32_t scale) {
	return duckdb_fast_float::binary_format<DST>::min_exponent_fast_path() <= -int64_t(scale) &&
	       -int64_t(scale) <= duckdb_fast_float::binary_format<DST>::max_exponent_fast_path() &&
	       IsRepresentableExactly<SRC, DST>(input, DST(0.0));
}

//! Rounds magnitude * 10^-scale to the nearest float from its full decimal digits
template <class DST>
static bool TryCastDecimalDigitsToFloatingPoint(hugeint_t magnitude, uint32_t scale, DST &result) {
	constexpr uint32_t width = DecimalWidth<hugeint_t>::max;
	char decimal_buffer[DecimalWidth<hugeint_t>::max + 3];
	auto len = DecimalToString::DecimalLength<hugeint_t>(magnitude, width, scale);
	D_ASSERT(len <= static_cast<int>(sizeof(decimal_buffer)));
	DecimalToString::FormatDecimal<hugeint_t>(magnitude, width, scale, decimal_buffer, UnsafeNumericCast<idx_t>(len));
	auto parse_result =
	    duckdb_fast_float::from_chars(decimal_buffer, decimal_buffer + UnsafeNumericCast<idx_t>(len), result);
	return parse_result.ec == std::errc();
}

template <class DST>
static bool TryCastDecimalToFloatingPointRounded(hugeint_t input, DST &result, uint32_t scale) {
	using binary = duckdb_fast_float::binary_format<DST>;
	const bool negative = input < 0;
	if (negative) {
		Hugeint::NegateInPlace(input);
	}
	int64_t exponent = -int64_t(scale);
	uint64_t mantissa = input.lower;
	uint64_t remainder = 0;
	if (input.upper != 0) {
		// drop the fewest low digits that make the rest fit a uint64_t: as many as upper has, at most 19
		const auto upper = static_cast<uint64_t>(input.upper);
		const auto dropped_digits = NumericHelper::UnsignedLength<uint64_t>(upper);
		mantissa =
		    Uint128DivRem64Portable(upper, input.lower, Uhugeint::POWERS_OF_TEN[dropped_digits].lower, remainder);
		exponent += dropped_digits;
	}
	// Eisel-Lemire; a truncated mantissa is only usable if mantissa + 1 rounds to the same float
	auto rounded = duckdb_fast_float::compute_float<binary>(exponent, mantissa);
	const bool truncation_matters =
	    remainder != 0 && (mantissa == NumericLimits<uint64_t>::Maximum() ||
	                       rounded != duckdb_fast_float::compute_float<binary>(exponent, mantissa + 1));
	if (truncation_matters || rounded.power2 < 0) {
		if (!TryCastDecimalDigitsToFloatingPoint<DST>(input, scale, result)) {
			return false;
		}
		if (negative) {
			result = -result;
		}
		return true;
	}
	duckdb_fast_float::to_float(negative, rounded, result);
	return true;
}

template <class SRC, class DST>
bool TryCastDecimalToFloatingPoint(SRC input, DST &result, uint32_t scale) {
	if (scale == 0 || CanUseDecimalFloatingPointFastPath<SRC, DST>(input, scale)) {
		// Fast path, integer and decimal exponent are representable exactly as a float/double
		result = Cast::Operation<SRC, DST>(input) / DST(NumericHelper::DOUBLE_POWERS_OF_TEN[scale]);
		return true;
	}
	return TryCastDecimalToFloatingPointRounded<DST>(hugeint_t(input), result, scale);
}

// DECIMAL -> FLOAT
template <>
bool TryCastFromDecimal::Operation(int16_t input, float &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<int16_t, float>(input, result, scale);
}

template <>
bool TryCastFromDecimal::Operation(int32_t input, float &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<int32_t, float>(input, result, scale);
}

template <>
bool TryCastFromDecimal::Operation(int64_t input, float &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<int64_t, float>(input, result, scale);
}

template <>
bool TryCastFromDecimal::Operation(hugeint_t input, float &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<hugeint_t, float>(input, result, scale);
}

// DECIMAL -> DOUBLE
template <>
bool TryCastFromDecimal::Operation(int16_t input, double &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<int16_t, double>(input, result, scale);
}

template <>
bool TryCastFromDecimal::Operation(int32_t input, double &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<int32_t, double>(input, result, scale);
}

template <>
bool TryCastFromDecimal::Operation(int64_t input, double &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<int64_t, double>(input, result, scale);
}

template <>
bool TryCastFromDecimal::Operation(hugeint_t input, double &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastDecimalToFloatingPoint<hugeint_t, double>(input, result, scale);
}

//===--------------------------------------------------------------------===//
// Decimal Casts of the bignum_t tier (width > 38), and BIGNUM as a decimal with scale 0
//===--------------------------------------------------------------------===//
//! The BIGNUM blob of an integer
static void IntegerToBignumBlob(hugeint_t value, string &result) {
	DecimalHelper<bignum_t>::FromInteger(value, result);
}

static void IntegerToBignumBlob(uhugeint_t value, string &result) {
	DecimalHelper<bignum_t>::FromInteger(value, result);
}

static void IntegerToBignumBlob(bool value, string &result) {
	DecimalHelper<bignum_t>::FromInteger(hugeint_t(value ? 1 : 0), result);
}

template <class SRC>
static void IntegerToBignumBlob(SRC value, string &result) {
	DecimalHelper<bignum_t>::FromInteger(Hugeint::Convert(value), result);
}

//! Scales an integer to the bignum_t tier, false if it does not fit the width
template <class SRC>
static bool TryCastIntegerToBignumDecimal(SRC input, bignum_t &result, Vector &result_vector,
                                          CastParameters &parameters, uint32_t width, uint32_t scale) {
	WideDecimalCastState fallback(parameters.context);
	auto &state = parameters.local_state ? parameters.local_state->Cast<WideDecimalCastState>() : fallback;
	IntegerToBignumBlob(input, state.unscaled_blob);
	auto &rescale_state = state.GetRescaleState();
	rescale_state.Reset();
	auto rescaled = DecimalHelper<bignum_t>::Rescale(rescale_state, bignum_t(string_t(state.unscaled_blob)), 0, scale);
	if (!DecimalHelper<bignum_t>::FitsWidth(rescaled, width)) {
		string error = StringUtil::Format("Could not cast value %s to DECIMAL(%d,%d)",
		                                  ConvertToString::Operation(input), width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = bignum_t(StringVector::AddStringOrBlob(result_vector, rescaled.data));
	return true;
}

//! Scales a BIGNUM to a fixed-size decimal tier, false if it does not fit the width
template <class DST>
static bool TryCastBignumToDecimal(bignum_t input, DST &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	string blob;
	hugeint_t value;
	if (!DecimalHelper<bignum_t>::TryRescale(input, 0, width, scale, blob, parameters.context) ||
	    !DecimalHelper<bignum_t>::TryToHugeint(bignum_t(string_t(blob)), value)) {
		string error = StringUtil::Format("Could not cast value %s to DECIMAL(%d,%d)", Bignum::BignumToVarchar(input),
		                                  width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = Cast::Operation<hugeint_t, DST>(value);
	return true;
}

template <class SRC>
static bool TryCastDoubleToBignumDecimal(SRC input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                         uint32_t width, uint32_t scale) {
	string blob;
	if (!DecimalHelper<bignum_t>::TryFromDouble(static_cast<double>(input), width, scale, blob, parameters.context)) {
		string error = StringUtil::Format("Could not cast value %f to DECIMAL(%d,%d)", input, width, scale);
		HandleCastError::AssignError(error, parameters,
		                             Value::IsNan(input) ? HandleCastError::FEATURE_NOT_SUPPORTED
		                                                 : HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = DecimalHelper<bignum_t>::Store(result_vector, blob);
	return true;
}

template <char decimal_separator>
static bool TryCastStringToBignumDecimal(string_t input, bignum_t &result, Vector &result_vector,
                                         CastParameters &parameters, uint32_t width, uint32_t scale) {
	string blob;
	if (!DecimalHelper<bignum_t>::TryParse(input.GetData(), input.GetSize(), width, scale, blob, decimal_separator,
	                                       parameters.context)) {
		HandleCastError::AssignStringToDecimalError(input, width, scale, decimal_separator, parameters);
		return false;
	}
	result = DecimalHelper<bignum_t>::Store(result_vector, blob);
	return true;
}

//! Rounds a decimal of the bignum_t tier to an integer
static string RoundBignumDecimal(bignum_t input, uint32_t scale, optional_ptr<ClientContext> context = nullptr) {
	return DecimalHelper<bignum_t>::Rescale(input, scale, 0, context);
}

template <class DST>
static bool TryCastBignumDecimalToNumeric(bignum_t input, DST &result, CastParameters &parameters, uint32_t width,
                                          uint32_t scale) {
	auto rounded = RoundBignumDecimal(input, scale, parameters.context);
	bool strict = false;
	if (!Bignum::BignumToInt<DST>(bignum_t(string_t(rounded)), result, strict)) {
		string error = StringUtil::Format("Failed to cast decimal value %s to type %s",
		                                  DecimalHelper<bignum_t>::ToString(input, width, scale), GetTypeId<DST>());
		HandleCastError::AssignError(error, parameters);
		return false;
	}
	return true;
}

template <class DST>
static bool TryCastBignumDecimalToFloatingPoint(bignum_t input, DST &result, CastParameters &parameters, uint32_t width,
                                                uint32_t scale) {
	auto context = parameters.context;
	auto state = parameters.local_state ? &parameters.local_state->Cast<WideDecimalCastState>() : nullptr;
	const bool success = state ? DecimalHelper<bignum_t>::TryToFloating(state->GetFormattingState(), state->formatted,
	                                                                    input, scale, result)
	                           : DecimalHelper<bignum_t>::TryToFloating(input, scale, result, context);
	if (!success) {
		string error =
		    StringUtil::Format("Casting value \"%s\" to type %s failed: value is out of range!",
		                       DecimalHelper<bignum_t>::ToString(input, width, scale, context), GetTypeId<DST>());
		HandleCastError::AssignError(error, parameters);
		return false;
	}
	return true;
}

//! A fixed-size decimal rounds to an integer BIGNUM
template <class SRC>
static bool CastDecimalToBignum(SRC input, bignum_t &result, Vector &result_vector, uint32_t scale) {
	string unscaled;
	IntegerToBignumBlob(hugeint_t(input), unscaled);
	result = DecimalHelper<bignum_t>::Store(result_vector, RoundBignumDecimal(bignum_t(string_t(unscaled)), scale));
	return true;
}

// Decimal -> bignum_t
template <>
bool TryCastToDecimal::Operation(bool input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<bool>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(int8_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<int8_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(int16_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<int16_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(int32_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<int32_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(int64_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<int64_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(hugeint_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<hugeint_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uhugeint_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<uhugeint_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uint8_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<uint8_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uint16_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<uint16_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uint32_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<uint32_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(uint64_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastIntegerToBignumDecimal<uint64_t>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(float input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastDoubleToBignumDecimal<float>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(double input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastDoubleToBignumDecimal<double>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(string_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	return TryCastStringToBignumDecimal<'.'>(input, result, result_vector, parameters, width, scale);
}

template <>
bool TryCastToDecimalCommaSeparated::Operation(string_t input, bignum_t &result, Vector &result_vector,
                                               CastParameters &parameters, uint32_t width, uint32_t scale) {
	return TryCastStringToBignumDecimal<','>(input, result, result_vector, parameters, width, scale);
}

// BIGNUM -> Decimal
template <>
bool TryCastToDecimal::Operation(bignum_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBignumToDecimal<int16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(bignum_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBignumToDecimal<int32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(bignum_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBignumToDecimal<int64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(bignum_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                 uint32_t scale) {
	return TryCastBignumToDecimal<hugeint_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastToDecimal::Operation(bignum_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                 uint32_t width, uint32_t scale) {
	string blob;
	if (!DecimalHelper<bignum_t>::TryRescale(input, 0, width, scale, blob, parameters.context)) {
		string error = StringUtil::Format("Could not cast value %s to DECIMAL(%d,%d)", Bignum::BignumToVarchar(input),
		                                  width, scale);
		HandleCastError::AssignError(error, parameters, HandleCastError::NUMERIC_VALUE_OUT_OF_RANGE);
		return false;
	}
	result = DecimalHelper<bignum_t>::Store(result_vector, blob);
	return true;
}

// bignum_t -> Numeric
template <>
bool TryCastFromDecimal::Operation(bignum_t input, bool &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	result = !DecimalHelper<bignum_t>::IsZero(input);
	return true;
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, int8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<int8_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, int16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<int16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, int32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<int32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, int64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<int64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, hugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<hugeint_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, uhugeint_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<uhugeint_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, uint8_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<uint8_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, uint16_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<uint16_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, uint32_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<uint32_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, uint64_t &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToNumeric<uint64_t>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, float &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToFloatingPoint<float>(input, result, parameters, width, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, double &result, CastParameters &parameters, uint32_t width,
                                   uint32_t scale) {
	return TryCastBignumDecimalToFloatingPoint<double>(input, result, parameters, width, scale);
}

// Decimal -> BIGNUM
template <>
bool TryCastFromDecimal::Operation(int16_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                   uint32_t width, uint32_t scale) {
	return CastDecimalToBignum<int16_t>(input, result, result_vector, scale);
}

template <>
bool TryCastFromDecimal::Operation(int32_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                   uint32_t width, uint32_t scale) {
	return CastDecimalToBignum<int32_t>(input, result, result_vector, scale);
}

template <>
bool TryCastFromDecimal::Operation(int64_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                   uint32_t width, uint32_t scale) {
	return CastDecimalToBignum<int64_t>(input, result, result_vector, scale);
}

template <>
bool TryCastFromDecimal::Operation(hugeint_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                   uint32_t width, uint32_t scale) {
	return CastDecimalToBignum<hugeint_t>(input, result, result_vector, scale);
}

template <>
bool TryCastFromDecimal::Operation(bignum_t input, bignum_t &result, Vector &result_vector, CastParameters &parameters,
                                   uint32_t width, uint32_t scale) {
	result = DecimalHelper<bignum_t>::Store(result_vector, RoundBignumDecimal(input, scale));
	return true;
}

template <>
bool TryCast::Operation(dtime_ns_t input, dtime_tz_t &result, bool strict) {
	dtime_t micros;
	return TryCast::Operation(input, micros, strict) && TryCast::Operation(micros, result, strict);
}

template <>
bool TryCast::Operation(dtime_t input, interval_t &result, bool strict) {
	result.months = 0;
	result.days = 0;
	result.micros = input.value;
	return true;
}

template <>
bool TryCast::Operation(dtime_tz_t input, dtime_ns_t &result, bool strict) {
	return TryCast::Operation(input.time(), result, strict);
}

template <>
bool TryCast::Operation(interval_t input, dtime_t &result, bool strict) {
	// The fractional-day portion; months/days are ignored and negatives wrap
	// forward (PG semantics: '-2 hours' becomes '22:00:00').
	auto micros = input.micros % Interval::MICROS_PER_DAY;
	if (micros < 0) {
		micros += Interval::MICROS_PER_DAY;
	}
	result = dtime_t(micros);
	return true;
}

template <>
bool TryCast::Operation(timestamp_ms_t input, dtime_ns_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	return TryCast::Operation(Cast::Operation<timestamp_ms_t, dtime_t>(input), result, strict);
}

template <>
bool TryCast::Operation(timestamp_ms_t input, dtime_tz_t &result, bool strict) {
	timestamp_t micros;
	return TryCast::Operation(input, micros, strict) && TryCast::Operation(micros, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ns_t input, dtime_tz_t &result, bool strict) {
	timestamp_t micros;
	return TryCast::Operation(input, micros, strict) && TryCast::Operation(micros, result, strict);
}

template <>
bool TryCast::Operation(timestamp_ns_t input, timestamp_sec_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_ns_t, timestamp_sec_t>(input, result, strict);
}

template <>
bool TryCast::Operation(timestamp_sec_t input, dtime_ns_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	return TryCast::Operation(Cast::Operation<timestamp_sec_t, dtime_t>(input), result, strict);
}

template <>
bool TryCast::Operation(timestamp_sec_t input, dtime_tz_t &result, bool strict) {
	timestamp_t micros;
	return TryCast::Operation(input, micros, strict) && TryCast::Operation(micros, result, strict);
}

template <>
bool TryCast::Operation(timestamp_t input, dtime_ns_t &result, bool strict) {
	if (!input.IsFinite()) {
		return false;
	}
	return TryCast::Operation(Cast::Operation<timestamp_t, dtime_t>(input), result, strict);
}

template <>
bool TryCast::Operation(timestamp_tz_t input, timestamp_tz_ns_t &result, bool strict) {
	return TryCastTimestampBase<timestamp_tz_t, timestamp_tz_ns_t>(input, result, strict);
}

} // namespace duckdb
