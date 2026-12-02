//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/filter/constant_filter_combiner.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/enums/filter_result.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/value_map.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

enum class ValueComparisonResult { PRUNE_LEFT, PRUNE_RIGHT, UNSATISFIABLE_CONDITION, PRUNE_NOTHING };

struct ConstantComparison {
	Value constant;
	ExpressionType comparison_type;
};

struct ConstantComparisonIndex {
	bool valid = false;
	optional_idx equal;
	optional_idx lower;
	optional_idx upper;
	value_set_t not_equal;
};

//! Reduces constant comparisons on one target, independent of logical or scan-filter representation.
class ConstantFilterCombiner {
public:
	static bool IsSupportedComparison(ExpressionType type);
	static bool IsLowerBound(ExpressionType type) {
		return type == ExpressionType::COMPARE_GREATERTHAN || type == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	}
	static bool IsUpperBound(ExpressionType type) {
		return type == ExpressionType::COMPARE_LESSTHAN || type == ExpressionType::COMPARE_LESSTHANOREQUALTO;
	}
	static ValueComparisonResult Compare(const ConstantComparison &left, const ConstantComparison &right);

	//! MERGE transfers any caller-owned metadata from a removed comparison to its replacement.
	template <class T, class MERGE>
	static FilterResult AddComparison(vector<T> &comparisons, T comparison, MERGE merge) {
		if (comparison.constant.IsNull()) {
			return FilterResult::UNSATISFIABLE;
		}
		for (idx_t i = 0; i < comparisons.size(); i++) {
			switch (Compare(comparisons[i], comparison)) {
			case ValueComparisonResult::PRUNE_LEFT:
				merge(comparison, comparisons[i]);
				comparisons.erase_at(i--);
				break;
			case ValueComparisonResult::PRUNE_RIGHT:
				merge(comparisons[i], comparison);
				return FilterResult::SUCCESS;
			case ValueComparisonResult::UNSATISFIABLE_CONDITION:
				comparisons.push_back(std::move(comparison));
				return FilterResult::UNSATISFIABLE;
			default:
				break;
			}
		}
		comparisons.push_back(std::move(comparison));
		return FilterResult::SUCCESS;
	}

	static FilterResult AddComparison(vector<ConstantComparison> &comparisons, ConstantComparisonIndex &index,
	                                  ConstantComparison comparison) {
		return AddComparison(comparisons, index, std::move(comparison),
		                     [](ConstantComparison &, const ConstantComparison &) {});
	}

	template <class T, class MERGE>
	static FilterResult AddComparison(vector<T> &comparisons, ConstantComparisonIndex &index, T comparison,
	                                  MERGE merge) {
		static constexpr idx_t INDEXED_LIST_SIZE = 16;
		if (comparison.constant.IsNull()) {
			return FilterResult::UNSATISFIABLE;
		}
		if (comparison.comparison_type != ExpressionType::COMPARE_NOTEQUAL || comparisons.size() < INDEXED_LIST_SIZE) {
			index.valid = false;
			return AddComparison(comparisons, std::move(comparison), merge);
		}
		if (!index.valid) {
			index = ConstantComparisonIndex();
			for (idx_t i = 0; i < comparisons.size(); i++) {
				auto type = comparisons[i].comparison_type;
				if (type == ExpressionType::COMPARE_NOTEQUAL) {
					index.not_equal.insert(comparisons[i].constant);
				} else if (type == ExpressionType::COMPARE_EQUAL) {
					index.equal = i;
				} else if (IsLowerBound(type)) {
					index.lower = i;
				} else {
					D_ASSERT(IsUpperBound(type));
					index.upper = i;
				}
			}
			index.valid = true;
		}
		for (auto &position : {index.equal, index.lower, index.upper}) {
			if (!position.IsValid()) {
				continue;
			}
			auto &existing = comparisons[position.GetIndex()];
			switch (Compare(existing, comparison)) {
			case ValueComparisonResult::PRUNE_RIGHT:
				merge(existing, comparison);
				return FilterResult::SUCCESS;
			case ValueComparisonResult::UNSATISFIABLE_CONDITION:
				comparisons.push_back(std::move(comparison));
				index.valid = false;
				return FilterResult::UNSATISFIABLE;
			default:
				break;
			}
		}
		if (!index.not_equal.insert(comparison.constant).second) {
			for (idx_t i = 0; i < comparisons.size(); i++) {
				if (comparisons[i].comparison_type != ExpressionType::COMPARE_NOTEQUAL ||
				    !(comparisons[i].constant == comparison.constant)) {
					continue;
				}
				merge(comparison, comparisons[i]);
				comparisons.erase_at(i);
				for (auto position : {&index.equal, &index.lower, &index.upper}) {
					if (position->IsValid() && position->GetIndex() > i) {
						*position = position->GetIndex() - 1;
					}
				}
				break;
			}
		}
		comparisons.push_back(std::move(comparison));
		return FilterResult::SUCCESS;
	}
};

} // namespace duckdb
