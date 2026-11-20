#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/operator/comparison_operators.hpp"
#include "duckdb/common/type_util.hpp"
#include "duckdb/common/vector_operations/string_comparison.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/vector_operations/selection_helpers.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/filter/zonemap_checker.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/storage/table/column_segment.hpp"
#include "duckdb/common/shared_ptr_ipp.hpp"
#include "duckdb/optimizer/expression_heuristics.hpp"
#include "duckdb/execution/adaptive_filter.hpp"

#include <bit>

namespace duckdb {

class BooleanFilterCache final : public TableFilterCache {
public:
	BooleanFilterCache(const SelectionVector &selected, idx_t selected_count, idx_t count)
	    : matches(make_unsafe_uniq_array<bool>(count)), match_count(selected_count), value_count(count) {
		memset(matches.get(), 0, count * sizeof(bool));
		for (idx_t i = 0; i < selected_count; i++) {
			matches[selected.get_index(i)] = true;
		}
	}

	bool CanSkipAllInternal() const override {
		return match_count == 0;
	}

protected:
	optional<array_ptr<const bool>> GetPureMaskInternal() const override {
		return array_ptr<const bool>(matches.get(), value_count);
	}

	bool CanAcceptAllInternal() const override {
		return match_count == value_count;
	}

	void FilterConstantInternal(idx_t value_index, idx_t &count) override {
		if (count != 0 && !matches[value_index]) {
			count = 0;
		}
	}

	void FilterInternal(const SelectionVector &values, SelectionVector &sel, idx_t &count) override {
		if (count == 0 || match_count == value_count) {
			return;
		}
		if (!result.IsSet() || result.Capacity() < count) {
			result.Initialize(count);
		}
		idx_t accepted = 0;
		if (!sel.IsSet()) {
			accepted = SelectionVector::SelectFromBoolean(matches.get(), &values, count,
			                                              array_ptr<sel_t>(result.data(), result.Capacity()));
		} else {
			for (idx_t i = 0; i < count; i++) {
				const auto row = sel.get_index(i);
				result.set_index(accepted, row);
				accepted += matches[values.get_index(row)];
			}
		}
		if (accepted != count) {
			// Transfer ownership so later filters cannot overwrite a retained selection.
			sel = std::move(result);
		}
		count = accepted;
	}

	void FilterRunsInternal(const SelectionVector &values, array_ptr<const idx_t>, SelectionVector &sel,
	                        idx_t &count) override {
		FilterInternal(values, sel, count);
	}

private:
	unsafe_unique_array<bool> matches;
	idx_t match_count;
	idx_t value_count;
	SelectionVector result;
};

static unique_ptr<TableFilterCache> CreateBooleanCache(ExpressionFilterExecutor &executor, Vector &values,
                                                       idx_t count) {
	SelectionVector selected;
	auto selected_count = count;
	executor.FilterSelection(selected, values, count, selected_count);
	return make_uniq<BooleanFilterCache>(selected, selected_count, count);
}

TableFilterState::~TableFilterState() {
	if (cache_identity) {
		cache_identity->valid = false;
	}
}

bool TableFilterCache::IsValidFor(const TableFilterState &state) const {
	return identity && identity->valid && identity == state.cache_identity;
}

bool TableFilterCache::CanSkipAll() const {
	return (!identity || identity->valid) && CanSkipAllInternal();
}

bool TableFilterCache::CanAcceptAll() const {
	return (!identity || identity->valid) && CanAcceptAllInternal();
}

optional<array_ptr<const bool>> TableFilterCache::GetPureMask() const {
	if (identity && !identity->valid) {
		throw InternalException("Filter cache outlived its filter state");
	}
	return GetPureMaskInternal();
}

void TableFilterCache::Filter(const SelectionVector &values, SelectionVector &sel, idx_t &count) {
	if (identity && !identity->valid) {
		throw InternalException("Filter cache outlived its filter state");
	}
	FilterInternal(values, sel, count);
}

void TableFilterCache::FilterConstant(idx_t value_index, idx_t &count) {
	if (identity && !identity->valid) {
		throw InternalException("Filter cache outlived its filter state");
	}
	FilterConstantInternal(value_index, count);
}

void TableFilterCache::FilterRuns(const SelectionVector &values, array_ptr<const idx_t> row_counts,
                                  SelectionVector &sel, idx_t &count) {
	if (identity && !identity->valid) {
		throw InternalException("Filter cache outlived its filter state");
	}
	FilterRunsInternal(values, row_counts, sel, count);
}

unique_ptr<TableFilterCache> ExpressionFilterExecutor::CreateCache(Vector &values, idx_t count) {
	throw InternalException("Filter executor does not support cached evaluation");
}

unique_ptr<TableFilterCache> TableFilterState::CreateCache(Vector &values, idx_t count) {
	D_ASSERT(can_cache);
	auto &state = Cast<ExpressionFilterState>();
	unique_ptr<TableFilterCache> result;
	if (state.can_cache_result) {
		SelectionVector selected;
		auto selected_count = count;
		ColumnSegment::FilterSelection(selected, values, *this, count, selected_count);
		result = make_uniq<BooleanFilterCache>(selected, selected_count, count);
	} else {
		result = state.fast_executor->CreateCache(values, count);
	}
	if (!cache_identity) {
		cache_identity = make_shared_ptr<TableFilterCacheIdentity>();
	}
	result->identity = cache_identity;
	return result;
}

struct FilterCacheProperties {
	bool safe = true;
	bool adaptive = false;
};

static FilterCacheProperties GetCacheProperties(const Expression &expression) {
	FilterCacheProperties result;
	// Verification statistics describe logical rows, not unused dictionary entries.
	if (expression.CanThrow() || expression.IsVolatile() || expression.GetVerificationStats()) {
		result.safe = false;
		return result;
	}
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &function = expression.Cast<BoundFunctionExpression>();
		const auto &name = function.Function().GetName();
		if (name == DynamicFilterScalarFun::NAME) {
			result.safe = false;
			return result;
		}
		if (name == SelectivityOptionalFilterScalarFun::NAME) {
			result.adaptive = true;
			auto child = ExpressionFilter::GetOptionalFilterChild(expression);
			if (child) {
				const auto properties = GetCacheProperties(*child);
				result.safe = properties.safe;
			}
		}
		if (name == BloomFilterScalarFun::NAME || name == PrefixRangeScalarFun::NAME) {
			if (!function.BindInfo()) {
				result.safe = false;
				return result;
			}
			if (name == BloomFilterScalarFun::NAME) {
				auto &data = function.BindInfo()->Cast<BloomFilterFunctionData>();
				result.safe = data.filter && data.filter->IsSealed() && data.filter->IsPublished();
				result.adaptive = data.n_vectors_to_check != 0;
			} else {
				auto &data = function.BindInfo()->Cast<PrefixRangeFunctionData>();
				result.safe = data.filter && data.filter->IsInitialized() && data.filter->IsPublished();
				result.adaptive = data.n_vectors_to_check != 0;
			}
		}
	}
	ExpressionIterator::EnumerateChildren(expression, [&](const Expression &child) {
		const auto properties = GetCacheProperties(child);
		result.safe = result.safe && properties.safe;
		result.adaptive = result.adaptive || properties.adaptive;
	});
	return result;
}

static unique_ptr<ExpressionFilterExecutor> TryCreateFastExecutor(const Expression &expression,
                                                                  bool inside_selectivity_optional,
                                                                  optional_ptr<idx_t> cost = nullptr);

static void InitializeExecutor(Context &context, const Expression &expression, ExpressionFilterState &state) {
	state.executor = make_uniq<ExpressionExecutor>(context);
	state.executor->AddExpression(expression);
}

ExpressionFilterState::ExpressionFilterState(Context &context, const Expression &expression) {
	fast_executor = ExpressionFilterExecutor::TryCreate(expression);
	zonemap_checker = ZonemapChecker::Compile(expression);
	InitializeExecutor(context, expression, *this);
	can_throw = expression.CanThrow();
	const auto properties = GetCacheProperties(expression);
	can_cache_result = properties.safe && !properties.adaptive;
	can_cache = properties.safe && (can_cache_result || (fast_executor && fast_executor->CanCache()));
}

ExpressionFilterState::~ExpressionFilterState() {
}

bool ExpressionFilterState::TryFilterDictionary(SelectionVector &sel, Vector &vector, idx_t &approved_tuple_count) {
	static constexpr idx_t MAX_DICTIONARY_SIZE_THRESHOLD = 20000;
	if (!can_cache || vector.GetVectorType() != VectorType::DICTIONARY_VECTOR) {
		return false;
	}
	const auto size = DictionaryVector::DictionarySize(vector);
	const auto &id = DictionaryVector::DictionaryId(vector);
	auto &values = DictionaryVector::Child(vector);
	if (!size.IsValid() || id.empty() || size.GetIndex() >= MAX_DICTIONARY_SIZE_THRESHOLD ||
	    values.GetVectorType() != VectorType::FLAT_VECTOR) {
		return false;
	}
	if (approved_tuple_count == 0) {
		return true;
	}
	if (!dictionary_cache || dictionary_id != id) {
		// Avoid evaluating a large dictionary for only a few selected rows.
		if (size.GetIndex() > STANDARD_VECTOR_SIZE && approved_tuple_count <= STANDARD_VECTOR_SIZE / 2) {
			return false;
		}
		auto new_cache = CreateCache(values, size.GetIndex());
		dictionary_id = id;
		dictionary_cache = std::move(new_cache);
	}
	dictionary_cache->Filter(DictionaryVector::SelVector(vector), sel, approved_tuple_count);
	return true;
}

bool ExpressionFilterExecutor::FilterValue(const_data_ptr_t value, bool valid) {
	throw InternalException("FilterValue called on a filter executor that does not filter single values");
}

void ExpressionFilterExecutor::FilterMask(Vector &vector, idx_t count, uint64_t *mask) {
	throw InternalException("FilterMask called on a filter executor that does not filter masks");
}

static constexpr idx_t MASK_WORDS = (STANDARD_VECTOR_SIZE + 63) / 64;
static constexpr idx_t MAX_STRING_IN_COMPARISONS = 4;

static bool CanSelectByMask(const SelectionVector &sel, const Vector &vector, idx_t count) {
	return !sel.IsSet() && vector.GetVectorType() == VectorType::FLAT_VECTOR && count <= STANDARD_VECTOR_SIZE;
}

static idx_t CountRows(const uint64_t *mask, idx_t count) {
	const auto words = (count + 63) / 64;
	idx_t rows = 0;
	for (idx_t w = 0; w < words; w++) {
		rows += UnsafeNumericCast<idx_t>(std::popcount(mask[w]));
	}
	return rows;
}

static idx_t SelectByMask(ExpressionFilterExecutor &executor, Vector &vector, idx_t count, SelectionVector &result) {
	uint64_t mask[MASK_WORDS];
	std::fill_n(mask, (count + 63) / 64, ~uint64_t(0));
	executor.FilterMask(vector, count, mask);
	const auto rows = CountRows(mask, count);
	if (rows != count) {
		SelectionVector::SelectFromMask(mask, count, array_ptr<sel_t>(result.data(), result.Capacity()));
	}
	return rows;
}

template <class CHILD, class FILTER>
static void FilterConjunction(AdaptiveFilter &adaptive_filter, vector<unique_ptr<CHILD>> &children, idx_t &count,
                              FILTER filter, bool adapt = true) {
	if (count == 0) {
		return;
	}
	auto state = adapt ? adaptive_filter.BeginFilter() : AdaptiveFilterState();
	for (auto child_idx : adaptive_filter.GetPermutation()) {
		filter(*children[child_idx]);
		if (count == 0) {
			break;
		}
	}
	if (adapt) {
		adaptive_filter.EndFilter(state);
	}
}

class ConjunctionAndFilterExecutor final : public ExpressionFilterExecutor {
public:
	ConjunctionAndFilterExecutor(const Expression &expression, vector<unique_ptr<ExpressionFilterExecutor>> children_p)
	    : children(std::move(children_p)), adaptive_filter(expression) {
		filters_values = true;
		filters_masks = true;
		for (auto &child : children) {
			filters_values = filters_values && child->FiltersValues();
			filters_masks = filters_masks && child->FiltersMasks();
		}
	}

	bool CanCache() const override {
		for (const auto &child : children) {
			if (!child->CanCache()) {
				return false;
			}
		}
		return true;
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override;

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		if (approved_tuple_count == 0) {
			return 0;
		}
		if (filters_masks && CanSelectByMask(sel, vector, approved_tuple_count)) {
			FilterByMask(sel, vector, scan_count, approved_tuple_count);
			return approved_tuple_count;
		}
		FilterConjunction(adaptive_filter, children, approved_tuple_count, [&](ExpressionFilterExecutor &child) {
			child.FilterSelection(sel, vector, scan_count, approved_tuple_count);
		});
		return approved_tuple_count;
	}

	bool FiltersMasks() const override {
		return filters_masks;
	}

	void FilterMask(Vector &vector, idx_t count, uint64_t *mask) override {
		for (auto &child : children) {
			child->FilterMask(vector, count, mask);
		}
	}

	bool FiltersValues() const override {
		return filters_values;
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		for (auto &child : children) {
			if (!child->FilterValue(value, valid)) {
				return false;
			}
		}
		return true;
	}

private:
	static constexpr idx_t MASKED_SHARE = 4;

	void FilterByMask(SelectionVector &sel, Vector &vector, idx_t scan_count, idx_t &approved_tuple_count) {
		const auto count = approved_tuple_count;
		const auto &permutation = adaptive_filter.GetPermutation();
		uint64_t mask[MASK_WORDS];
		std::fill_n(mask, (count + 63) / 64, ~uint64_t(0));
		auto rows = count;
		idx_t next = 0;
		for (; next < permutation.size() && rows * MASKED_SHARE >= count; next++) {
			children[permutation[next]]->FilterMask(vector, count, mask);
			rows = CountRows(mask, count);
		}
		if (rows != count) {
			if (!result_sel.IsSet()) {
				result_sel.Initialize(STANDARD_VECTOR_SIZE);
			}
			SelectionVector::SelectFromMask(mask, count, array_ptr<sel_t>(result_sel.data(), result_sel.Capacity()));
			sel.Initialize(result_sel);
			approved_tuple_count = rows;
		}
		for (; next < permutation.size() && approved_tuple_count != 0; next++) {
			children[permutation[next]]->FilterSelection(sel, vector, scan_count, approved_tuple_count);
		}
	}

	vector<unique_ptr<ExpressionFilterExecutor>> children;
	AdaptiveFilter adaptive_filter;
	SelectionVector result_sel;
	bool filters_values;
	bool filters_masks;
};

class OptionalFilterExecutor final : public ExpressionFilterExecutor {
public:
	bool CanCache() const override {
		return true;
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		return CreateBooleanCache(*this, values, count);
	}
	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		return approved_tuple_count;
	}

	bool FiltersMasks() const override {
		return true;
	}

	void FilterMask(Vector &vector, idx_t count, uint64_t *mask) override {
		if (count % 64 != 0) {
			mask[count / 64] &= ValidityMask::EntryWithValidBits(count % 64);
		}
	}

	bool FiltersValues() const override {
		return true;
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		return true;
	}
};

class ConjunctionOrFilterExecutor final : public ExpressionFilterExecutor {
public:
	explicit ConjunctionOrFilterExecutor(vector<unique_ptr<ExpressionFilterExecutor>> children_p)
	    : children(std::move(children_p)), input_sel(STANDARD_VECTOR_SIZE), child_input(STANDARD_VECTOR_SIZE),
	      result_sel(STANDARD_VECTOR_SIZE), merge_sel(STANDARD_VECTOR_SIZE) {
		filters_values = true;
		filters_masks = true;
		for (auto &child : children) {
			filters_values = filters_values && child->FiltersValues();
			filters_masks = filters_masks && child->FiltersMasks();
		}
	}

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		if (approved_tuple_count == 0) {
			return 0;
		}
		if (approved_tuple_count > input_sel.Capacity()) {
			input_sel.Initialize(approved_tuple_count);
			child_input.Initialize(approved_tuple_count);
			result_sel.Initialize(approved_tuple_count);
			merge_sel.Initialize(approved_tuple_count);
		}
		if (filters_masks && CanSelectByMask(sel, vector, approved_tuple_count)) {
			const auto rows = SelectByMask(*this, vector, approved_tuple_count, result_sel);
			if (rows != approved_tuple_count) {
				sel.Initialize(result_sel);
				approved_tuple_count = rows;
			}
			return approved_tuple_count;
		}
		const auto has_selection = sel.IsSet();
		if (has_selection) {
			for (idx_t i = 0; i < approved_tuple_count; i++) {
				input_sel.set_index(i, sel.get_index(i));
			}
		}
		idx_t result_count = 0;
		for (auto &child : children) {
			SelectionVector child_sel;
			if (has_selection) {
				for (idx_t i = 0; i < approved_tuple_count; i++) {
					child_input.set_index(i, input_sel.get_index(i));
				}
				child_sel.Initialize(child_input);
			}
			auto child_count = approved_tuple_count;
			child->FilterSelection(child_sel, vector, scan_count, child_count);
			if (child_count == approved_tuple_count) {
				if (has_selection) {
					sel.Initialize(input_sel);
				}
				return approved_tuple_count;
			}
			// Scan filters preserve ordered selections; merge without repeating overlapping matches.
			idx_t left = 0;
			idx_t right = 0;
			idx_t merged_count = 0;
			while (left < result_count || right < child_count) {
				auto left_index = left < result_count ? result_sel.get_index(left) : scan_count;
				auto right_index = right < child_count ? child_sel.get_index(right) : scan_count;
				auto index = MinValue(left_index, right_index);
				merge_sel.set_index(merged_count++, index);
				left += left_index == index;
				right += right_index == index;
			}
			std::swap(result_sel, merge_sel);
			result_count = merged_count;
		}
		sel.Initialize(result_sel);
		approved_tuple_count = result_count;
		return result_count;
	}

	bool FiltersMasks() const override {
		return filters_masks;
	}

	void FilterMask(Vector &vector, idx_t count, uint64_t *mask) override {
		const auto words = (count + 63) / 64;
		uint64_t matches[MASK_WORDS];
		uint64_t child_mask[MASK_WORDS];
		std::fill_n(matches, words, uint64_t(0));
		for (auto &child : children) {
			std::fill_n(child_mask, words, ~uint64_t(0));
			child->FilterMask(vector, count, child_mask);
			for (idx_t w = 0; w < words; w++) {
				matches[w] |= child_mask[w];
			}
		}
		for (idx_t w = 0; w < words; w++) {
			mask[w] &= matches[w];
		}
	}

	bool FiltersValues() const override {
		return filters_values;
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		for (auto &child : children) {
			if (child->FilterValue(value, valid)) {
				return true;
			}
		}
		return false;
	}

private:
	vector<unique_ptr<ExpressionFilterExecutor>> children;
	SelectionVector input_sel;
	SelectionVector child_input;
	SelectionVector result_sel;
	SelectionVector merge_sel;
	bool filters_values;
	bool filters_masks;
};

template <class T, class FUNC>
static auto DispatchComparison(ExpressionType comparison, FUNC &func) {
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
		return func.template operator()<T, Equals>();
	case ExpressionType::COMPARE_NOTEQUAL:
		return func.template operator()<T, NotEquals>();
	case ExpressionType::COMPARE_GREATERTHAN:
		return func.template operator()<T, GreaterThan>();
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return func.template operator()<T, GreaterThanEquals>();
	case ExpressionType::COMPARE_LESSTHAN:
		return func.template operator()<T, LessThan>();
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return func.template operator()<T, LessThanEquals>();
	default:
		InternalException::Throw("Unsupported comparison type for comparison filter executor");
	}
}

template <bool STRINGS = true, class FUNC>
static auto DispatchComparison(PhysicalType type, ExpressionType comparison, FUNC &&func) {
	return VisitPhysicalType<STRINGS>(type, [&]<class T>() { return DispatchComparison<T>(comparison, func); });
}

struct InlineComparison {
	template <class T>
	static constexpr bool IS_WIDE = std::is_same_v<T, hugeint_t> || std::is_same_v<T, uhugeint_t>;

	template <class T>
	static constexpr bool COMPARES_ANY_BITS = std::is_arithmetic_v<T> || IS_WIDE<T>;

	template <class T>
	static bool EqualsInline(const T &left, const T &right) {
		if constexpr (IS_WIDE<T>) {
			return ((left.lower ^ right.lower) | (uint64_t(left.upper) ^ uint64_t(right.upper))) == 0;
		} else {
			return (left == right) | ((left != left) & (right != right));
		}
	}

	template <class T>
	static bool GreaterThanInline(const T &left, const T &right) {
		if constexpr (IS_WIDE<T>) {
			return (left.upper > right.upper) | ((left.upper == right.upper) & (left.lower > right.lower));
		} else {
			return (right == right) & ((left != left) | (left > right));
		}
	}

	template <class T>
	static bool GreaterThanEqualsInline(const T &left, const T &right) {
		if constexpr (IS_WIDE<T>) {
			return (left.upper > right.upper) | ((left.upper == right.upper) & (left.lower >= right.lower));
		} else {
			return !GreaterThanInline(right, left);
		}
	}

	template <class T, class OP>
	static bool CompareInline(const T &left, const T &right) {
		if constexpr (!IS_WIDE<T> && !std::is_floating_point_v<T>) {
			return OP::Operation(left, right);
		} else if constexpr (std::is_same_v<OP, Equals>) {
			return EqualsInline(left, right);
		} else if constexpr (std::is_same_v<OP, NotEquals>) {
			return !EqualsInline(left, right);
		} else if constexpr (std::is_same_v<OP, GreaterThan>) {
			return GreaterThanInline(left, right);
		} else if constexpr (std::is_same_v<OP, GreaterThanEquals>) {
			return GreaterThanEqualsInline(left, right);
		} else if constexpr (std::is_same_v<OP, LessThan>) {
			return GreaterThanInline(right, left);
		} else {
			static_assert(std::is_same_v<OP, LessThanEquals>);
			return GreaterThanEqualsInline(right, left);
		}
	}
};

template <class T>
using filter_storage_t = std::conditional_t<std::is_same_v<T, bool>, uint8_t, T>;

template <class T, class PREDICATE>
static uint64_t MatchRows(const PREDICATE &predicate, const filter_storage_t<T> *rows) {
	uint64_t bits = 0;
	for (idx_t i = 0; i < 64; i++) {
		bits |= uint64_t(predicate.Matches(static_cast<T>(rows[i]))) << i;
	}
	return bits;
}

template <class T, class PREDICATE>
static void MaskFlat(const PREDICATE &predicate, const Vector &vector, idx_t count, uint64_t *mask) {
	const auto data = FlatVector::GetData<filter_storage_t<T>>(vector);
	const auto validity = FlatVector::Validity(vector).GetData();
	for (idx_t first = 0; first < count; first += 64) {
		const auto rows = MinValue<idx_t>(64, count - first);
		const auto in_rows = ValidityMask::EntryWithValidBits(rows);
		const auto valid = validity ? validity[first / 64] & in_rows : in_rows;
		uint64_t bits = 0;
		if (rows == 64 && (InlineComparison::COMPARES_ANY_BITS<T> || valid == in_rows)) {
			bits = predicate.MatchBlock(data + first) & valid;
		} else {
			for (auto rest = valid; rest != 0; rest &= rest - 1) {
				const auto i = std::countr_zero(rest);
				bits |= uint64_t(predicate.Matches(static_cast<T>(data[first + i]))) << i;
			}
		}
		mask[first / 64] &= bits;
	}
}

template <class T, class OP>
struct ComparisonPredicate {
	T constant;

	bool Matches(const T &value) const {
		return InlineComparison::CompareInline<T, OP>(value, constant);
	}

	uint64_t MatchBlock(const filter_storage_t<T> *rows) const {
		return MatchRows<T>(*this, rows);
	}
};

class ComparisonFilterExecutor final : public ExpressionFilterExecutor {
public:
	bool CanCache() const override {
		return true;
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		return CreateBooleanCache(*this, values, count);
	}
	ComparisonFilterExecutor(ExpressionType comparison_type_p, Value constant_p)
	    : comparison_type(comparison_type_p), constant(std::move(constant_p)),
	      compare_value(
	          DispatchComparison(constant.type().InternalType(), comparison_type,
	                             []<class T, class OP>() -> compare_value_t { return CompareValue<T, OP>; })) {
	}

	bool FiltersValues() const override {
		return true;
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		return valid && !constant.IsNull() && compare_value(value, constant);
	}

	void SetConstant(Value constant_p) {
		D_ASSERT(constant_p.type() == constant.type());
		constant = std::move(constant_p);
	}

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		(void)scan_count;
		if (approved_tuple_count == 0) {
			return 0;
		}
		PrepareCapacity(approved_tuple_count);
		const auto before_count = approved_tuple_count;
		if (constant.IsNull()) {
			approved_tuple_count = 0;
		} else if (FiltersMasks() && CanSelectByMask(sel, vector, approved_tuple_count)) {
			approved_tuple_count = SelectByMask(*this, vector, approved_tuple_count, result_sel);
		} else {
			UnifiedVectorFormat vdata;
			vector.ToUnifiedFormat(vdata);
			auto &current_sel = sel.IsSet() ? sel : *FlatVector::IncrementalSelectionVector();
			approved_tuple_count =
			    DispatchComparison(constant.type().InternalType(), comparison_type, [&]<class T, class OP>() {
				    return Select<T, OP>(vdata, current_sel, approved_tuple_count);
			    });
		}
		if (approved_tuple_count != before_count) {
			sel.Initialize(result_sel);
		}
		return approved_tuple_count;
	}

	bool FiltersMasks() const override {
		return !constant.IsNull() && TypeIsConstantSize(constant.type().InternalType());
	}

	void FilterMask(Vector &vector, idx_t count, uint64_t *mask) override {
		D_ASSERT(vector.GetVectorType() == VectorType::FLAT_VECTOR && FiltersMasks());
		DispatchComparison<false>(constant.type().InternalType(), comparison_type, [&]<class T, class OP>() {
			MaskFlat<T>(ComparisonPredicate<T, OP> {constant.GetValueUnsafe<T>()}, vector, count, mask);
		});
	}

private:
	template <class T, class OP>
	static constexpr bool UseSelectionBatch() {
		return UseBooleanSelectionBatch<T>() || std::is_same_v<OP, InlinedStringEquals> ||
		       std::is_same_v<OP, InlinedStringNotEquals>;
	}

	template <class T, class OP, bool CAN_HAVE_NULL>
	idx_t TemplatedSelect(const UnifiedVectorFormat &vdata, T predicate, const SelectionVector &sel,
	                      idx_t approved_tuple_count) {
		auto data = UnifiedVectorFormat::GetData<T>(vdata);
		auto &mask = vdata.validity;
		idx_t result_count = 0;
		idx_t i = 0;
		if constexpr (UseSelectionBatch<T, OP>() && !CAN_HAVE_NULL) {
			if (!sel.IsSet() && !vdata.sel->IsSet()) {
				array_ptr<sel_t> output(result_sel.data(), result_sel.Capacity());
				for (; i + 64 <= approved_tuple_count; i += 64) {
					bool matches[64];
					for (idx_t j = 0; j < 64; j++) {
						matches[j] = OP::Operation(data[i + j], predicate);
					}
					auto destination = output.SubArray(result_count, 64);
					result_count += SelectionVector::SelectFromBoolean(matches, nullptr, 64, destination, {}, i);
				}
			}
		}
		for (; i < approved_tuple_count; i++) {
			auto idx = sel.get_index(i);
			auto vector_idx = vdata.sel->get_index(idx);
			bool comparison_result =
			    (!CAN_HAVE_NULL || mask.RowIsValid(vector_idx)) && OP::Operation(data[vector_idx], predicate);
			result_sel.set_index(result_count, idx);
			result_count += comparison_result;
		}
		return result_count;
	}

	template <class T, class OP>
	idx_t SelectOperation(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t approved_tuple_count) {
		auto predicate = constant.GetValueUnsafe<T>();
		if (vdata.validity.CannotHaveNull()) {
			return TemplatedSelect<T, OP, false>(vdata, predicate, sel, approved_tuple_count);
		}
		return TemplatedSelect<T, OP, true>(vdata, predicate, sel, approved_tuple_count);
	}

	template <class T, class OP>
	idx_t SelectEquality(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t approved_tuple_count) {
		if constexpr (std::is_same_v<T, string_t>) {
			if (constant.GetValueUnsafe<string_t>().IsInlined()) {
				using INLINED_OP = typename InlinedStringEqualityOperator<OP>::OPERATOR;
				return SelectOperation<string_t, INLINED_OP>(vdata, sel, approved_tuple_count);
			}
		}
		return SelectOperation<T, OP>(vdata, sel, approved_tuple_count);
	}

	template <class T, class OP>
	idx_t SelectOrdering(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t approved_tuple_count) {
		if constexpr (std::is_same_v<T, string_t>) {
			auto mode =
			    StringComparison::SelectMode(vdata, constant.GetValueUnsafe<string_t>(), sel, approved_tuple_count);
			return StringComparison::Dispatch<OP>(
			    mode, [&](auto op) { return SelectOperation<T, decltype(op)>(vdata, sel, approved_tuple_count); });
		}
		return SelectOperation<T, OP>(vdata, sel, approved_tuple_count);
	}

	template <class T, class OP>
	idx_t Select(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t approved_tuple_count) {
		if constexpr (std::is_same_v<OP, Equals> || std::is_same_v<OP, NotEquals>) {
			return SelectEquality<T, OP>(vdata, sel, approved_tuple_count);
		} else {
			return SelectOrdering<T, OP>(vdata, sel, approved_tuple_count);
		}
	}

	void PrepareCapacity(idx_t count) {
		if (current_capacity >= count) {
			return;
		}
		result_sel.Initialize(count);
		current_capacity = count;
	}

	using compare_value_t = bool (*)(const_data_ptr_t value, const Value &constant);

	template <class T, class OP>
	static bool CompareValue(const_data_ptr_t value, const Value &constant) {
		return OP::Operation(Load<T>(value), constant.GetValueUnsafe<T>());
	}

	ExpressionType comparison_type;
	Value constant;
	SelectionVector result_sel;
	idx_t current_capacity = 0;
	compare_value_t compare_value;
};

template <class T>
struct InListPredicate {
	static constexpr bool SELECTS_BY_MASK = true;

	explicit InListPredicate(const vector<Value> &values) {
		constants.reserve(values.size());
		for (auto &value : values) {
			if (!value.IsNull()) {
				constants.push_back(value.GetValueUnsafe<T>());
			}
		}
	}

	bool Matches(const T &value) const {
		bool match = false;
		for (const auto &constant : constants) {
			match |= WithEquality(constant, [&](const auto &equality) { return equality.Matches(value); });
		}
		return match;
	}

	uint64_t MatchBlock(const filter_storage_t<T> *rows) const {
		uint64_t bits = 0;
		for (const auto &constant : constants) {
			bits |= WithEquality(constant, [&](const auto &equality) { return equality.MatchBlock(rows); });
		}
		return bits;
	}

	template <class SELECT>
	idx_t SelectRows(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t count,
	                 const SELECT &select) const {
		return select([&](const T &value) { return Matches(value); });
	}

private:
	template <class FUNC>
	static auto WithEquality(const T &constant, const FUNC &func) {
		if constexpr (std::is_same_v<T, string_t>) {
			if (constant.IsInlined()) {
				return func(ComparisonPredicate<T, InlinedStringEquals> {constant});
			}
		}
		return func(ComparisonPredicate<T, Equals> {constant});
	}

	vector<T> constants;
};

template <class T, class LOWER, class UPPER>
struct BetweenPredicate {
	static constexpr bool SELECTS_BY_MASK = !std::is_same_v<T, string_t>;

	explicit BetweenPredicate(const vector<Value> &bounds)
	    : lower {bounds[0].GetValueUnsafe<T>()}, upper {bounds[1].GetValueUnsafe<T>()} {
	}

	bool Matches(const T &value) const {
		if constexpr (InlineComparison::COMPARES_ANY_BITS<T>) {
			const bool above = lower.Matches(value);
			const bool below = upper.Matches(value);
			return above & below;
		} else {
			return lower.Matches(value) && upper.Matches(value);
		}
	}

	uint64_t MatchBlock(const filter_storage_t<T> *rows) const {
		return MatchRows<T>(*this, rows);
	}

	template <class SELECT>
	idx_t SelectRows(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t count,
	                 const SELECT &select) const {
		if constexpr (std::is_same_v<T, string_t>) {
			const auto lower_mode = StringComparison::SelectMode(vdata, lower.constant, sel, count);
			const auto upper_mode = StringComparison::SelectMode(vdata, upper.constant, sel, count);
			return StringComparison::Dispatch<LOWER>(lower_mode, [&](auto lower_op) {
				return StringComparison::Dispatch<UPPER>(upper_mode, [&](auto upper_op) {
					return select([&](const T &value) {
						return decltype(lower_op)::Operation(value, lower.constant) &&
						       decltype(upper_op)::Operation(value, upper.constant);
					});
				});
			});
		} else {
			return select([&](const T &value) { return Matches(value); });
		}
	}

private:
	ComparisonPredicate<T, LOWER> lower;
	ComparisonPredicate<T, UPPER> upper;
};

template <class T, class PREDICATE>
class TypedFilterExecutor final : public ExpressionFilterExecutor {
public:
	explicit TypedFilterExecutor(vector<Value> constants_p) : constants(std::move(constants_p)), predicate(constants) {
	}

	bool CanCache() const override {
		return true;
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		return CreateBooleanCache(*this, values, count);
	}

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		(void)scan_count;
		const auto count = approved_tuple_count;
		if (count == 0) {
			return 0;
		}
		if (current_capacity < count) {
			result_sel.Initialize(count);
			current_capacity = count;
		}
		if (PREDICATE::SELECTS_BY_MASK && CanSelectByMask(sel, vector, count)) {
			approved_tuple_count = SelectByMask(*this, vector, count, result_sel);
		} else {
			UnifiedVectorFormat vdata;
			vector.ToUnifiedFormat(vdata);
			approved_tuple_count = predicate.SelectRows(
			    vdata, sel, count, [&](const auto &matches) { return Select(vdata, sel, count, matches); });
		}
		if (approved_tuple_count != count) {
			sel.Initialize(result_sel);
		}
		return approved_tuple_count;
	}

	bool FiltersMasks() const override {
		return !std::is_same_v<T, string_t>;
	}

	void FilterMask(Vector &vector, idx_t count, uint64_t *mask) override {
		D_ASSERT(vector.GetVectorType() == VectorType::FLAT_VECTOR);
		MaskFlat<T>(predicate, vector, count, mask);
	}

	bool FiltersValues() const override {
		return true;
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		return valid && predicate.Matches(Load<T>(value));
	}

private:
	template <class MATCHES>
	idx_t Select(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t count, const MATCHES &matches) {
		return vdata.validity.CannotHaveNull() ? TemplatedSelect<false>(vdata, sel, count, matches)
		                                       : TemplatedSelect<true>(vdata, sel, count, matches);
	}

	template <bool CAN_HAVE_NULL, class MATCHES>
	idx_t TemplatedSelect(const UnifiedVectorFormat &vdata, const SelectionVector &sel, idx_t count,
	                      const MATCHES &matches) {
		const auto data = UnifiedVectorFormat::GetData<T>(vdata);
		idx_t result_count = 0;
		idx_t i = 0;
		if constexpr (PREDICATE::SELECTS_BY_MASK && !CAN_HAVE_NULL) {
			if (!sel.IsSet() && !vdata.sel->IsSet()) {
				const auto rows = UnifiedVectorFormat::GetData<filter_storage_t<T>>(vdata);
				array_ptr<sel_t> output(result_sel.data(), result_sel.Capacity());
				for (; i + 64 <= count; i += 64) {
					const auto bits = predicate.MatchBlock(rows + i);
					result_count +=
					    SelectionVector::SelectFromMask(&bits, 64, output.SubArray(result_count, 64), true, i);
				}
			}
		}
		for (; i < count; i++) {
			const auto idx = sel.get_index(i);
			const auto vector_idx = vdata.sel->get_index(idx);
			result_sel.set_index(result_count, idx);
			result_count += (!CAN_HAVE_NULL || vdata.validity.RowIsValid(vector_idx)) && matches(data[vector_idx]);
		}
		return result_count;
	}

	vector<Value> constants;
	PREDICATE predicate;
	SelectionVector result_sel;
	idx_t current_capacity = 0;
};

static bool KeepOptionalSelection(const SelectivityOptionalFilterState::SelectivityStats &stats, idx_t accepted,
                                  idx_t processed) {
	return static_cast<double>(accepted) < static_cast<double>(processed) * stats.selectivity_threshold;
}

class DynamicFilterExecutor final : public ExpressionFilterExecutor {
public:
	DynamicFilterExecutor(shared_ptr<DynamicFilterData> filter_data_p, LogicalType column_type_p)
	    : filter_data(std::move(filter_data_p)), column_type(std::move(column_type_p)) {
	}

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		Refresh();
		if (!comparison) {
			return approved_tuple_count;
		}
		return comparison->FilterSelection(sel, vector, scan_count, approved_tuple_count);
	}

	bool FiltersValues() const override {
		return true;
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		Refresh();
		return !comparison || comparison->FilterValue(value, valid);
	}

private:
	void Refresh() {
		if (filter_data->version.load(std::memory_order_acquire) == version) {
			return;
		}
		Value constant;
		{
			annotated_shared_lock<annotated_shared_mutex> guard(filter_data->lock);
			constant = filter_data->constant;
			version = filter_data->version.load(std::memory_order_relaxed);
		}
		if (version == 0 || constant.type() != column_type) {
			comparison.reset();
		} else if (comparison) {
			comparison->SetConstant(std::move(constant));
		} else {
			comparison = make_uniq<ComparisonFilterExecutor>(filter_data->comparison_type, std::move(constant));
		}
	}

	shared_ptr<DynamicFilterData> filter_data;
	LogicalType column_type;
	idx_t version = 0;
	unique_ptr<ComparisonFilterExecutor> comparison;
};

template <bool IS_NULL>
class NullFilterExecutor final : public ExpressionFilterExecutor {
public:
	bool CanCache() const override {
		return true;
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		return CreateBooleanCache(*this, values, count);
	}
	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		(void)scan_count;
		if (approved_tuple_count == 0) {
			return 0;
		}
		if (current_capacity < approved_tuple_count) {
			result_sel.Initialize(approved_tuple_count);
			current_capacity = approved_tuple_count;
		}
		const auto before_count = approved_tuple_count;
		if (CanSelectByMask(sel, vector, approved_tuple_count) && FlatVector::Validity(vector).CanHaveNull()) {
			approved_tuple_count = SelectByMask(*this, vector, approved_tuple_count, result_sel);
		} else {
			approved_tuple_count = Select(sel, vector, approved_tuple_count);
		}
		if (approved_tuple_count != before_count) {
			sel.Initialize(result_sel);
		}
		return approved_tuple_count;
	}

	bool FiltersMasks() const override {
		return true;
	}

	void FilterMask(Vector &vector, idx_t count, uint64_t *mask) override {
		D_ASSERT(vector.GetVectorType() == VectorType::FLAT_VECTOR);
		const auto &validity = FlatVector::Validity(vector);
		for (idx_t first = 0; first < count; first += 64) {
			const auto valid = validity.GetValidityEntry(first / 64);
			const auto in_rows = ValidityMask::EntryWithValidBits(MinValue<idx_t>(64, count - first));
			mask[first / 64] &= (IS_NULL ? ~valid : valid) & in_rows;
		}
	}

	bool FiltersValues() const override {
		return true;
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		return valid != IS_NULL;
	}

private:
	idx_t Select(const SelectionVector &sel, const Vector &vector, idx_t count) {
		UnifiedVectorFormat vdata;
		vector.ToUnifiedFormat(vdata);
		const auto no_nulls = vdata.validity.CannotHaveNull();
		if (no_nulls || vector.GetVectorType() == VectorType::CONSTANT_VECTOR) {
			const auto valid = no_nulls || vdata.validity.RowIsValid(0);
			return valid != IS_NULL ? count : 0;
		}
		idx_t result_count = 0;
		for (idx_t i = 0; i < count; i++) {
			const auto idx = sel.get_index(i);
			result_sel.set_index(result_count, idx);
			result_count += vdata.validity.RowIsValid(vdata.sel->get_index(idx)) != IS_NULL;
		}
		return result_count;
	}

	SelectionVector result_sel;
	idx_t current_capacity = 0;
};

class SelectivityOptionalFilterExecutor final : public ExpressionFilterExecutor {
public:
	SelectivityOptionalFilterExecutor(unique_ptr<ExpressionFilterExecutor> child_p, idx_t n_vectors_to_check,
	                                  float selectivity_threshold)
	    : child(std::move(child_p)), stats(n_vectors_to_check, selectivity_threshold) {
	}

	bool CanCache() const override {
		return child && child->CanCache();
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override;

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		if (approved_tuple_count == 0) {
			return 0;
		}
		if (!child) {
			return approved_tuple_count;
		}
		if (!stats.IsActive()) {
			stats.Update(0, 0);
			return approved_tuple_count;
		}
		const auto before_count = approved_tuple_count;
		const auto had_selection = sel.IsSet();
		child->FilterSelection(sel, vector, scan_count, approved_tuple_count);
		stats.Update(approved_tuple_count, before_count);
		if (!had_selection && !KeepOptionalSelection(stats, approved_tuple_count, before_count)) {
			sel = SelectionVector();
			approved_tuple_count = before_count;
		}
		return approved_tuple_count;
	}

	bool FiltersValues() const override {
		return !child || child->FiltersValues();
	}

	bool FilterValue(const_data_ptr_t value, bool valid) override {
		return !child || child->FilterValue(value, valid);
	}

private:
	unique_ptr<ExpressionFilterExecutor> child;
	SelectivityOptionalFilterState::SelectivityStats stats;
};

class ConjunctionFilterCache final : public TableFilterCache {
public:
	ConjunctionFilterCache(vector<unique_ptr<TableFilterCache>> children_p, AdaptiveFilter &adaptive_filter_p)
	    : children(std::move(children_p)), adaptive_filter(adaptive_filter_p) {
	}

protected:
	bool CanAcceptAllInternal() const override {
		for (const auto &child : children) {
			if (!child->CanAcceptAll()) {
				return false;
			}
		}
		return true;
	}

	void FilterConstantInternal(idx_t value_index, idx_t &count) override {
		// A cached constant only requires a mask lookup per child.
		FilterConjunction(
		    adaptive_filter.get(), children, count,
		    [&](TableFilterCache &child) { child.FilterConstant(value_index, count); }, false);
	}

	void FilterInternal(const SelectionVector &values, SelectionVector &sel, idx_t &count) override {
		FilterConjunction(
		    adaptive_filter.get(), children, count, [&](TableFilterCache &child) { child.Filter(values, sel, count); },
		    !CanAcceptAllInternal());
	}

	void FilterRunsInternal(const SelectionVector &values, array_ptr<const idx_t> row_counts, SelectionVector &sel,
	                        idx_t &count) override {
		FilterConjunction(
		    adaptive_filter.get(), children, count,
		    [&](TableFilterCache &child) { child.FilterRuns(values, row_counts, sel, count); },
		    !CanAcceptAllInternal());
	}

private:
	vector<unique_ptr<TableFilterCache>> children;
	reference<AdaptiveFilter> adaptive_filter;
};

static idx_t CountRunRows(array_ptr<const idx_t> row_counts, const SelectionVector &sel, idx_t count) {
	idx_t rows = 0;
	for (idx_t i = 0; i < count; i++) {
		rows += row_counts[sel.get_index(i)];
	}
	return rows;
}

class OptionalFilterCache final : public TableFilterCache {
public:
	OptionalFilterCache(unique_ptr<TableFilterCache> child_p, SelectivityOptionalFilterState::SelectivityStats &stats_p)
	    : child(std::move(child_p)), stats(stats_p) {
	}

protected:
	bool CanAcceptAllInternal() const override {
		return !stats.get().IsActive() || child->CanAcceptAll();
	}

	void FilterConstantInternal(idx_t value_index, idx_t &count) override {
		if (count == 0) {
			return;
		}
		if (!stats.get().IsActive()) {
			stats.get().Update(0, 0);
			return;
		}
		const auto before_count = count;
		child->FilterConstant(value_index, count);
		stats.get().Update(count, before_count);
		if (!KeepOptionalSelection(stats.get(), count, before_count)) {
			count = before_count;
		}
	}

	void FilterInternal(const SelectionVector &values, SelectionVector &sel, idx_t &count) override {
		if (count == 0) {
			return;
		}
		if (!stats.get().IsActive()) {
			stats.get().Update(0, 0);
			return;
		}
		const auto before_count = count;
		const auto had_selection = sel.IsSet();
		child->Filter(values, sel, count);
		stats.get().Update(count, before_count);
		if (!had_selection && !KeepOptionalSelection(stats.get(), count, before_count)) {
			sel = SelectionVector();
			count = before_count;
		}
	}

	void FilterRunsInternal(const SelectionVector &values, array_ptr<const idx_t> row_counts, SelectionVector &sel,
	                        idx_t &count) override {
		if (!stats.get().IsActive()) {
			for (idx_t i = 0; i < count; i++) {
				if (row_counts[sel.get_index(i)] != 0) {
					stats.get().Update(0, 0);
					break;
				}
			}
			return;
		}
		const auto before_rows = CountRunRows(row_counts, sel, count);
		if (before_rows == 0) {
			return;
		}
		const auto before_count = count;
		const auto had_selection = sel.IsSet();
		child->FilterRuns(values, row_counts, sel, count);
		const auto accepted_rows = count == before_count ? before_rows : CountRunRows(row_counts, sel, count);
		stats.get().Update(accepted_rows, before_rows);
		if (!had_selection && !KeepOptionalSelection(stats.get(), accepted_rows, before_rows)) {
			sel = SelectionVector();
			count = before_count;
		}
	}

private:
	unique_ptr<TableFilterCache> child;
	reference<SelectivityOptionalFilterState::SelectivityStats> stats;
};

unique_ptr<TableFilterCache> ConjunctionAndFilterExecutor::CreateCache(Vector &values, idx_t count) {
	vector<unique_ptr<TableFilterCache>> caches;
	for (auto &child : children) {
		caches.push_back(child->CreateCache(values, count));
	}
	return make_uniq<ConjunctionFilterCache>(std::move(caches), adaptive_filter);
}

unique_ptr<TableFilterCache> SelectivityOptionalFilterExecutor::CreateCache(Vector &values, idx_t count) {
	return make_uniq<OptionalFilterCache>(child->CreateCache(values, count), stats);
}

class BloomFilterExecutor final : public ExpressionFilterExecutor {
public:
	BloomFilterExecutor(const BloomFilterFunctionData &data, bool inside_selectivity_optional)
	    : filter(data.filter), locality(data.locality), filters_null_values(data.filters_null_values),
	      hashes(LogicalType::HASH) {
		if (!inside_selectivity_optional && data.n_vectors_to_check != 0) {
			stats = make_uniq<SelectivityOptionalFilterState::SelectivityStats>(data.n_vectors_to_check,
			                                                                    data.selectivity_threshold);
		}
	}

	bool CanCache() const override {
		return !stats && filter && filter->IsSealed() && filter->IsPublished();
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		D_ASSERT(CanCache());
		return CreateBooleanCache(*this, values, count);
	}

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		if (approved_tuple_count == 0) {
			return 0;
		}
		if (!filter || !filter->IsInitialized()) {
			return approved_tuple_count;
		}
		if (stats && !stats->IsActive()) {
			stats->Update(0, 0);
			return approved_tuple_count;
		}

		const auto hash_capacity = sel.IsSet() ? scan_count : approved_tuple_count;
		PrepareCapacity(hash_capacity);
		if (sel.IsSet() && sel.data() == bloom_sel.data()) {
			bloom_sel.Initialize(current_capacity);
		}
		if (sel.IsSet()) {
			VectorOperations::Hash(vector, hashes, sel, approved_tuple_count);
			if (hashes.GetVectorType() == VectorType::FLAT_VECTOR) {
				FlatVector::SetSize(hashes, count_t(hash_capacity));
			}
		} else {
			VectorOperations::Hash(vector, hashes, approved_tuple_count);
		}

		optional_ptr<const SelectionVector> active_sel = sel.IsSet() ? &sel : nullptr;
		const auto bloom_count = ProbeBloomFilter(active_sel, approved_tuple_count);
		if (filters_null_values || bloom_count == approved_tuple_count) {
			if (stats) {
				stats->Update(bloom_count, approved_tuple_count);
			}
			TranslateSelection(sel, bloom_count, approved_tuple_count);
			approved_tuple_count = bloom_count;
			return approved_tuple_count;
		}

		auto result_count = AddNullsToBloomSelection(sel, vector, bloom_count, approved_tuple_count);
		if (stats) {
			stats->Update(result_count, approved_tuple_count);
		}
		approved_tuple_count = result_count;
		return approved_tuple_count;
	}

private:
	idx_t ProbeBloomFilter(optional_ptr<const SelectionVector> sel, idx_t approved_tuple_count) {
		const auto view = GetBloomFilterReadView(*filter, locality);
		if (hashes.GetVectorType() == VectorType::CONSTANT_VECTOR) {
			const auto hash = *ConstantVector::GetData<hash_t>(hashes);
			return view.LookupOne(hash) ? approved_tuple_count : 0;
		}
		if (hashes.GetVectorType() != VectorType::FLAT_VECTOR) {
			hashes.Flatten();
		}
		D_ASSERT(hashes.GetVectorType() == VectorType::FLAT_VECTOR);
		if (sel) {
			return view.LookupHashes(hashes, *sel, bloom_sel, approved_tuple_count);
		}
		return view.LookupHashes(hashes, bloom_sel, approved_tuple_count);
	}

	idx_t AddNullsToBloomSelection(SelectionVector &sel, Vector &vector, idx_t bloom_count,
	                               idx_t approved_tuple_count) {
		UnifiedVectorFormat input_data;
		vector.ToUnifiedFormat(input_data);
		if (input_data.validity.CannotHaveNull()) {
			TranslateSelection(sel, bloom_count, approved_tuple_count);
			return bloom_count;
		}

		PrepareResultCapacity(approved_tuple_count);
		idx_t result_count = 0;
		idx_t bloom_idx = 0;
		for (idx_t i = 0; i < approved_tuple_count; i++) {
			const auto matched = bloom_idx < bloom_count && bloom_sel.get_index_unsafe(bloom_idx) == i;
			if (matched) {
				bloom_idx++;
			}
			const auto idx = sel.IsSet() ? sel.get_index(i) : i;
			const auto input_idx = input_data.sel->get_index(idx);
			bool passed;
			if (!input_data.validity.RowIsValid(input_idx)) {
				passed = !filters_null_values;
			} else {
				passed = matched;
			}
			if (passed) {
				result_sel.set_index(result_count++, idx);
			}
		}
		sel.Initialize(result_sel);
		return result_count;
	}

	void PrepareCapacity(idx_t count) {
		if (current_capacity >= count) {
			return;
		}
		hashes.Initialize(VectorDataInitialization::UNINITIALIZED, count);
		bloom_sel.Initialize(count);
		current_capacity = count;
	}

	void PrepareResultCapacity(idx_t count) {
		if (result_capacity >= count) {
			return;
		}
		result_sel.Initialize(count);
		result_capacity = count;
	}

	void TranslateSelection(SelectionVector &sel, idx_t result_count, idx_t approved_tuple_count) {
		if (result_count == approved_tuple_count) {
			return;
		}
		if (sel.IsSet()) {
			for (idx_t i = 0; i < result_count; i++) {
				const auto flat_sel_idx = bloom_sel.get_index(i);
				const auto original_sel_idx = sel.get_index(flat_sel_idx);
				sel.set_index(i, original_sel_idx);
			}
		} else {
			sel.Initialize(bloom_sel);
		}
	}

	shared_ptr<const BloomFilter> filter;
	BloomFilterReadLocality locality;
	bool filters_null_values;
	Vector hashes;
	SelectionVector bloom_sel;
	SelectionVector result_sel;
	idx_t current_capacity = 0;
	idx_t result_capacity = 0;
	unique_ptr<SelectivityOptionalFilterState::SelectivityStats> stats;
};

class PrefixRangeFilterExecutor final : public ExpressionFilterExecutor {
public:
	PrefixRangeFilterExecutor(const PrefixRangeFunctionData &data, bool inside_selectivity_optional)
	    : filter(data.filter), filters_null_values(data.filters_null_values) {
		if (!inside_selectivity_optional && data.n_vectors_to_check != 0) {
			stats = make_uniq<SelectivityOptionalFilterState::SelectivityStats>(data.n_vectors_to_check,
			                                                                    data.selectivity_threshold);
		}
	}

	bool CanCache() const override {
		return !stats && filter && filter->IsInitialized() && filter->IsPublished();
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		D_ASSERT(CanCache());
		return CreateBooleanCache(*this, values, count);
	}

	idx_t FilterSelection(SelectionVector &sel, Vector &vector, idx_t scan_count,
	                      idx_t &approved_tuple_count) override {
		if (approved_tuple_count == 0) {
			return 0;
		}
		if (!filter || !filter->IsInitialized()) {
			return approved_tuple_count;
		}
		if (stats && !stats->IsActive()) {
			stats->Update(0, 0);
			return approved_tuple_count;
		}

		PrepareCapacity(approved_tuple_count);
		if (sel.IsSet() && sel.data() == local_sel.data()) {
			local_sel.Initialize(current_capacity);
		}
		const auto has_selection = sel.IsSet();
		const auto result_count = has_selection ? filter->LookupKeys(vector, sel, local_sel, approved_tuple_count)
		                                        : filter->LookupKeys(vector, local_sel, approved_tuple_count);
		idx_t final_count;
		if (!filters_null_values && result_count != approved_tuple_count) {
			final_count = AddNullsToSelection(sel, vector, result_count, approved_tuple_count);
		} else {
			final_count = result_count;
			if (result_count != approved_tuple_count && has_selection) {
				TranslateSelection(sel, result_count);
			} else if (result_count != approved_tuple_count) {
				sel.Initialize(local_sel);
			}
		}
		if (stats) {
			stats->Update(final_count, approved_tuple_count);
		}
		approved_tuple_count = final_count;
		return approved_tuple_count;
	}

private:
	idx_t AddNullsToSelection(SelectionVector &sel, Vector &vector, idx_t filter_count, idx_t approved_tuple_count) {
		UnifiedVectorFormat input_data;
		vector.ToUnifiedFormat(input_data);
		if (input_data.validity.CannotHaveNull()) {
			if (sel.IsSet()) {
				TranslateSelection(sel, filter_count);
			} else if (filter_count != approved_tuple_count) {
				sel.Initialize(local_sel);
			}
			return filter_count;
		}

		idx_t result_count = 0;
		idx_t filter_idx = 0;
		for (idx_t i = 0; i < approved_tuple_count; i++) {
			const auto matched = filter_idx < filter_count && local_sel.get_index_unsafe(filter_idx) == i;
			filter_idx += matched;
			const auto idx = sel.IsSet() ? sel.get_index(i) : i;
			const auto input_idx = input_data.sel->get_index(idx);
			if (matched || !input_data.validity.RowIsValid(input_idx)) {
				result_sel.set_index(result_count++, idx);
			}
		}
		sel.Initialize(result_sel);
		return result_count;
	}

	void PrepareCapacity(idx_t count) {
		if (current_capacity >= count) {
			return;
		}
		local_sel.Initialize(count);
		result_sel.Initialize(count);
		current_capacity = count;
	}

	void TranslateSelection(SelectionVector &sel, idx_t result_count) {
		for (idx_t i = 0; i < result_count; i++) {
			result_sel.set_index(i, sel.get_index(local_sel.get_index(i)));
		}
		sel.Initialize(result_sel);
	}

	optional_ptr<PrefixRangeFilter> filter;
	bool filters_null_values;
	SelectionVector local_sel;
	SelectionVector result_sel;
	idx_t current_capacity = 0;
	unique_ptr<SelectivityOptionalFilterState::SelectivityStats> stats;
};

static bool IsColumnReferenceFunction(const BoundFunctionExpression &func) {
	auto &children = func.GetChildren();
	if (children.size() != 1 || children[0]->GetExpressionClass() != ExpressionClass::BOUND_REF) {
		return false;
	}
	auto &ref = children[0]->Cast<BoundReferenceExpression>();
	return ref.Index() == 0;
}

static bool IsColumnReferenceExpression(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_REF) {
		return false;
	}
	auto &ref = expr.Cast<BoundReferenceExpression>();
	return ref.Index() == 0;
}

static bool IsSupportedComparisonType(PhysicalType type) {
	switch (type) {
	case PhysicalType::BOOL:
	case PhysicalType::INT8:
	case PhysicalType::INT16:
	case PhysicalType::INT32:
	case PhysicalType::INT64:
	case PhysicalType::INT128:
	case PhysicalType::UINT8:
	case PhysicalType::UINT16:
	case PhysicalType::UINT32:
	case PhysicalType::UINT64:
	case PhysicalType::UINT128:
	case PhysicalType::FLOAT:
	case PhysicalType::DOUBLE:
	case PhysicalType::INTERVAL:
	case PhysicalType::VARCHAR:
		return true;
	default:
		return false;
	}
}

static unique_ptr<ExpressionFilterExecutor> TryCreateComparisonExecutor(const BoundFunctionExpression &func) {
	auto comparison_type = func.GetExpressionType();
	switch (comparison_type) {
	case ExpressionType::COMPARE_EQUAL:
	case ExpressionType::COMPARE_NOTEQUAL:
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
	case ExpressionType::COMPARE_LESSTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		break;
	default:
		return nullptr;
	}

	auto &left = BoundComparisonExpression::Left(func);
	auto &right = BoundComparisonExpression::Right(func);
	optional_ptr<const BoundConstantExpression> constant;
	optional_ptr<const Expression> column;
	if (IsColumnReferenceExpression(left) && right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		column = &left;
		constant = &right.Cast<BoundConstantExpression>();
	} else if (IsColumnReferenceExpression(right) && left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		column = &right;
		comparison_type = FlipComparisonExpression(comparison_type);
		constant = &left.Cast<BoundConstantExpression>();
	}
	if (!constant) {
		return nullptr;
	}
	const auto column_type = column->GetReturnType().InternalType();
	const auto constant_type = constant->GetValue().type().InternalType();
	if (column_type != constant_type || !IsSupportedComparisonType(column_type)) {
		return nullptr;
	}
	return make_uniq<ComparisonFilterExecutor>(comparison_type, constant->GetValue());
}

template <class T, class LOWER, class UPPER>
static unique_ptr<ExpressionFilterExecutor> CreateBetweenExecutor(vector<Value> bounds) {
	return make_uniq<TypedFilterExecutor<T, BetweenPredicate<T, LOWER, UPPER>>>(std::move(bounds));
}

static unique_ptr<ExpressionFilterExecutor> TryCreateBetweenExecutor(const BoundFunctionExpression &func) {
	if (!BoundBetweenExpression::HasValidBindData(func) ||
	    !IsColumnReferenceExpression(BoundBetweenExpression::Input(func))) {
		return nullptr;
	}
	const auto column_type = BoundBetweenExpression::Input(func).GetReturnType().InternalType();
	if (!IsSupportedComparisonType(column_type)) {
		return nullptr;
	}
	vector<Value> bounds;
	for (auto bound : {&BoundBetweenExpression::LowerBound(func), &BoundBetweenExpression::UpperBound(func)}) {
		if (bound->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return nullptr;
		}
		bounds.push_back(bound->Cast<BoundConstantExpression>().GetValue());
		if (bounds.back().type().InternalType() != column_type) {
			return nullptr;
		}
	}
	for (auto &bound : bounds) {
		if (bound.IsNull()) {
			return make_uniq<ComparisonFilterExecutor>(ExpressionType::COMPARE_EQUAL, std::move(bound));
		}
	}
	const auto lower_inclusive = BoundBetweenExpression::LowerInclusive(func);
	const auto upper_inclusive = BoundBetweenExpression::UpperInclusive(func);
	return VisitPhysicalType<true>(column_type, [&]<class T>() -> unique_ptr<ExpressionFilterExecutor> {
		if (lower_inclusive) {
			return upper_inclusive ? CreateBetweenExecutor<T, GreaterThanEquals, LessThanEquals>(std::move(bounds))
			                       : CreateBetweenExecutor<T, GreaterThanEquals, LessThan>(std::move(bounds));
		}
		return upper_inclusive ? CreateBetweenExecutor<T, GreaterThan, LessThanEquals>(std::move(bounds))
		                       : CreateBetweenExecutor<T, GreaterThan, LessThan>(std::move(bounds));
	});
}

static unique_ptr<ExpressionFilterExecutor> TryCreateInExecutor(const BoundOperatorExpression &expr,
                                                                bool inside_selectivity_optional) {
	if (!ExpressionFilter::IsNativeInFilter(expr)) {
		return nullptr;
	}
	auto &children = expr.GetChildren();
	const auto type = children[0]->GetReturnType().InternalType();
	if (!inside_selectivity_optional && type == PhysicalType::VARCHAR &&
	    children.size() - 1 > MAX_STRING_IN_COMPARISONS) {
		return nullptr;
	}
	vector<Value> constants;
	for (idx_t i = 1; i < children.size(); i++) {
		constants.push_back(children[i]->Cast<BoundConstantExpression>().GetValue());
	}
	return VisitPhysicalType<true>(type, [&]<class T>() -> unique_ptr<ExpressionFilterExecutor> {
		return make_uniq<TypedFilterExecutor<T, InListPredicate<T>>>(std::move(constants));
	});
}

static unique_ptr<ExpressionFilterExecutor> TryCreateFunctionExecutor(const BoundFunctionExpression &func,
                                                                      bool inside_selectivity_optional,
                                                                      optional_ptr<idx_t> cost) {
	if (func.GetExpressionType() == ExpressionType::COMPARE_BETWEEN) {
		return TryCreateBetweenExecutor(func);
	}
	if (func.GetChildren().size() == 2 && BoundComparisonExpression::IsComparison(func.GetExpressionType())) {
		return TryCreateComparisonExecutor(func);
	}
	if (!IsColumnReferenceFunction(func)) {
		return nullptr;
	}

	const auto &func_name = func.Function().GetName();
	if (func_name == OptionalFilterScalarFun::NAME) {
		return make_uniq<OptionalFilterExecutor>();
	}
	if (func_name == DynamicFilterScalarFun::NAME) {
		if (!func.BindInfo()) {
			return nullptr;
		}
		auto &filter_data = func.BindInfo()->Cast<DynamicFilterFunctionData>().filter_data;
		const auto &column_type = func.GetChildren()[0]->GetReturnType();
		if (!filter_data || !IsSupportedComparisonType(column_type.InternalType())) {
			return nullptr;
		}
		return make_uniq<DynamicFilterExecutor>(filter_data, column_type);
	}
	if (func_name == SelectivityOptionalFilterScalarFun::NAME) {
		auto optional_child = ExpressionFilter::GetOptionalFilterChild(func);
		if (!optional_child) {
			return make_uniq<OptionalFilterExecutor>();
		}
		auto child = TryCreateFastExecutor(*optional_child, true, cost);
		if (!child) {
			return nullptr;
		}
		auto &data = func.BindInfo()->Cast<SelectivityOptionalFilterFunctionData>();
		return make_uniq<SelectivityOptionalFilterExecutor>(std::move(child), data.n_vectors_to_check,
		                                                    data.selectivity_threshold);
	}
	if (func_name == BloomFilterScalarFun::NAME) {
		if (!func.BindInfo()) {
			return nullptr;
		}
		return make_uniq<BloomFilterExecutor>(func.BindInfo()->Cast<BloomFilterFunctionData>(),
		                                      inside_selectivity_optional);
	}
	if (func_name == PrefixRangeScalarFun::NAME) {
		if (!func.BindInfo()) {
			return nullptr;
		}
		return make_uniq<PrefixRangeFilterExecutor>(func.BindInfo()->Cast<PrefixRangeFunctionData>(),
		                                            inside_selectivity_optional);
	}
	return nullptr;
}

static unique_ptr<ExpressionFilterExecutor>
TryCreateFastExecutor(const Expression &expression, bool inside_selectivity_optional, optional_ptr<idx_t> cost) {
	if (cost) {
		*cost = ExpressionHeuristics::Cost(expression);
	}
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_FUNCTION:
		return TryCreateFunctionExecutor(expression.Cast<BoundFunctionExpression>(), inside_selectivity_optional, cost);
	case ExpressionClass::BOUND_OPERATOR: {
		auto &op = expression.Cast<BoundOperatorExpression>();
		if (op.GetExpressionType() == ExpressionType::COMPARE_IN) {
			return TryCreateInExecutor(op, inside_selectivity_optional);
		}
		if (op.GetChildren().size() != 1 || !IsColumnReferenceExpression(*op.GetChildren()[0])) {
			return nullptr;
		}
		switch (op.GetExpressionType()) {
		case ExpressionType::OPERATOR_IS_NULL:
			return make_uniq<NullFilterExecutor<true>>();
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return make_uniq<NullFilterExecutor<false>>();
		default:
			return nullptr;
		}
	}
	case ExpressionClass::BOUND_CONJUNCTION: {
		if (expression.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
		    expression.GetExpressionType() != ExpressionType::CONJUNCTION_OR) {
			return nullptr;
		}
		auto &conjunction = expression.Cast<BoundConjunctionExpression>();
		struct FilterCost {
			unique_ptr<ExpressionFilterExecutor> executor;
			idx_t cost;
		};
		vector<FilterCost> filters;
		const auto is_and = expression.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
		idx_t row_filter_count = 0;
		idx_t row_filter_index = 0;
		for (auto &child_expr : conjunction.GetChildren()) {
			idx_t child_cost = 0;
			auto child_executor =
			    TryCreateFastExecutor(*child_expr, inside_selectivity_optional, is_and ? &child_cost : nullptr);
			if (!child_executor) {
				return nullptr;
			}
			if (is_and && !ExpressionFilter::IsPruningOnlyExpression(*child_expr)) {
				row_filter_count++;
				row_filter_index = filters.size();
			}
			filters.push_back({std::move(child_executor), child_cost});
		}
		if (is_and) {
			// Keep pruning hints in the expression, but avoid an AND executor for zero or one row filter.
			if (row_filter_count == 0) {
				if (cost) {
					*cost = 0;
				}
				return make_uniq<OptionalFilterExecutor>();
			}
			if (row_filter_count == 1) {
				if (cost) {
					*cost = filters[row_filter_index].cost;
				}
				return std::move(filters[row_filter_index].executor);
			}
			std::stable_sort(filters.begin(), filters.end(),
			                 [](const FilterCost &left, const FilterCost &right) { return left.cost < right.cost; });
		}
		vector<unique_ptr<ExpressionFilterExecutor>> children;
		for (auto &filter : filters) {
			children.push_back(std::move(filter.executor));
		}
		if (is_and) {
			return make_uniq<ConjunctionAndFilterExecutor>(expression, std::move(children));
		}
		return make_uniq<ConjunctionOrFilterExecutor>(std::move(children));
	}
	default:
		return nullptr;
	}
}

unique_ptr<ExpressionFilterExecutor> ExpressionFilterExecutor::TryCreate(const Expression &expression,
                                                                         bool inside_selectivity_optional) {
	return TryCreateFastExecutor(expression, inside_selectivity_optional);
}

unique_ptr<TableFilterState> TableFilterState::Initialize(ClientContext &context, const TableFilter &filter) {
	auto &expr_filter = ExpressionFilter::GetExpressionFilter(filter, "TableFilterState::Initialize");
	return make_uniq<ExpressionFilterState>(context.GetContext(), *expr_filter.expr);
}

} // namespace duckdb
