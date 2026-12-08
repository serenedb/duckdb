////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2026 SereneDB GmbH, Berlin, Germany
///
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is SereneDB GmbH, Berlin, Germany
////////////////////////////////////////////////////////////////////////////////

#pragma once

#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/types/validity_mask.hpp"

namespace duckdb {

//! Count, means, squared deviations and co-moment of the rows of a chunk where both inputs are valid, computed in
//! two passes so that they can be merged into running states with the parallel combine formulas.
struct BatchMoments {
	uint64_t count = 0;
	double mean_a = 0;
	double mean_b = 0;
	double m2_a = 0;
	double m2_b = 0;
	double co_moment = 0;

	template <class A_TYPE, class B_TYPE>
	void Compute(const A_TYPE *a, const B_TYPE *b, const SelectionVector &asel, const SelectionVector &bsel,
	             const ValidityMask &avalidity, const ValidityMask &bvalidity, idx_t n) {
		const bool all_valid = avalidity.CannotHaveNull() && bvalidity.CannotHaveNull();
		auto valid = [&](idx_t aidx, idx_t bidx) {
			return all_valid || (avalidity.RowIsValid(aidx) && bvalidity.RowIsValid(bidx));
		};
		double first_a = 0;
		double first_b = 0;
		double sum_a = 0;
		double sum_b = 0;
		for (idx_t i = 0; i < n; i++) {
			auto aidx = asel.get_index(i);
			auto bidx = bsel.get_index(i);
			if (valid(aidx, bidx)) {
				const auto value_a = static_cast<double>(a[aidx]);
				const auto value_b = static_cast<double>(b[bidx]);
				if (count == 0) {
					first_a = value_a;
					first_b = value_b;
				}
				sum_a += value_a - first_a;
				sum_b += value_b - first_b;
				count++;
			}
		}
		if (count == 0) {
			return;
		}
		mean_a = first_a + sum_a / static_cast<double>(count);
		mean_b = first_b + sum_b / static_cast<double>(count);
		for (idx_t i = 0; i < n; i++) {
			auto aidx = asel.get_index(i);
			auto bidx = bsel.get_index(i);
			if (valid(aidx, bidx)) {
				const double da = static_cast<double>(a[aidx]) - mean_a;
				const double db = static_cast<double>(b[bidx]) - mean_b;
				m2_a += da * da;
				m2_b += db * db;
				co_moment += da * db;
			}
		}
	}
};

template <idx_t ORDER>
struct RunMoments {
	static_assert(ORDER >= 2 && ORDER <= 4, "RunMoments computes the second to the fourth moment");

	uint64_t count = 0;
	double mean = 0;
	double m2 = 0;
	double m3 = 0;
	double m4 = 0;

	template <class T>
	void Compute(const T *vals, const sel_t *sel, const SelectionVector &isel, const ValidityMask &validity, idx_t pos,
	             idx_t end) {
		const bool direct = !sel && !isel.IsSet();
		if (validity.CanHaveNull()) {
			if (direct) {
				ComputeInternal<T, false, true>(vals, sel, isel, validity, pos, end);
			} else {
				ComputeInternal<T, false, false>(vals, sel, isel, validity, pos, end);
			}
		} else if (direct) {
			ComputeInternal<T, true, true>(vals, sel, isel, validity, pos, end);
		} else {
			ComputeInternal<T, true, false>(vals, sel, isel, validity, pos, end);
		}
	}

private:
	template <class T, bool ALL_VALID, bool DIRECT>
	void ComputeInternal(const T *vals, const sel_t *sel, const SelectionVector &isel, const ValidityMask &validity,
	                     idx_t pos, idx_t end) {
		auto index = [&](idx_t k) {
			return DIRECT ? k : isel.get_index(sel ? sel[k] : k);
		};
		auto valid = [&](idx_t idx) {
			return ALL_VALID || validity.RowIsValidUnsafe(idx);
		};
		while (pos < end && !valid(index(pos))) {
			pos++;
		}
		if (pos >= end) {
			return;
		}
		auto for_each_value = [&](auto &&update) {
			for (idx_t k = pos; k < end; k++) {
				const auto idx = index(k);
				if (valid(idx)) {
					update(static_cast<double>(vals[idx]));
				}
			}
		};
		const auto first = static_cast<double>(vals[index(pos)]);
		uint64_t n = 0;
		double sum = 0;
		for_each_value([&](double value) {
			sum += value - first;
			n++;
		});
		const double mean_offset = sum / static_cast<double>(n);
		double run_mean = first + mean_offset;
		double run_m2 = 0;
		if constexpr (ORDER == 2) {
			double residual = 0;
			for_each_value([&](double value) {
				const double delta = value - run_mean;
				run_m2 += delta * delta;
				residual += delta;
			});
			const double residual_mean = residual / static_cast<double>(n);
			run_m2 -= residual * residual_mean;
			run_mean += residual_mean;
		} else {
			double run_m3 = 0;
			double run_m4 = 0;
			for_each_value([&](double value) {
				const double delta = (value - first) - mean_offset;
				const double square = delta * delta;
				run_m2 += square;
				run_m3 += square * delta;
				if constexpr (ORDER >= 4) {
					run_m4 += square * square;
				}
			});
			m3 = run_m3;
			m4 = run_m4;
		}
		count = n;
		mean = run_mean;
		m2 = run_m2;
	}
};

} // namespace duckdb
