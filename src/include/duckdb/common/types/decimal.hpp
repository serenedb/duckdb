//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/types/decimal.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/bswap.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/storage/storage_info.hpp"

#include <cstring>
#include <type_traits>

namespace duckdb {

struct bignum_t;

template <class PHYSICAL_TYPE>
struct DecimalWidth {};

template <>
struct DecimalWidth<int16_t> {
	static constexpr uint32_t max = 4;
};

template <>
struct DecimalWidth<int32_t> {
	static constexpr uint32_t max = 9;
};

template <>
struct DecimalWidth<int64_t> {
	static constexpr uint32_t max = 18;
};

template <>
struct DecimalWidth<hugeint_t> {
	static constexpr uint32_t max = 38;
};

class ClientContext;

//! How the digits a decimal drops when it is rounded, rescaled or parsed are rounded
enum class DecimalRounding : uint8_t { TRUNCATE, FLOOR, CEIL, HALF_AWAY_FROM_ZERO, HALF_TO_EVEN };

//! The operations on the unscaled value of a DECIMAL stored as T: specialised for the fixed-size tiers int16_t,
//! int32_t, int64_t and hugeint_t in decimal_helper.hpp and for the bignum_t tier (above 38 digits) in
//! bignum_decimal.hpp, with the same interface, so that code is written once for every tier
template <class T>
struct DecimalHelper;

//! The Decimal class is a static class that holds helper functions for the Decimal type
class Decimal {
public:
	static constexpr uint32_t MAX_WIDTH_INT16 = DecimalWidth<int16_t>::max;
	static constexpr uint32_t MAX_WIDTH_INT32 = DecimalWidth<int32_t>::max;
	static constexpr uint32_t MAX_WIDTH_INT64 = DecimalWidth<int64_t>::max;
	//! MAX_WIDTH_INT128 is also the widest decimal that is stored in a fixed-size integer: wider decimals store their
	//! unscaled value as a BIGNUM blob and are bounded only by the uint32_t range of the width
	static constexpr uint32_t MAX_WIDTH_INT128 = DecimalWidth<hugeint_t>::max;
	//! The widest fixed-size decimal tier, kept for extensions; wider decimals are the BIGNUM-backed tier
	static constexpr uint32_t MAX_WIDTH_DECIMAL = MAX_WIDTH_INT128;
	//! The default of the max_decimal_width setting: the widest DECIMAL a session binds unless the setting is raised
	static constexpr uint32_t DEFAULT_MAX_WIDTH = 1000000;
	//! The storage version from which DECIMAL columns wider than MAX_WIDTH_INT128 digits can be stored: the engines of
	//! the versions before it read a DECIMAL width as a single byte and bind decimal arithmetic within 38 digits
	static constexpr StorageVersion WIDE_VERSION_ADDED = StorageVersion::V2_1_0;

public:
	//! Whether width/scale form a valid DECIMAL type: a width of at least 1 and a scale not exceeding the width
	static bool IsValidWidthScale(uint32_t width, uint32_t scale) {
		return width >= 1 && scale <= width;
	}
	//! Whether a decimal of this width is stored as a BIGNUM blob instead of a fixed-size integer
	static bool IsWide(uint32_t width) {
		return width > MAX_WIDTH_INT128;
	}
	static string ToString(int16_t value, uint32_t width, uint32_t scale);
	static string ToString(int32_t value, uint32_t width, uint32_t scale);
	static string ToString(int64_t value, uint32_t width, uint32_t scale);
	static string ToString(hugeint_t value, uint32_t width, uint32_t scale);
	//! Formats the unscaled value of a wide decimal (a BIGNUM blob), a long conversion checks for interrupts
	static string ToString(bignum_t value, uint32_t width, uint32_t scale,
	                       optional_ptr<ClientContext> context = nullptr);

	static idx_t BigEndianSize(uint32_t width) {
		const auto magnitude_bits = idx_t(width) * 3321928095 / 1000000000 + 1;
		return (magnitude_bits + 1 + 7) / 8;
	}

	template <class T>
	static void EncodeBigEndian(const T &value, idx_t size, data_ptr_t out) {
		if constexpr (std::is_same<T, hugeint_t>::value) {
			const uint64_t bytes[] = {BSwapIfLE(static_cast<uint64_t>(value.upper)), BSwapIfLE(value.lower)};
			memcpy(out, const_data_ptr_cast(bytes) + sizeof(bytes) - size, size);
		} else {
			const auto bytes = BSwapIfLE(static_cast<uint64_t>(static_cast<int64_t>(value)));
			memcpy(out, const_data_ptr_cast(&bytes) + sizeof(bytes) - size, size);
		}
	}

	template <class T>
	static bool TryDecodeBigEndian(const_data_ptr_t bytes, idx_t size, T &result) {
		const bool negative = size != 0 && (bytes[0] & 0x80) != 0;
		if (size <= sizeof(int64_t)) {
			uint64_t value = negative ? NumericLimits<uint64_t>::Maximum() : 0;
			for (idx_t i = 0; i < size; i++) {
				value = (value << 8) | bytes[i];
			}
			const auto signed_value = static_cast<int64_t>(value);
			if constexpr (std::is_same<T, hugeint_t>::value) {
				result = hugeint_t(signed_value);
			} else {
				if (signed_value < NumericLimits<T>::Minimum() || signed_value > NumericLimits<T>::Maximum()) {
					return false;
				}
				result = static_cast<T>(signed_value);
			}
			return true;
		}
		const uint8_t sign = negative ? 0xFF : 0x00;
		const idx_t skip = size > sizeof(hugeint_t) ? size - sizeof(hugeint_t) : 0;
		for (idx_t i = 0; i < skip; i++) {
			if (bytes[i] != sign) {
				return false;
			}
		}
		if (skip && ((bytes[skip] & 0x80) != 0) != negative) {
			return false;
		}
		uint64_t upper = negative ? NumericLimits<uint64_t>::Maximum() : 0;
		uint64_t lower = upper;
		for (idx_t i = skip; i < size; i++) {
			upper = (upper << 8) | (lower >> 56);
			lower = (lower << 8) | bytes[i];
		}
		hugeint_t value;
		value.upper = static_cast<int64_t>(upper);
		value.lower = lower;
		if constexpr (std::is_same<T, hugeint_t>::value) {
			result = value;
			return true;
		} else {
			return Hugeint::TryCast(value, result);
		}
	}
};

//! The widest DECIMAL binding constructs: the max_decimal_width setting of the session, or the width the keys of an
//! index are bound within, which the Binder carries while it binds them so that every session binds a stored key to
//! the same types. The limit bounds the types an operation constructs, never the types of the inputs it already has
class DecimalWidthLimit {
public:
	//! The limit of the max_decimal_width setting (at least MAX_WIDTH_INT128, so the fixed-size tiers are never
	//! bounded by it), or of the uint32_t range of the width without a context
	static DecimalWidthLimit FromSetting(optional_ptr<ClientContext> context);
	//! The limit a function with the return type was bound within, for rebinding it when it is deserialized: the
	//! widest DECIMAL of the type, since a bind constructs no DECIMAL wider than its result beyond the types it casts
	//! its arguments to, and no bound for an aggregate state, which records the arguments of its aggregate, not the
	//! result
	static DecimalWidthLimit FromReturnType(const LogicalType &return_type);
	DecimalWidthLimit(uint32_t width, const char *hint);

	//! The widest result of combining decimals, given the widest DECIMAL among the inputs: the limit, or the input
	//! width when that is wider
	uint32_t ResultWidth(uint32_t max_input_width) const;
	//! Narrows a computed result width, throws when the operation needs a DECIMAL beyond ResultWidth
	uint32_t CheckedWidth(idx_t width, uint32_t max_input_width, const string &operation) const;

public:
	//! The widest DECIMAL binding constructs
	uint32_t width;
	//! How to bind a wider DECIMAL, the hint of the errors a wider type raises; a literal or text the owner outlives
	const char *hint;
};
} // namespace duckdb
