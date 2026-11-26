//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/sorting/topn_heap.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/atomic.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/types/string_type.hpp"
#include "duckdb/common/types/vector_cache.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Heaps
//===--------------------------------------------------------------------===//
struct TopNScanState {
	TopNScanState() : pos(0), sel(STANDARD_VECTOR_SIZE) {
	}

	idx_t pos;
	vector<sel_t> scan_order;
	SelectionVector sel;
};

class TopNBoundaryValue {
public:
	TopNBoundaryValue(const BoundOrderByNode &order, shared_ptr<DynamicFilterData> dynamic_filter);

	idx_t Version() const {
		return version.load(std::memory_order_acquire);
	}
	bool TryGetBoundaryValue(string &result, idx_t &result_version) const;
	string GetBoundaryValue() const;
	void UpdateValue(string_t new_boundary);
	void Reset();

	struct Quantile {
		string key;
		idx_t rows;
	};
	void Contribute(idx_t producer, vector<Quantile> quantiles, idx_t limit);
	idx_t NewProducer() {
		return producers.fetch_add(1, std::memory_order_relaxed);
	}

	bool HasDynamicFilter() const {
		return dynamic_filter != nullptr;
	}

private:
	struct Point {
		const string *key;
		idx_t rows;
	};

	const shared_ptr<DynamicFilterData> dynamic_filter;
	const OrderModifiers boundary_modifiers;
	mutable annotated_mutex lock;
	string boundary_value DUCKDB_GUARDED_BY(lock);
	bool is_set DUCKDB_GUARDED_BY(lock) = false;
	vector<vector<Quantile>> reports DUCKDB_GUARDED_BY(lock);
	vector<Point> points DUCKDB_GUARDED_BY(lock);
	atomic<idx_t> producers {0};
	atomic<idx_t> version {0};
	Vector boundary_vector DUCKDB_GUARDED_BY(lock);
	Value dynamic_value DUCKDB_GUARDED_BY(lock);
};

//! What the selection does with the rows whose keys are equal to the boundary
enum class TopNBoundaryTies : uint8_t {
	//! Only the rows that sort strictly before the boundary are selected. For an operator that already holds the
	//! boundary row itself, such as the heap of the Top-N: an equal row cannot replace it.
	EXCLUDE,
	//! The rows that are equal to the boundary are selected as well. For an operator that has to pass every row of
	//! the boundary key on, such as the top-key filter below an aggregate.
	INCLUDE
};

//! The order of the rows in the selection
enum class TopNBoundaryRowOrder : uint8_t {
	//! The rows are selected key by key: the selection is not in the order of the input. For a consumer that does not
	//! depend on it, such as a heap.
	ANY,
	//! The selection is in the order of the input rows. For a streaming operator that forwards the rows.
	INPUT_ORDER
};

//! The thread-local side of a boundary: its copy of the shared boundary, and the selection of the rows of a chunk of
//! keys that sort before a boundary in the lexicographic order of the keys
class TopNBoundarySelector {
public:
	TopNBoundarySelector(Allocator &allocator, const vector<BoundOrderByNode> &orders);

	//! Refreshes the local copy of the shared boundary. Returns whether there is a boundary.
	bool Refresh(const TopNBoundaryValue &global_boundary);
	//! The local copy of the shared boundary as constant vectors (only valid if there is a boundary)
	DataChunk &BoundaryValues() {
		return boundary_values;
	}
	//! Decodes a boundary in sort-key format into constant vectors
	void Decode(const string &sort_key, DataChunk &target) const;

	//! Selects the rows of "keys" (those of sel, or all of them) that sort before "bound" - constant vectors, one per
	//! key - and writes their indexes to result. Returns their number.
	idx_t Select(DataChunk &keys, DataChunk &bound, optional_ptr<const SelectionVector> sel, idx_t count,
	             TopNBoundaryTies ties, TopNBoundaryRowOrder row_order, SelectionVector &result);

private:
	void Compare(const Vector &input, const Vector &bound, idx_t col, Vector &result, idx_t count);
	const int8_t *DictionaryOrders(const Vector &input, idx_t count);
	void GatherOrders(const int8_t *dictionary, const Vector &input, idx_t count);
	void Orders(const Vector &input, const Vector &bound, idx_t col, idx_t count, bool cached);

private:
	vector<OrderModifiers> modifiers;
	//! The shared boundary as this thread last saw it: in sort-key format and as constant vectors
	string boundary_val;
	idx_t version = 0;
	DataChunk boundary_values;
	DataChunk compare_chunk;
	VectorCache comparison_cache;
	Vector comparison;
	SelectionVector ties;
	//! Marks the selected rows to restore the order of the input (allocated on first use)
	unsafe_unique_array<bool> selected_rows;
	unique_ptr<Vector> dictionary_orders;
	idx_t dictionary_capacity = 0;
	string dictionary_id;
	idx_t dictionary_version = 0;
};

struct TopOneFunc {
	typedef idx_t (*topone_size_t)();
	typedef optional_idx (*topone_update_t)(data_ptr_t state_p, Vector &sort_key, const idx_t count);
	typedef bool (*topone_combine_t)(const_data_ptr_t source_p, data_ptr_t target_p);

	topone_size_t state_size;
	topone_update_t update;
	topone_combine_t combine;
};

class TopNHeap {
public:
	static bool CanOptimize(idx_t limit, idx_t cardinality);
	static unique_ptr<TopNHeap> Create(ClientContext &context, const vector<LogicalType> &payload_types,
	                                   const vector<BoundOrderByNode> &orders, const vector<idx_t> &projections,
	                                   idx_t limit, idx_t offset);

	TopNHeap(ClientContext &context, const vector<LogicalType> &payload_types, const vector<BoundOrderByNode> &orders,
	         const vector<idx_t> &projections, idx_t limit, idx_t offset);
	virtual ~TopNHeap() = default;

	Allocator &allocator;
	const vector<LogicalType> &payload_types;
	const vector<BoundOrderByNode> &orders;
	const vector<idx_t> projections;
	vector<OrderModifiers> modifiers;
	idx_t limit;
	idx_t offset;
	idx_t heap_size;
	ExpressionExecutor executor;
	DataChunk sort_chunk;
	DataChunk heap_data;
	DataChunk sort_keys;
	CreateSortKeyState sort_key_state;

	SelectionVector matching_sel;

	//! The local copy of the global boundary value and the selection of the rows before it (key heaps only)
	unique_ptr<TopNBoundarySelector> boundary_selector;
	SelectionVector final_sel;

public:
	void Sink(DataChunk &input, optional_ptr<TopNBoundaryValue> global_boundary = nullptr);
	virtual void Combine(TopNHeap &other) = 0;
	virtual void Reduce() = 0;
	virtual void Finalize() = 0;
	virtual idx_t Count() const = 0;

	virtual void InitializeScan(TopNScanState &state, bool exclude_offset) = 0;
	void Scan(TopNScanState &state, DataChunk &chunk, idx_t &pos);

	bool CheckBoundaryValues(DataChunk &sort_chunk, DataChunk &payload, const TopNBoundaryValue &global_boundary);

	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}

public:
	idx_t ReduceThreshold() const {
		return MaxValue<idx_t>(STANDARD_VECTOR_SIZE * 5ULL, 2ULL * heap_size);
	}

	idx_t InitialHeapAllocSize() const {
		return MinValue<idx_t>(STANDARD_VECTOR_SIZE * 100ULL, ReduceThreshold()) + STANDARD_VECTOR_SIZE;
	}

protected:
	virtual void AddRows(DataChunk &input, optional_ptr<TopNBoundaryValue> global_boundary) = 0;
};

} // namespace duckdb
