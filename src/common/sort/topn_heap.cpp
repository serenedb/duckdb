#include "duckdb/common/sorting/topn_heap.hpp"

#include "duckdb/common/arena_containers/arena_vector.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/sorting/sort_key.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/common/types/string_heap.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include "pdqsort.h"

namespace duckdb {

TopNBoundaryValue::TopNBoundaryValue(const BoundOrderByNode &order, shared_ptr<DynamicFilterData> dynamic_filter_p)
    : dynamic_filter(std::move(dynamic_filter_p)), boundary_modifiers(order.type, order.null_order),
      boundary_vector(order.expression->GetReturnType(), 1) {
}

bool TopNBoundaryValue::TryGetBoundaryValue(string &result, idx_t &result_version) const {
	if (!lock.try_lock()) {
		return false;
	}
	const annotated_lock_guard<annotated_mutex> guard(lock, std::adopt_lock);
	result_version = version.load(std::memory_order_relaxed);
	if (is_set) {
		result = boundary_value;
	} else {
		result.clear();
	}
	return true;
}

string TopNBoundaryValue::GetBoundaryValue() const {
	const annotated_lock_guard<annotated_mutex> guard(lock);
	return is_set ? boundary_value : string();
}

void TopNBoundaryValue::Reset() {
	const annotated_lock_guard<annotated_mutex> guard(lock);
	boundary_value.clear();
	is_set = false;
	reports.clear();
	points.clear();
	producers.store(0, std::memory_order_relaxed);
	dynamic_value = Value();
	version.store(version.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void TopNBoundaryValue::UpdateValue(string_t new_boundary) {
	Value value;
	{
		const annotated_lock_guard<annotated_mutex> guard(lock);
		if (is_set && !(new_boundary < string_t(boundary_value))) {
			return;
		}
		boundary_value = new_boundary.GetString();
		is_set = true;
		version.store(version.load(std::memory_order_relaxed) + 1, std::memory_order_release);
		if (!dynamic_filter) {
			return;
		}
		FlatVector::ValidityMutable(boundary_vector).SetAllValid(1);
		CreateSortKeyHelpers::DecodeSortKey(new_boundary, boundary_vector, 0, boundary_modifiers);
		value = boundary_vector.GetValue(0);
		if (value.IsNull() || (!dynamic_value.IsNull() && ValueOperations::NotDistinctFrom(value, dynamic_value))) {
			return;
		}
		dynamic_value = value;
	}
	dynamic_filter->SetValue(std::move(value));
}

void TopNBoundaryValue::Contribute(idx_t producer, vector<Quantile> quantiles, idx_t limit) {
	string bound;
	{
		const annotated_lock_guard<annotated_mutex> guard(lock);
		if (producer >= reports.size()) {
			reports.resize(producer + 1);
		}
		reports[producer] = std::move(quantiles);
		points.clear();
		idx_t total = 0;
		for (auto &report : reports) {
			idx_t counted = 0;
			for (auto &quantile : report) {
				if (!is_set || quantile.key < boundary_value) {
					points.push_back({&quantile.key, quantile.rows - counted});
					total += quantile.rows - counted;
				}
				counted = quantile.rows;
			}
		}
		if (total < limit) {
			return;
		}
		const auto by_key = [](const Point &l, const Point &r) {
			return *l.key < *r.key;
		};
		auto first = points.begin();
		auto last = points.end();
		auto need = limit;
		while (last - first > 1) {
			const auto mid = first + (last - first) / 2;
			std::nth_element(first, mid, last, by_key);
			idx_t left = 0;
			for (auto it = first; it != mid; ++it) {
				left += it->rows;
			}
			if (left >= need) {
				last = mid;
			} else if (left + mid->rows >= need) {
				first = mid;
				break;
			} else {
				need -= left + mid->rows;
				first = mid + 1;
			}
		}
		bound = *first->key;
	}
	UpdateValue(string_t(bound));
}

//===--------------------------------------------------------------------===//
// TopNBoundarySelector
//===--------------------------------------------------------------------===//
TopNBoundarySelector::TopNBoundarySelector(Allocator &allocator, const vector<BoundOrderByNode> &orders)
    : comparison_cache(allocator, LogicalType::TINYINT), comparison(comparison_cache), ties(STANDARD_VECTOR_SIZE) {
	vector<LogicalType> key_types;
	for (auto &order : orders) {
		key_types.push_back(order.expression->GetReturnType());
		modifiers.emplace_back(order.type, order.null_order);
	}
	compare_chunk.InitializeEmpty(key_types);
	boundary_values.Initialize(allocator, key_types);
}

void TopNBoundarySelector::Decode(const string &sort_key, DataChunk &target) const {
	target.Reset();
	CreateSortKeyHelpers::DecodeSortKey(string_t(sort_key), target, 0, modifiers);
	for (auto &col : target.data) {
		col.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

bool TopNBoundarySelector::Refresh(const TopNBoundaryValue &global_boundary) {
	// An older local boundary remains valid if refreshing it would block.
	if (global_boundary.Version() != version && global_boundary.TryGetBoundaryValue(boundary_val, version) &&
	    !boundary_val.empty()) {
		// new boundary value - decode
		Decode(boundary_val, boundary_values);
	}
	return !boundary_val.empty();
}

void TopNBoundarySelector::Compare(const Vector &input, const Vector &bound, idx_t col, Vector &result, idx_t count) {
	const auto &modifier = modifiers[col];
	const bool descending = modifier.order_type == OrderType::DESCENDING;
	if (descending == (modifier.null_type == OrderByNullType::NULLS_FIRST)) {
		VectorOperations::DistinctComparatorFill(input, bound, result, count);
	} else {
		VectorOperations::DistinctComparatorNullsFirstFill(input, bound, result, count);
	}
}

const int8_t *TopNBoundarySelector::DictionaryOrders(const Vector &input, idx_t count) {
	static constexpr idx_t MAX_DICTIONARY_SIZE_THRESHOLD = 20000;
	if (input.GetVectorType() != VectorType::DICTIONARY_VECTOR) {
		return nullptr;
	}
	const auto size = DictionaryVector::DictionarySize(input);
	const auto &id = DictionaryVector::DictionaryId(input);
	if (!size.IsValid() || id.empty() || size.GetIndex() >= MAX_DICTIONARY_SIZE_THRESHOLD) {
		return nullptr;
	}
	const auto dictionary_size = size.GetIndex();
	if (id != dictionary_id || version != dictionary_version) {
		if (dictionary_size > STANDARD_VECTOR_SIZE && 2 * count <= STANDARD_VECTOR_SIZE) {
			return nullptr;
		}
		if (dictionary_size > dictionary_capacity) {
			dictionary_orders = make_uniq<Vector>(LogicalType::TINYINT, dictionary_size);
			dictionary_capacity = dictionary_size;
		}
		dictionary_id.clear();
		boundary_values.SetChildCardinality(dictionary_size);
		Compare(DictionaryVector::Child(input), boundary_values.data[0], 0, *dictionary_orders, dictionary_size);
		boundary_values.SetChildCardinality(count);
		dictionary_orders->Flatten();
		dictionary_id = id;
		dictionary_version = version;
	}
	return FlatVector::GetData<int8_t>(*dictionary_orders);
}

void TopNBoundarySelector::GatherOrders(const int8_t *dictionary, const Vector &input, idx_t count) {
	comparison.ResetFromCache(comparison_cache);
	const auto &rows = DictionaryVector::SelVector(input);
	auto result = FlatVector::GetDataMutable<int8_t>(comparison);
	for (idx_t i = 0; i < count; i++) {
		result[i] = dictionary[rows.get_index(i)];
	}
	FlatVector::SetSize(comparison, count);
}

void TopNBoundarySelector::Orders(const Vector &input, const Vector &bound, idx_t col, idx_t count, bool cached) {
	if (const auto dictionary = cached ? DictionaryOrders(input, count) : nullptr) {
		GatherOrders(dictionary, input, count);
		return;
	}
	comparison.ResetFromCache(comparison_cache);
	Compare(input, bound, col, comparison, count);
}

idx_t TopNBoundarySelector::Select(DataChunk &keys, DataChunk &bound, optional_ptr<const SelectionVector> sel,
                                   idx_t count, TopNBoundaryTies ties_mode, TopNBoundaryRowOrder row_order,
                                   SelectionVector &result) {
	const auto row_count = keys.size();
	bound.SetChildCardinality(row_count);
	const bool cached = !sel && &bound == &boundary_values;
	auto result_data = result.data();
	auto tie_data = ties.data();
	optional_ptr<const SelectionVector> rows_sel = sel;
	const sel_t *rows = sel ? sel->data() : nullptr;
	idx_t selected = 0;
	idx_t remaining = count;
	// the number of runs of rows that were appended to the result: each run is in the order of the input
	idx_t appended_runs = 0;
	for (idx_t col = 0; col < modifiers.size() && remaining > 0; col++) {
		auto &input = compare_chunk.data[col];
		if (rows_sel) {
			input.Slice(keys.data[col], *rows_sel, remaining);
		} else {
			input.Reference(keys.data[col]);
		}
		Orders(input, bound.data[col], col, remaining, cached && col == 0);
		const bool descending = modifiers[col].order_type == OrderType::DESCENDING;
		const auto before_order = descending ? int8_t(1) : int8_t(-1);
		if (comparison.GetVectorType() == VectorType::CONSTANT_VECTOR) {
			const auto order = *ConstantVector::GetData<int8_t>(comparison);
			if (order == 0) {
				continue;
			}
			if (order == before_order) {
				for (idx_t i = 0; i < remaining; i++) {
					result_data[selected++] = rows ? rows[i] : sel_t(i);
				}
				appended_runs++;
			}
			remaining = 0;
			break;
		}
		const auto orders = FlatVector::GetData<int8_t>(comparison);
		int8_t any_order = 0;
		for (idx_t i = 0; i < remaining; i++) {
			any_order |= orders[i];
		}
		if (any_order == 0) {
			continue;
		}
		const auto run_start = selected;
		idx_t tie_count = 0;
		for (idx_t i = 0; i < remaining; i++) {
			const auto row = rows ? rows[i] : sel_t(i);
			result_data[selected] = row;
			selected += orders[i] == before_order;
			tie_data[tie_count] = row;
			tie_count += orders[i] == 0;
		}
		appended_runs += selected > run_start;
		// the rows that are equal to the boundary on this key continue with the next key
		remaining = tie_count;
		rows_sel = &ties;
		rows = tie_data;
	}
	if (ties_mode == TopNBoundaryTies::INCLUDE && remaining > 0) {
		for (idx_t i = 0; i < remaining; i++) {
			result_data[selected++] = rows ? rows[i] : sel_t(i);
		}
		appended_runs++;
	}
	if (row_order == TopNBoundaryRowOrder::INPUT_ORDER && appended_runs > 1) {
		// the rows were selected key by key: restore the order of the input
		if (!selected_rows) {
			selected_rows = make_unsafe_uniq_array<bool>(STANDARD_VECTOR_SIZE);
		}
		memset(selected_rows.get(), 0, row_count * sizeof(bool));
		for (idx_t i = 0; i < selected; i++) {
			selected_rows[result.get_index(i)] = true;
		}
		idx_t result_idx = 0;
		for (idx_t row_idx = 0; row_idx < row_count; row_idx++) {
			result.set_index(result_idx, row_idx);
			result_idx += selected_rows[row_idx];
		}
		D_ASSERT(result_idx == selected);
	}
	return selected;
}

//===--------------------------------------------------------------------===//
// TopOneFunc
//===--------------------------------------------------------------------===//
//	Simple scalar min/max aggregation
template <typename T>
struct TopOneState {
	using value_type = T;
	bool is_set = false;
	bool is_null;
	value_type value;
};

template <typename OP, typename T>
struct TopOneOp {
	using STATE = TopOneState<T>;

	static idx_t Size() {
		return sizeof(STATE);
	}

	static optional_idx Update(data_ptr_t state_p, Vector &sort_key, const idx_t count) {
		auto &state = *reinterpret_cast<STATE *>(state_p);
		optional_idx result;
		UnifiedVectorFormat format;
		sort_key.ToUnifiedFormat(format);
		const auto data = format.GetData<typename STATE::value_type>();
		for (idx_t r = 0; r < count; ++r) {
			const auto idx = format.sel->get_index(r);
			STATE left;
			left.is_null = !format.validity.RowIsValid(idx);
			left.value = data[idx];
			auto &right = state;
			if (!state.is_set || OP::Operation(left.value, right.value, left.is_null, right.is_null)) {
				state = left;
				state.is_set = true;
				result = r;
			}
		}

		return result;
	}

	static bool Combine(const_data_ptr_t source_p, data_ptr_t target_p) {
		const auto &source = *reinterpret_cast<const STATE *>(source_p);
		auto &target = *reinterpret_cast<STATE *>(target_p);
		if (!source.is_set) {
			return false;
		} else if (!target.is_set || OP::Operation(source.value, target.value, source.is_null, target.is_null)) {
			target = source;
			return true;
		}
		return false;
	}
};

template <typename T, typename REDUCE_OP>
static unique_ptr<TopOneFunc> MakeTopOneFunc() {
	using OP = TopOneOp<REDUCE_OP, T>;
	auto result = make_uniq<TopOneFunc>();
	result->state_size = OP::Size;
	result->update = OP::Update;
	result->combine = OP::Combine;

	return result;
}

template <typename OP>
static unique_ptr<TopOneFunc> GetTopOneFunc(const BoundOrderByNode &order) {
	auto &expr = *order.expression;
	switch (expr.GetReturnType().InternalType()) {
	case PhysicalType::BOOL:
		return MakeTopOneFunc<int8_t, OP>();
	case PhysicalType::INT8:
		return MakeTopOneFunc<int8_t, OP>();
	case PhysicalType::INT16:
		return MakeTopOneFunc<int16_t, OP>();
	case PhysicalType::INT32:
		return MakeTopOneFunc<int32_t, OP>();
	case PhysicalType::INT64:
		return MakeTopOneFunc<int64_t, OP>();
	case PhysicalType::UINT8:
		return MakeTopOneFunc<uint8_t, OP>();
	case PhysicalType::UINT16:
		return MakeTopOneFunc<uint16_t, OP>();
	case PhysicalType::UINT32:
		return MakeTopOneFunc<uint32_t, OP>();
	case PhysicalType::UINT64:
		return MakeTopOneFunc<uint64_t, OP>();
	case PhysicalType::INT128:
		return MakeTopOneFunc<hugeint_t, OP>();
	case PhysicalType::UINT128:
		return MakeTopOneFunc<uhugeint_t, OP>();
	case PhysicalType::FLOAT:
		return MakeTopOneFunc<float, OP>();
	case PhysicalType::DOUBLE:
		return MakeTopOneFunc<double, OP>();
	case PhysicalType::INTERVAL:
		return MakeTopOneFunc<interval_t, OP>();
	default:
		return nullptr;
	}
}

static unique_ptr<TopOneFunc> TopOneFactory(const vector<BoundOrderByNode> &orders, idx_t limit, idx_t offset) {
	if (offset > 0 || limit != 1) {
		return nullptr;
	}

	if (orders.size() != 1) {
		return nullptr;
	}

	const auto &order = orders.front();
	switch (order.type) {
	case OrderType::ASCENDING:
		switch (order.null_order) {
		case OrderByNullType::NULLS_LAST:
			return GetTopOneFunc<DistinctLessThan>(order);
		case OrderByNullType::NULLS_FIRST:
			return GetTopOneFunc<DistinctLessThanNullsFirst>(order);
		default:
			break;
		}
		break;
	case OrderType::DESCENDING:
		switch (order.null_order) {
		case OrderByNullType::NULLS_LAST:
			return GetTopOneFunc<DistinctGreaterThanNullsFirst>(order);
		case OrderByNullType::NULLS_FIRST:
			return GetTopOneFunc<DistinctGreaterThan>(order);
		default:
			break;
		}
		break;
	default:
		break;
	}

	return nullptr;
}

//===--------------------------------------------------------------------===//
// TopNHeap
//===--------------------------------------------------------------------===//
TopNHeap::TopNHeap(ClientContext &context, const vector<LogicalType> &payload_types_p,
                   const vector<BoundOrderByNode> &orders_p, const vector<idx_t> &projections_p, idx_t limit,
                   idx_t offset)
    : allocator(BufferAllocator::Get(context)), payload_types(payload_types_p), orders(orders_p),
      projections(projections_p), limit(limit), offset(offset), heap_size(limit + offset), executor(context),
      matching_sel(STANDARD_VECTOR_SIZE), final_sel(STANDARD_VECTOR_SIZE) {
	// initialize the executor and the sort_chunk
	vector<LogicalType> sort_types;
	for (auto &order : orders) {
		auto &expr = order.expression;
		sort_types.push_back(expr->GetReturnType());
		executor.AddExpression(*expr);
		modifiers.emplace_back(order.type, order.null_order);
	}
	vector<LogicalType> sort_keys_type {LogicalType::BLOB};
	sort_keys.Initialize(allocator, sort_keys_type);
	sort_chunk.Initialize(allocator, sort_types);
	heap_data.Initialize(allocator, payload_types, InitialHeapAllocSize());
}

bool TopNHeap::CanOptimize(idx_t limit, idx_t cardinality) {
	// only check if we should switch to full sorting if we have estimated cardinality
	auto constant_limit = static_cast<double>(limit);
	auto child_card = static_cast<double>(cardinality);

	// if the limit is > 0.7% of the child cardinality, sorting the whole table is faster
	bool limit_is_large = constant_limit > 5000;
	if (constant_limit > child_card * 0.007 && limit_is_large) {
		return false;
	}

	return true;
}

bool TopNHeap::CheckBoundaryValues(DataChunk &sort_chunk, DataChunk &payload,
                                   const TopNBoundaryValue &global_boundary) {
	D_ASSERT(boundary_selector);
	if (!boundary_selector->Refresh(global_boundary)) {
		// no boundary value (yet) - don't do anything
		return true;
	}
	// we have boundary values
	// from these boundary values, determine which values we should insert (if any): the rows strictly before the
	// boundary (the heap holds the boundary row itself), in any order
	const auto final_count =
	    boundary_selector->Select(sort_chunk, boundary_selector->BoundaryValues(), nullptr, sort_chunk.size(),
	                              TopNBoundaryTies::EXCLUDE, TopNBoundaryRowOrder::ANY, final_sel);
	if (final_count == 0) {
		return false;
	}
	if (final_count < sort_chunk.size()) {
		sort_chunk.Slice(final_sel, final_count);
		payload.Slice(final_sel, final_count);
	}
	return true;
}

void TopNHeap::Sink(DataChunk &input, optional_ptr<TopNBoundaryValue> global_boundary) {
	if (heap_size == 0) {
		// LIMIT 0 without OFFSET - the heap can never hold any entry, so there is nothing to do
		return;
	}

	// compute the ordering values for the new chunk
	sort_chunk.Reset();
	executor.Execute(input, sort_chunk);

	AddRows(input, global_boundary);
}

void TopNHeap::Scan(TopNScanState &state, DataChunk &chunk, idx_t &pos) {
	if (pos >= state.scan_order.size()) {
		return;
	}
	SelectionVector sel(state.scan_order.data() + pos, state.scan_order.size() - pos);
	idx_t count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.scan_order.size() - pos);
	pos += STANDARD_VECTOR_SIZE;

	chunk.Reset();
	if (projections.empty()) {
		chunk.Slice(heap_data, sel, count);
		return;
	}
	D_ASSERT(projections.size() == chunk.ColumnCount());
	for (idx_t i = 0; i < projections.size(); ++i) {
		D_ASSERT(projections[i] < heap_data.ColumnCount());
		chunk.data[i].Slice(heap_data.data[projections[i]], sel, count);
	}
	chunk.SetCardinality(count);
}

template <SortKeyType SORT_KEY_TYPE>
class TopNKeyHeap final : public TopNHeap {
	using SORT_KEY = SortKey<SORT_KEY_TYPE>;
	static_assert(SORT_KEY::HAS_PAYLOAD, "Top-N keys carry their row as payload");

	struct HeapOrder {
		bool operator()(const SORT_KEY &lhs, const SORT_KEY &rhs) const {
			if constexpr (SORT_KEY::CONSTANT_SIZE) {
				if (lhs.part0 != rhs.part0) {
					return lhs.part0 < rhs.part0;
				}
			}
			return lhs < rhs;
		}
	};

public:
	TopNKeyHeap(ClientContext &context, const vector<LogicalType> &payload_types,
	            const vector<BoundOrderByNode> &orders, const vector<idx_t> &projections, idx_t limit, idx_t offset)
	    : TopNHeap(context, payload_types, orders, projections, limit, offset), arena_allocator(allocator),
	      heap(arena_allocator), sort_key_heap(allocator), next_contribution(MaxValue<idx_t>(heap_size / 16, 1)) {
		heap.reserve(InitialHeapAllocSize());
		boundary_selector = make_uniq<TopNBoundarySelector>(allocator, this->orders);
		if (SORT_KEY::CONSTANT_SIZE) {
			row_keys = make_unsafe_uniq_array_uninitialized<SORT_KEY>(STANDARD_VECTOR_SIZE);
			row_targets = make_unsafe_uniq_array_uninitialized<data_ptr_t>(STANDARD_VECTOR_SIZE);
		}
	}

	void Combine(TopNHeap &other_p) override;
	void Reduce() override;
	void Finalize() override;
	void InitializeScan(TopNScanState &state, bool exclude_offset) override;

	idx_t Count() const override {
		return heap.size();
	}

private:
	void AddRows(DataChunk &input, optional_ptr<TopNBoundaryValue> global_boundary) override;
	void PublishBoundary(TopNBoundaryValue &boundary);

	void AddSmallHeap(DataChunk &input);
	void AddLargeHeap(DataChunk &input);

	static idx_t GetRow(const SORT_KEY &entry) {
		return entry.payload.u.pad;
	}

	static void SetRow(SORT_KEY &entry, idx_t row) {
		entry.payload.u.pad = row;
	}

	void EncodeRows() {
		if constexpr (SORT_KEY::CONSTANT_SIZE) {
			const auto count = sort_chunk.size();
			for (idx_t r = 0; r < count; r++) {
				row_keys[r] = SORT_KEY();
				row_targets[r] = data_ptr_cast(&row_keys[r].part0);
			}
			CreateSortKeyHelpers::CreateSortKey(sort_chunk, modifiers, row_targets.get(), SORT_KEY::INLINE_LENGTH,
			                                    sort_key_state);
			for (idx_t r = 0; r < count; r++) {
				row_keys[r].ByteSwap();
			}
		} else {
			sort_keys.Reset();
			CreateSortKeyHelpers::CreateSortKey(sort_chunk, modifiers, sort_keys.data[0], sort_key_state);
		}
	}

	SORT_KEY RowKey(idx_t r) {
		if constexpr (SORT_KEY::CONSTANT_SIZE) {
			return row_keys[r];
		} else {
			SORT_KEY key;
			key.Construct(FlatVector::GetDataMutable<string_t>(sort_keys.data[0])[r]);
			return key;
		}
	}

	static void CopyKey(SORT_KEY &entry, StringHeap &target) {
		if constexpr (!SORT_KEY::CONSTANT_SIZE) {
			if (entry.IsInlined()) {
				return;
			}
			const auto size = entry.GetHeapSize();
			auto copy = target.GetAllocator().Allocate(size);
			memcpy(copy, entry.GetData(), size);
			entry.RelocateHeapPointer(entry.GetData(), copy);
		}
	}

	string_t KeyBytes(const SORT_KEY &entry) {
		idx_t size = SORT_KEY::INLINE_LENGTH;
		if constexpr (!SORT_KEY::CONSTANT_SIZE) {
			if (!entry.IsInlined()) {
				return string_t(const_char_ptr_cast(entry.GetData()), UnsafeNumericCast<uint32_t>(entry.GetHeapSize()));
			}
			memcpy(key_bytes + SORT_KEY::INLINE_LENGTH, entry.GetSuffixData(), sizeof(uint64_t));
			size = SORT_KEY::INLINE_CAPACITY;
		}
		for (idx_t i = 0; i < SORT_KEY::PARTS; i++) {
			Store<uint64_t>(BSwapIfLE((&entry.part0)[i]), key_bytes + i * sizeof(uint64_t));
		}
		return string_t(const_char_ptr_cast(key_bytes), UnsafeNumericCast<uint32_t>(size));
	}

	inline bool EntryShouldBeAdded(const SORT_KEY &sort_key) {
		if (heap_size == 0) {
			// the heap has no capacity (LIMIT 0) - no entry can ever be added
			return false;
		}
		if (heap.size() < heap_size) {
			// heap is not full yet - the entry can be added
			return true;
		}
		if (sort_key < heap.front()) {
			// sort key is smaller than current max value
			return true;
		}
		// heap is full and there is no room for the entry
		return false;
	}

	inline void AddEntryToHeap(const SORT_KEY &entry) {
		D_ASSERT(heap_size > 0);
		if (heap.size() >= heap_size) {
			D_ASSERT(!heap.empty());
			std::pop_heap(heap.begin(), heap.end(), HeapOrder());
			heap.pop_back();
		}
		heap.push_back(entry);
		std::push_heap(heap.begin(), heap.end(), HeapOrder());
	}

private:
	ArenaAllocator arena_allocator;
	unsafe_arena_vector<SORT_KEY> heap;
	StringHeap sort_key_heap;
	unsafe_unique_array<SORT_KEY> row_keys;
	unsafe_unique_array<data_ptr_t> row_targets;
	data_t key_bytes[SORT_KEY::PARTS * sizeof(uint64_t) + sizeof(uint64_t)];
	//! This heap's slot among the shared boundary's producers, and the size at which it next reports there
	idx_t producer = DConstants::INVALID_INDEX;
	idx_t next_contribution;
};

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::AddRows(DataChunk &input, optional_ptr<TopNBoundaryValue> global_boundary) {
	static constexpr idx_t SMALL_HEAP_THRESHOLD = 100;

	if (global_boundary) {
		// if we have a global boundary value check which rows pass before doing anything
		if (!CheckBoundaryValues(sort_chunk, input, *global_boundary)) {
			// nothing in this chunk can be in the final result
			return;
		}
	}

	// construct the sort key from the sort chunk
	EncodeRows();
	if (heap_size <= SMALL_HEAP_THRESHOLD) {
		AddSmallHeap(input);
	} else {
		AddLargeHeap(input);
	}

	// if we modified the heap we might be able to update the global boundary
	if (global_boundary) {
		PublishBoundary(*global_boundary);
	}
}

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::PublishBoundary(TopNBoundaryValue &boundary) {
	if (heap.empty()) {
		return;
	}
	if (heap.size() >= heap_size) {
		boundary.UpdateValue(KeyBytes(heap.front()));
	} else if (heap_size > 8 * STANDARD_VECTOR_SIZE && heap.size() >= next_contribution) {
		if (producer == DConstants::INVALID_INDEX) {
			producer = boundary.NewProducer();
		}
		static constexpr idx_t QUANTILES = 8;
		vector<TopNBoundaryValue::Quantile> quantiles;
		quantiles.reserve(QUANTILES);
		D_ASSERT(heap.size() >= QUANTILES);
		auto rest = heap.begin();
		for (idx_t q = 1; q <= QUANTILES; q++) {
			const auto rows = (heap.size() * q + QUANTILES - 1) / QUANTILES;
			const auto nth = heap.begin() + NumericCast<int64_t>(rows - 1);
			duckdb_pdqsort::nth_element_branchless(rest, nth, heap.end());
			const auto bytes = KeyBytes(*nth);
			quantiles.push_back({string(bytes.GetData(), bytes.GetSize()), rows});
			rest = nth + 1;
		}
		std::make_heap(heap.begin(), heap.end(), HeapOrder());
		boundary.Contribute(producer, std::move(quantiles), heap_size);
		next_contribution = heap.size() * 2;
	}
}

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::AddSmallHeap(DataChunk &input) {
	// insert the sort keys into the priority queue
	constexpr idx_t BASE_INDEX = NumericLimits<uint32_t>::Maximum();

	bool any_added = false;
	const auto row_count = input.size();
	for (idx_t r = 0; r < row_count; r++) {
		auto entry = RowKey(r);
		if (!EntryShouldBeAdded(entry)) {
			continue;
		}
		// replace the previous top entry with the new entry
		SetRow(entry, BASE_INDEX + r);
		AddEntryToHeap(entry);
		any_added = true;
	}
	if (!any_added) {
		// early-out: no matches
		return;
	}

	// for all matching entries we need to copy over the corresponding payload values
	idx_t match_count = 0;
	const auto base_index = heap_data.size();
	for (auto &entry : heap) {
		if (GetRow(entry) < BASE_INDEX) {
			continue;
		}
		// this entry was added in this chunk
		CopyKey(entry, sort_key_heap);
		// to finalize the addition of this entry we need to move over the payload data
		matching_sel.set_index(match_count, GetRow(entry) - BASE_INDEX);
		SetRow(entry, base_index + match_count);
		match_count++;
	}

	// copy over the input rows to the payload chunk
	heap_data.Append(input, matching_sel, match_count, VectorAppendMode::ALLOW_RESIZE);
}

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::AddLargeHeap(DataChunk &input) {
	idx_t base_index = heap_data.size();
	idx_t match_count = 0;
	const auto row_count = input.size();
	for (idx_t r = 0; r < row_count; r++) {
		auto entry = RowKey(r);
		if (!EntryShouldBeAdded(entry)) {
			continue;
		}
		// replace the previous top entry with the new entry
		CopyKey(entry, sort_key_heap);
		SetRow(entry, base_index + match_count);
		AddEntryToHeap(entry);
		matching_sel.set_index(match_count++, r);
	}
	if (match_count == 0) {
		// early-out: no matches
		return;
	}

	// copy over the input rows to the payload chunk
	heap_data.Append(input, matching_sel, match_count, VectorAppendMode::ALLOW_RESIZE);
}

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::Combine(TopNHeap &other_p) {
	auto &other = other_p.Cast<TopNKeyHeap>();
	// "other" is sorted at this point
	idx_t match_count = 0;
	// merge the heap of other into this
	for (idx_t i = 0; i < other.heap.size(); i++) {
		// heap is full - check the latest entry
		auto new_entry = other.heap[i];
		if (!EntryShouldBeAdded(new_entry)) {
			break; // We can break out of the loop here since we sorted the heap
		}
		// add this entry
		CopyKey(new_entry, sort_key_heap);
		matching_sel.set_index(match_count, GetRow(new_entry));
		SetRow(new_entry, heap_data.size() + match_count);
		AddEntryToHeap(new_entry);

		match_count++;
		if (match_count >= STANDARD_VECTOR_SIZE) {
			// flush
			heap_data.Append(other.heap_data, matching_sel, match_count, VectorAppendMode::ALLOW_RESIZE);
			match_count = 0;
		}
	}
	if (match_count > 0) {
		// flush
		heap_data.Append(other.heap_data, matching_sel, match_count, VectorAppendMode::ALLOW_RESIZE);
		match_count = 0;
	}
	Reduce();
}

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::Finalize() {
	duckdb_pdqsort::pdqsort_branchless(heap.begin(), heap.end());
}

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::Reduce() {
	if (heap_data.size() < ReduceThreshold()) {
		// only reduce when we pass the reduce threshold
		return;
	}
	// we have too many values in the heap - reduce them
	StringHeap new_sort_heap(allocator);
	DataChunk new_heap_data;
	new_heap_data.Initialize(allocator, payload_types, heap.size());

	SelectionVector new_payload_sel(heap.size());
	for (idx_t i = 0; i < heap.size(); i++) {
		auto &entry = heap[i];
		// move the sort key to the new sort heap
		CopyKey(entry, new_sort_heap);
		// move this heap entry to position X in the payload chunk
		new_payload_sel.set_index(i, GetRow(entry));
		SetRow(entry, i);
	}

	// Copy the survivors so the old payload's string heaps can be released.
	heap_data.Copy(new_heap_data, new_payload_sel, heap.size());

	sort_key_heap.Destroy();
	sort_key_heap.Move(new_sort_heap);
	heap_data.Move(new_heap_data);
}

template <SortKeyType SORT_KEY_TYPE>
void TopNKeyHeap<SORT_KEY_TYPE>::InitializeScan(TopNScanState &state, bool exclude_offset) {
	// we sorted the heap in Finalize(), so we can sequentially here
	// we do this because sorting the heap is much more efficient than popping one by one
	state.scan_order.resize(heap.size());
	for (idx_t i = 0; i < heap.size(); i++) {
		state.scan_order[i] = UnsafeNumericCast<sel_t>(GetRow(heap[i]));
	}

	state.pos = exclude_offset ? offset : 0;
}

class TopNOneHeap final : public TopNHeap {
public:
	TopNOneHeap(ClientContext &context, const vector<LogicalType> &payload_types,
	            const vector<BoundOrderByNode> &orders, const vector<idx_t> &projections, idx_t limit, idx_t offset,
	            unique_ptr<TopOneFunc> topone_p)
	    : TopNHeap(context, payload_types, orders, projections, limit, offset), topone(std::move(topone_p)),
	      topone_state(topone->state_size()) {
	}

	void Combine(TopNHeap &other_p) override;
	void Reduce() override {
	}
	void Finalize() override {
	}
	void InitializeScan(TopNScanState &state, bool exclude_offset) override;

	idx_t Count() const override {
		return heap_data.size();
	}

private:
	void AddRows(DataChunk &input, optional_ptr<TopNBoundaryValue> global_boundary) override;

private:
	unique_ptr<TopOneFunc> topone;
	vector<data_t> topone_state;
};

void TopNOneHeap::AddRows(DataChunk &input, optional_ptr<TopNBoundaryValue> global_boundary) {
	const auto count = input.size();
	const auto best = topone->update(topone_state.data(), sort_chunk.data[0], count);
	if (!best.IsValid()) {
		return;
	}

	// copy over the input row to the payload chunk
	idx_t match_count = 0;
	matching_sel.set_index(match_count++, best.GetIndex());
	heap_data.Reset();
	heap_data.Append(input, matching_sel, match_count, VectorAppendMode::ALLOW_RESIZE);

	// the new best row tightens the dynamic filter
	if (global_boundary && global_boundary->HasDynamicFilter()) {
		sort_chunk.Slice(matching_sel, match_count);
		sort_keys.Reset();
		auto &sort_keys_vec = sort_keys.data[0];
		CreateSortKeyHelpers::CreateSortKey(sort_chunk, modifiers, sort_keys_vec, sort_key_state);
		global_boundary->UpdateValue(FlatVector::GetData<string_t>(sort_keys_vec)[0]);
	}
}

void TopNOneHeap::Combine(TopNHeap &other_p) {
	auto &other = other_p.Cast<TopNOneHeap>();
	if (topone->combine(other.topone_state.data(), topone_state.data())) {
		idx_t match_count = 0;
		matching_sel.set_index(match_count++, 0);
		heap_data.Reset();
		heap_data.Append(other.heap_data, matching_sel, match_count, VectorAppendMode::ALLOW_RESIZE);
	}
}

void TopNOneHeap::InitializeScan(TopNScanState &state, bool exclude_offset) {
	//	For TopOne there is at most one entry.
	state.scan_order.assign(heap_data.size(), 0);
	state.pos = exclude_offset ? offset : 0;
}

unique_ptr<TopNHeap> TopNHeap::Create(ClientContext &context, const vector<LogicalType> &payload_types,
                                      const vector<BoundOrderByNode> &orders, const vector<idx_t> &projections,
                                      idx_t limit, idx_t offset) {
	//	Can we use a fast aggregate?
	if (auto topone = TopOneFactory(orders, limit, offset)) {
		return make_uniq<TopNOneHeap>(context, payload_types, orders, projections, limit, offset, std::move(topone));
	}
	const auto sort_key_type = TupleDataLayout::GetSortKeyType(orders, LogicalType::BLOB, true);
	switch (sort_key_type) {
#define DUCKDB_SORT_KEY_CASE(SORT_KEY_TYPE)                                                                            \
	case SortKeyType::SORT_KEY_TYPE:                                                                                   \
		return make_uniq<TopNKeyHeap<SortKeyType::SORT_KEY_TYPE>>(context, payload_types, orders, projections, limit,  \
		                                                          offset);
		DUCKDB_FOR_EACH_PAYLOAD_SORT_KEY_TYPE(DUCKDB_SORT_KEY_CASE)
#undef DUCKDB_SORT_KEY_CASE
	default:
		throw NotImplementedException("Top-N heap for %s", EnumUtil::ToString(sort_key_type));
	}
}

} // namespace duckdb
