#pragma once
#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/algorithm.hpp"
#include <cmath>
#include <type_traits>

#if defined(__clang__)
#define DUCKDB_REASSOCIATE_LOOP _Pragma("clang fp reassociate(on) contract(fast)")
#else
#define DUCKDB_REASSOCIATE_LOOP
#endif

namespace duckdb {

//-------------------------------------------------------------------------
// Folding Operations
//-------------------------------------------------------------------------
struct InnerProductOp {
	static constexpr bool ALLOW_EMPTY = true;

	template <class TYPE>
	static TYPE Operation(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		DUCKDB_REASSOCIATE_LOOP
		TYPE result = 0;

		auto lhs_ptr = lhs_data;
		auto rhs_ptr = rhs_data;

		for (idx_t i = 0; i < count; i++) {
			const auto x = *lhs_ptr++;
			const auto y = *rhs_ptr++;
			result += x * y;
		}

		return result;
	}
};

struct NegativeInnerProductOp {
	static constexpr bool ALLOW_EMPTY = true;

	template <class TYPE>
	static TYPE Operation(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		return -InnerProductOp::Operation(lhs_data, rhs_data, count);
	}
};

struct CosineSimilarityOp {
	static constexpr bool ALLOW_EMPTY = false;

	template <class TYPE>
	static TYPE Operation(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		DUCKDB_REASSOCIATE_LOOP
		TYPE distance = 0;
		TYPE norm_l = 0;
		TYPE norm_r = 0;

		auto l_ptr = lhs_data;
		auto r_ptr = rhs_data;

		for (idx_t i = 0; i < count; i++) {
			const auto x = *l_ptr++;
			const auto y = *r_ptr++;
			distance += x * y;
			norm_l += x * x;
			norm_r += y * y;
		}

		const auto norm_product = static_cast<double>(norm_l) * static_cast<double>(norm_r);
		if (!std::isnormal(norm_l) || !std::isnormal(norm_r) || !std::isnormal(norm_product)) {
			// the computation overflowed or underflowed (or there are zero vectors or NaN / infinite values)
			return ScaledSimilarity(lhs_data, rhs_data, count);
		}
		return Clamp(static_cast<TYPE>(distance / std::sqrt(norm_product)));
	}

private:
	template <class TYPE>
	static TYPE Clamp(TYPE similarity) {
		return std::max(static_cast<TYPE>(-1.0), std::min(similarity, static_cast<TYPE>(1.0)));
	}

	//! Computes the similarity with both vectors scaled by their largest absolute value, which does not change the
	//! similarity, but avoids overflow and underflow
	template <class TYPE>
	static TYPE ScaledSimilarity(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		TYPE max_l = 0;
		TYPE max_r = 0;
		for (idx_t i = 0; i < count; i++) {
			if (!std::isfinite(lhs_data[i]) || !std::isfinite(rhs_data[i])) {
				// the similarity is undefined for NaN and infinite values
				return std::numeric_limits<TYPE>::quiet_NaN();
			}
			max_l = std::max(max_l, std::abs(lhs_data[i]));
			max_r = std::max(max_r, std::abs(rhs_data[i]));
		}
		if (max_l == 0 || max_r == 0) {
			// a zero vector has no direction
			return 0;
		}
		TYPE distance = 0;
		TYPE norm_l = 0;
		TYPE norm_r = 0;
		for (idx_t i = 0; i < count; i++) {
			const auto x = lhs_data[i] / max_l;
			const auto y = rhs_data[i] / max_r;
			distance += x * y;
			norm_l += x * x;
			norm_r += y * y;
		}
		return Clamp(distance / std::sqrt(norm_l * norm_r));
	}
};

struct CosineDistanceOp {
	static constexpr bool ALLOW_EMPTY = false;

	template <class TYPE>
	static TYPE Operation(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		return static_cast<TYPE>(1.0) - CosineSimilarityOp::Operation(lhs_data, rhs_data, count);
	}
};

struct DistanceSquaredOp {
	static constexpr bool ALLOW_EMPTY = true;

	template <class TYPE>
	static TYPE Operation(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		DUCKDB_REASSOCIATE_LOOP
		TYPE distance = 0;

		auto l_ptr = lhs_data;
		auto r_ptr = rhs_data;

		for (idx_t i = 0; i < count; i++) {
			const auto x = *l_ptr++;
			const auto y = *r_ptr++;
			const auto diff = x - y;
			distance += diff * diff;
		}

		return distance;
	}
};

struct DistanceOp {
	static constexpr bool ALLOW_EMPTY = true;

	template <class TYPE>
	static TYPE Operation(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		return std::sqrt(DistanceSquaredOp::Operation(lhs_data, rhs_data, count));
	}
};

struct L1DistanceOp {
	static constexpr bool ALLOW_EMPTY = true;

	template <class TYPE>
	static TYPE Operation(const TYPE *lhs_data, const TYPE *rhs_data, const idx_t count) {
		DUCKDB_REASSOCIATE_LOOP
		TYPE distance = 0;
		for (idx_t i = 0; i < count; i++) {
			distance += std::abs(lhs_data[i] - rhs_data[i]);
		}
		return distance;
	}
};

struct L1NormOp {
	template <class TYPE>
	static TYPE Operation(const TYPE *data, const idx_t count) {
		DUCKDB_REASSOCIATE_LOOP
		TYPE norm = 0;
		for (idx_t i = 0; i < count; i++) {
			norm += std::abs(data[i]);
		}
		return norm;
	}
};

struct NormSquaredOp {
	template <class TYPE>
	static TYPE Operation(const TYPE *data, const idx_t count) {
		DUCKDB_REASSOCIATE_LOOP
		TYPE norm = 0;
		for (idx_t i = 0; i < count; i++) {
			norm += data[i] * data[i];
		}
		return norm;
	}
};

template <class TYPE>
TYPE RescaleFactor(const TYPE magnitude) {
	constexpr auto FACTOR = static_cast<TYPE>(std::is_same_v<TYPE, float> ? 0x1p90 : 0x1p600);
	return magnitude < 1 ? FACTOR : 1 / FACTOR;
}

struct L2NormOp {
	template <class TYPE>
	static TYPE Operation(const TYPE *data, const idx_t count) {
		const auto squared = NormSquaredOp::Operation(data, count);
		if (!std::isnormal(squared)) {
			return RescaledNorm(data, count, RescaleFactor(squared));
		}
		return std::sqrt(squared);
	}

private:
	template <class TYPE>
	static TYPE RescaledNorm(const TYPE *data, const idx_t count, const TYPE factor) {
		TYPE squared = 0;
		for (idx_t i = 0; i < count; i++) {
			const auto x = data[i] * factor;
			{
				DUCKDB_REASSOCIATE_LOOP
				squared += x * x;
			}
		}
		return std::sqrt(squared) / factor;
	}
};

template <class NORM>
struct NormalizeOp {
	template <class TYPE>
	static void Operation(const TYPE *data, TYPE *result, const idx_t count) {
		const auto norm = NORM::Operation(data, count);
		const auto inverse = static_cast<TYPE>(1) / norm;
		if (!std::isnormal(inverse)) {
			NormalizeRescaled(data, result, count, norm);
			return;
		}
		for (idx_t i = 0; i < count; i++) {
			result[i] = data[i] * inverse;
		}
	}

private:
	template <class TYPE>
	static void NormalizeRescaled(const TYPE *data, TYPE *result, const idx_t count, const TYPE norm) {
		if (norm == 0) {
			std::fill_n(result, count, static_cast<TYPE>(0));
			return;
		}
		const auto factor = RescaleFactor(norm);
		for (idx_t i = 0; i < count; i++) {
			result[i] = data[i] * factor;
		}
		const auto rescaled_norm = NORM::Operation(result, count);
		for (idx_t i = 0; i < count; i++) {
			result[i] /= rescaled_norm;
		}
	}
};

using L1NormalizeOp = NormalizeOp<L1NormOp>;
using L2NormalizeOp = NormalizeOp<L2NormOp>;

} // namespace duckdb
