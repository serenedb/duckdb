#include "duckdb/execution/operator/filter/physical_top_key_filter.hpp"

#include "duckdb/common/sorting/sort_key.hpp"
#include "duckdb/common/sorting/topn_heap.hpp"
#include "duckdb/common/types/string_heap.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/execution/chunk_hasher.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "pdqsort.h"

namespace duckdb {

PhysicalTopKeyFilter::PhysicalTopKeyFilter(PhysicalPlan &physical_plan, vector<LogicalType> types,
                                           vector<BoundOrderByNode> orders_p, idx_t limit, TopKeyFilterMode mode,
                                           shared_ptr<DynamicFilterData> dynamic_filter_p, idx_t estimated_cardinality)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::TOP_KEY_FILTER, std::move(types), estimated_cardinality),
      orders(std::move(orders_p)), limit(limit), mode(mode), dynamic_filter(std::move(dynamic_filter_p)) {
	D_ASSERT(!orders.empty());
	if (mode == TopKeyFilterMode::BOUND || dynamic_filter) {
		boundary = make_shared_ptr<TopNBoundaryValue>(orders[0], dynamic_filter);
	}
}

PhysicalTopKeyFilter::~PhysicalTopKeyFilter() {
}

namespace {

vector<LogicalType> KeyTypes(const vector<BoundOrderByNode> &orders) {
	vector<LogicalType> result;
	for (auto &order : orders) {
		result.push_back(order.expression->GetReturnType());
	}
	return result;
}

template <class KEY>
bool KeepSmallest(vector<KEY> &keys, idx_t limit) {
	const auto equal = [](const KEY &l, const KEY &r) {
		return !(l < r);
	};
	while (keys.size() >= limit) {
		const auto end = keys.begin() + NumericCast<int64_t>(limit);
		std::nth_element(keys.begin(), end - 1, keys.end());
		duckdb_pdqsort::pdqsort_branchless(keys.begin(), end);
		const auto distinct_end = std::unique(keys.begin(), end, equal);
		if (distinct_end == end) {
			keys.resize(limit);
			return true;
		}
		keys.erase(distinct_end, end);
	}
	duckdb_pdqsort::pdqsort_branchless(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end(), equal), keys.end());
	return false;
}

class TopKeys {
public:
	virtual ~TopKeys() = default;

	virtual bool Add(DataChunk &chunk, const vector<OrderModifiers> &modifiers) = 0;
	virtual string_t LimitKey() = 0;

	bool Full() const {
		return full;
	}

protected:
	explicit TopKeys(idx_t limit_p) : limit(limit_p), next_compaction(MinValue<idx_t>(limit_p, STANDARD_VECTOR_SIZE)) {
	}

	idx_t NextCompaction(idx_t size) const {
		return 2 * MaxValue<idx_t>(size, MinValue<idx_t>(limit, STANDARD_VECTOR_SIZE));
	}

	const idx_t limit;
	bool full = false;
	idx_t next_compaction;
};

template <class SORT_KEY>
class FixedTopKeys final : public TopKeys {
public:
	FixedTopKeys(idx_t limit, idx_t width_p)
	    : TopKeys(limit), width(width_p), encoded(make_unsafe_uniq_array_uninitialized<SORT_KEY>(STANDARD_VECTOR_SIZE)),
	      targets(make_unsafe_uniq_array_uninitialized<data_ptr_t>(STANDARD_VECTOR_SIZE)) {
	}

	bool Add(DataChunk &chunk, const vector<OrderModifiers> &modifiers) override {
		const auto count = chunk.size();
		for (idx_t i = 0; i < count; i++) {
			encoded[i] = SORT_KEY();
			targets[i] = data_ptr_cast(&encoded[i].part0);
		}
		CreateSortKeyHelpers::CreateSortKey(chunk, modifiers, targets.get(), SORT_KEY::INLINE_LENGTH, state);
		bool changed = false;
		for (idx_t i = 0; i < count; i++) {
			encoded[i].ByteSwap();
			if (full && !(encoded[i] < limit_key)) {
				continue;
			}
			keys.push_back(encoded[i]);
			if (keys.size() >= next_compaction) {
				changed = Compact() || changed;
			}
		}
		return changed;
	}

	string_t LimitKey() override {
		for (idx_t i = 0; i < SORT_KEY::PARTS; i++) {
			Store<uint64_t>(BSwapIfLE((&limit_key.part0)[i]), limit_bytes + i * sizeof(uint64_t));
		}
		return string_t(const_char_ptr_cast(limit_bytes), UnsafeNumericCast<uint32_t>(width));
	}

private:
	bool Compact() {
		const auto kept_limit = KeepSmallest(keys, limit);
		next_compaction = NextCompaction(keys.size());
		if (!kept_limit) {
			return false;
		}
		const auto changed = !full || keys.back() < limit_key;
		full = true;
		limit_key = keys.back();
		return changed;
	}

	const idx_t width;
	unsafe_unique_array<SORT_KEY> encoded;
	unsafe_unique_array<data_ptr_t> targets;
	CreateSortKeyState state;
	vector<SORT_KEY> keys;
	SORT_KEY limit_key;
	data_t limit_bytes[SORT_KEY::INLINE_LENGTH];
};

class StringTopKeys final : public TopKeys {
public:
	StringTopKeys(idx_t limit, Allocator &allocator_p) : TopKeys(limit), allocator(allocator_p), heap(allocator_p) {
		encoded.Initialize(allocator, {LogicalType::BLOB});
	}

	bool Add(DataChunk &chunk, const vector<OrderModifiers> &modifiers) override {
		encoded.Reset();
		CreateSortKeyHelpers::CreateSortKey(chunk, modifiers, encoded.data[0], state);
		const auto sort_keys = FlatVector::GetData<string_t>(encoded.data[0]);
		bool changed = false;
		for (idx_t i = 0; i < chunk.size(); i++) {
			if (full && !(sort_keys[i] < limit_key)) {
				continue;
			}
			keys.push_back(heap.AddBlob(sort_keys[i]));
			if (keys.size() >= next_compaction) {
				changed = Compact() || changed;
			}
		}
		return changed;
	}

	string_t LimitKey() override {
		return limit_key;
	}

private:
	bool Compact() {
		const auto kept_limit = KeepSmallest(keys, limit);
		next_compaction = NextCompaction(keys.size());
		const auto changed = kept_limit && (!full || keys.back() < limit_key);
		StringHeap kept(allocator);
		for (auto &key : keys) {
			key = kept.AddBlob(key);
		}
		heap.Destroy();
		heap.Move(kept);
		if (kept_limit) {
			full = true;
			limit_key = keys.back();
		}
		return changed;
	}

	Allocator &allocator;
	DataChunk encoded;
	CreateSortKeyState state;
	StringHeap heap;
	vector<string_t> keys;
	string_t limit_key;
};

unique_ptr<TopKeys> CreateTopKeys(Allocator &allocator, const vector<LogicalType> &types, idx_t limit) {
	idx_t width = 0;
	for (auto &type : types) {
		const auto physical = type.InternalType();
		if (!TypeIsConstantSize(physical)) {
			return make_uniq<StringTopKeys>(limit, allocator);
		}
		width += 1 + GetTypeIdSize(physical);
	}
	if (width <= 8) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_8>>>(limit, width);
	}
	if (width <= 16) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_16>>>(limit, width);
	}
	if (width <= 24) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_24>>>(limit, width);
	}
	if (width <= 32) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_32>>>(limit, width);
	}
	return make_uniq<StringTopKeys>(limit, allocator);
}

} // namespace

//===--------------------------------------------------------------------===//
// Global State
//===--------------------------------------------------------------------===//
class TopKeyCheckGlobalState : public GlobalOperatorState {
public:
	explicit TopKeyCheckGlobalState(string bound_p) : bound(std::move(bound_p)) {
	}

	const string bound;
};

class TopKeyAdmitGlobalState : public GlobalOperatorState {
public:
	TopKeyAdmitGlobalState(ClientContext &context, const vector<LogicalType> &key_types)
	    : admitted(make_uniq<GroupedAggregateHashTable>(
	          context, BufferManager::GetBufferManager(context).GetBufferAllocator(), key_types)) {
	}

	annotated_mutex lock;
	unique_ptr<GroupedAggregateHashTable> admitted DUCKDB_GUARDED_BY(lock);
	string bound DUCKDB_GUARDED_BY(lock);
	atomic<const GroupedAggregateHashTable *> full {nullptr};
};

//===--------------------------------------------------------------------===//
// Local State
//===--------------------------------------------------------------------===//
class TopKeyFilterState : public OperatorState {
public:
	//! The number of key hashes that the cache of offered keys remembers
	static constexpr idx_t SEEN_HASH_SLOTS = 4096;
	//! After this many chunks without a change of the local set, a chunk is only offered to it when the number of
	//! idle chunks has doubled. Skipping an offer delays the bound, it never makes the filter drop a row that it has
	//! to keep.
	static constexpr idx_t IDLE_WARMUP_CHUNKS = 16;
	//! A thread offers keys to its set only after it has seen this many rows per key of the limit, counting at most
	//! WARMUP_KEYS keys: filling the set costs a sort key and an insert per distinct key, which a thread that sees few
	//! rows never earns back
	static constexpr idx_t WARMUP_ROWS_PER_KEY = 256;
	static constexpr idx_t WARMUP_KEYS = 10000;
	//! A thread that still passes more than one in INEFFECTIVE_PASS_FRACTION of this many rows stops filtering: the
	//! limit covers too many of the keys for the filter to pay off
	static constexpr idx_t INEFFECTIVE_CHECK_ROWS = idx_t(100) * STANDARD_VECTOR_SIZE;
	static constexpr idx_t INEFFECTIVE_PASS_FRACTION = 8;

public:
	TopKeyFilterState(ExecutionContext &context, const PhysicalTopKeyFilter &op)
	    : executor(context.client),
	      selector(BufferManager::GetBufferManager(context.client).GetBufferAllocator(), op.orders),
	      warmup_rows(WARMUP_ROWS_PER_KEY * MinValue(op.limit, WARMUP_KEYS)), seen(SEEN_HASH_SLOTS, 0),
	      hashes(LogicalType::HASH), pass_sel(STANDARD_VECTOR_SIZE), candidate_sel(STANDARD_VECTOR_SIZE),
	      new_sel(STANDARD_VECTOR_SIZE) {
		auto &allocator = BufferManager::GetBufferManager(context.client).GetBufferAllocator();
		const auto key_types = KeyTypes(op.orders);
		for (auto &order : op.orders) {
			executor.AddExpression(*order.expression);
			modifiers.emplace_back(order.type, order.null_order);
		}
		hasher = make_uniq<ChunkHasher>(context.client, key_types);
		keys = CreateTopKeys(allocator, key_types, op.limit);
		key_chunk.Initialize(allocator, key_types);
		local_max_values.Initialize(allocator, key_types);
		candidates.Initialize(allocator, key_types, vector<bool>(key_types.size(), false));
	}

	ExpressionExecutor executor;
	vector<OrderModifiers> modifiers;
	//! The keys of the current input chunk
	DataChunk key_chunk;
	//! The global bound as this thread last saw it, and the selection of the rows up to a bound. A bound that is older
	//! than the global one sorts after it: it only lets more rows pass.
	TopNBoundarySelector selector;
	//! The smallest "limit" distinct sort keys that this thread has seen, and the largest of them as constant vectors
	unique_ptr<TopKeys> keys;
	DataChunk local_max_values;
	idx_t warmup_rows;
	//! The hashes of keys that were offered to the set: a hit skips the sort key (a collision only skips an offer)
	vector<hash_t> seen;
	unique_ptr<ChunkHasher> hasher;
	Vector hashes;
	DataChunk candidates;
	//! The number of chunks since the local set last changed
	idx_t idle_chunks = 0;
	//! The number of rows that this thread has seen
	idx_t rows_seen = 0;
	//! The number of rows that this thread has compared with the bound, and how many of them passed
	idx_t checked_rows = 0;
	idx_t passed_rows = 0;
	//! Whether this thread has stopped filtering
	bool pass_through = false;

	SelectionVector pass_sel;
	SelectionVector candidate_sel;
	SelectionVector new_sel;

public:
	void Finalize(const PhysicalOperator &op, ExecutionContext &context) override {
		context.thread.profiler.Flush(op);
	}

	//! Offers the rows that passed (sel, or the whole chunk) to the local set and publishes a changed bound
	void OfferKeys(optional_ptr<const SelectionVector> sel, idx_t count, TopNBoundaryValue &boundary) {
		if (count == 0) {
			return;
		}
		if (idle_chunks >= IDLE_WARMUP_CHUNKS && !IsPowerOfTwo(idle_chunks)) {
			idle_chunks++;
			return;
		}
		// the rows that can change the set: all of them while it is not full, or else those before its largest key
		auto candidate_count = count;
		auto candidates_sel = sel;
		if (keys->Full()) {
			// strictly before the largest key of the set: an equal key is in the set already
			candidate_count = selector.Select(key_chunk, local_max_values, sel, count, TopNBoundaryTies::EXCLUDE,
			                                  TopNBoundaryRowOrder::ANY, candidate_sel);
			candidates_sel = &candidate_sel;
		}
		if (candidate_count == 0) {
			idle_chunks++;
			return;
		}
		// skip the keys that have been offered before
		hasher->Hash(key_chunk, hashes);
		hashes.Flatten();
		auto hash_data = FlatVector::GetData<hash_t>(hashes);
		idx_t new_count = 0;
		for (idx_t i = 0; i < candidate_count; i++) {
			const auto row = candidates_sel ? candidates_sel->get_index(i) : i;
			const auto hash = hash_data[row];
			auto &slot = seen[hash & (SEEN_HASH_SLOTS - 1)];
			// an empty slot is 0, as is the hash of an integer 0: a zero hash is never remembered
			if (hash != 0 && slot == hash) {
				continue;
			}
			slot = hash;
			new_sel.set_index(new_count++, row);
		}
		if (new_count == 0) {
			idle_chunks++;
			return;
		}
		idle_chunks = 0;
		candidates.Reset();
		candidates.Slice(key_chunk, new_sel, new_count);
		if (!keys->Add(candidates, modifiers)) {
			return;
		}
		const auto local_max = keys->LimitKey();
		selector.Decode(local_max.GetString(), local_max_values);
		boundary.UpdateValue(local_max);
	}
};

class TopKeyCheckState : public OperatorState {
public:
	TopKeyCheckState(ExecutionContext &context, const PhysicalTopKeyFilter &op)
	    : executor(context.client),
	      selector(BufferManager::GetBufferManager(context.client).GetBufferAllocator(), op.orders),
	      pass_sel(STANDARD_VECTOR_SIZE) {
		auto &allocator = BufferManager::GetBufferManager(context.client).GetBufferAllocator();
		const auto key_types = KeyTypes(op.orders);
		for (auto &order : op.orders) {
			executor.AddExpression(*order.expression);
		}
		key_chunk.Initialize(allocator, key_types);
		bound_values.Initialize(allocator, key_types);
	}

	ExpressionExecutor executor;
	DataChunk key_chunk;
	TopNBoundarySelector selector;
	DataChunk bound_values;
	string decoded;
	SelectionVector pass_sel;

public:
	void Finalize(const PhysicalOperator &op, ExecutionContext &context) override {
		context.thread.profiler.Flush(op);
	}

	void Execute(DataChunk &input, DataChunk &chunk, const string &bound) {
		if (bound.empty()) {
			chunk.Reference(input);
			return;
		}
		if (decoded != bound) {
			selector.Decode(bound, bound_values);
			decoded = bound;
		}
		key_chunk.Reset();
		executor.Execute(input, key_chunk);
		const auto count = input.size();
		const auto pass_count = selector.Select(key_chunk, bound_values, nullptr, count, TopNBoundaryTies::INCLUDE,
		                                        TopNBoundaryRowOrder::INPUT_ORDER, pass_sel);
		if (pass_count == count) {
			chunk.Reference(input);
		} else if (pass_count > 0) {
			chunk.Slice(input, pass_sel, pass_count);
		}
	}
};

class TopKeyAdmitState : public OperatorState {
public:
	TopKeyAdmitState(ExecutionContext &context, const PhysicalTopKeyFilter &op)
	    : executor(context.client),
	      cache(context.client, BufferManager::GetBufferManager(context.client).GetBufferAllocator(),
	            KeyTypes(op.orders)),
	      modifier(op.orders[0].type, op.orders[0].null_order), found(STANDARD_VECTOR_SIZE),
	      missing_sel(STANDARD_VECTOR_SIZE), addresses(LogicalType::POINTER) {
		auto &allocator = BufferManager::GetBufferManager(context.client).GetBufferAllocator();
		const auto key_types = KeyTypes(op.orders);
		for (auto &order : op.orders) {
			executor.AddExpression(*order.expression);
		}
		key_chunk.Initialize(allocator, key_types);
		batch.InitializeEmpty(key_types);
		sort_keys.Initialize(allocator, {LogicalType::BLOB});
	}

	ExpressionExecutor executor;
	DataChunk key_chunk;
	GroupedAggregateHashTable cache;
	AggregateHTLookupState cache_lookup;
	AggregateHTLookupState full_lookup;
	OrderModifiers modifier;
	DataChunk sort_keys;
	SelectionVector found;
	SelectionVector missing_sel;
	DataChunk batch;
	Vector addresses;

public:
	void Finalize(const PhysicalOperator &op, ExecutionContext &context) override {
		context.thread.profiler.Flush(op);
	}

	idx_t Admit(TopKeyAdmitGlobalState &gstate, idx_t limit, optional_ptr<TopNBoundaryValue> boundary) {
		const auto count = key_chunk.size();
		const auto found_count = cache.LookupGroups(key_chunk, cache_lookup, found);
		if (found_count == count) {
			return count;
		}
		idx_t missing_count = 0;
		for (idx_t row = 0, next = 0; row < count; row++) {
			if (next < found_count && found.get_index(next) == row) {
				next++;
			} else {
				missing_sel.set_index(missing_count++, row);
			}
		}
		const string_t *bound_keys = nullptr;
		if (boundary) {
			sort_keys.Reset();
			CreateSortKeyHelpers::CreateSortKey(key_chunk.data[0], count, modifier, sort_keys.data[0]);
			bound_keys = FlatVector::GetData<string_t>(sort_keys.data[0]);
		}
		const GroupedAggregateHashTable *full;
		{
			const annotated_lock_guard<annotated_mutex> guard(gstate.lock);
			auto &admitted = *gstate.admitted;
			for (idx_t offset = 0; offset < missing_count && admitted.Count() < limit;) {
				const auto batch_count = MinValue(limit - admitted.Count(), missing_count - offset);
				batch.Reset();
				batch.Slice(key_chunk, SelectionVector(missing_sel.data() + offset, batch_count), batch_count);
				admitted.FindOrCreateGroups(batch, addresses);
				for (idx_t i = offset; bound_keys && i < offset + batch_count; i++) {
					const auto key = bound_keys[missing_sel.get_index(i)];
					if (gstate.bound.empty() || string_t(gstate.bound) < key) {
						gstate.bound = key.GetString();
					}
				}
				offset += batch_count;
			}
			if (admitted.Count() >= limit && !gstate.full.load(std::memory_order_relaxed)) {
				if (boundary) {
					boundary->UpdateValue(string_t(gstate.bound));
				}
				gstate.full.store(&admitted, std::memory_order_release);
			}
			full = gstate.full.load(std::memory_order_relaxed);
		}
		if (full) {
			return full->LookupGroups(key_chunk, full_lookup, found);
		}
		batch.Reset();
		batch.Slice(key_chunk, missing_sel, missing_count);
		cache.FindOrCreateGroups(batch, addresses);
		return count;
	}

	void Execute(DataChunk &input, DataChunk &chunk, TopKeyAdmitGlobalState &gstate, idx_t limit,
	             optional_ptr<TopNBoundaryValue> boundary) {
		key_chunk.Reset();
		executor.Execute(input, key_chunk);
		const auto count = input.size();
		const auto full = gstate.full.load(std::memory_order_acquire);
		const auto pass_count =
		    full ? full->LookupGroups(key_chunk, full_lookup, found) : Admit(gstate, limit, boundary);
		if (pass_count == count) {
			chunk.Reference(input);
		} else if (pass_count > 0) {
			chunk.Slice(input, found, pass_count);
		}
	}
};

void PhysicalTopKeyFilter::InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const {
	// every output column only references or slices the input
	chunk.Initialize(allocator, types, vector<bool>(types.size(), false));
}

unique_ptr<OperatorState> PhysicalTopKeyFilter::GetOperatorState(ExecutionContext &context) const {
	switch (mode) {
	case TopKeyFilterMode::CHECK:
		return make_uniq<TopKeyCheckState>(context, *this);
	case TopKeyFilterMode::ADMIT:
		return make_uniq<TopKeyAdmitState>(context, *this);
	default:
		return make_uniq<TopKeyFilterState>(context, *this);
	}
}

unique_ptr<GlobalOperatorState> PhysicalTopKeyFilter::GetGlobalOperatorState(ClientContext &context) const {
	if (mode == TopKeyFilterMode::CHECK) {
		return make_uniq<TopKeyCheckGlobalState>(boundary->GetBoundaryValue());
	}
	// a new bound for every execution
	if (dynamic_filter) {
		dynamic_filter->Reset();
	}
	if (boundary) {
		boundary->Reset();
	}
	if (mode == TopKeyFilterMode::ADMIT) {
		return make_uniq<TopKeyAdmitGlobalState>(context, KeyTypes(orders));
	}
	return make_uniq<GlobalOperatorState>();
}

OperatorResultType PhysicalTopKeyFilter::Execute(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                                 GlobalOperatorState &gstate, OperatorState &state_p) const {
	const auto count = input.size();
	if (count == 0) {
		return OperatorResultType::NEED_MORE_INPUT;
	}
	if (mode == TopKeyFilterMode::CHECK) {
		state_p.Cast<TopKeyCheckState>().Execute(input, chunk, gstate.Cast<TopKeyCheckGlobalState>().bound);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	if (mode == TopKeyFilterMode::ADMIT) {
		state_p.Cast<TopKeyAdmitState>().Execute(input, chunk, gstate.Cast<TopKeyAdmitGlobalState>(), limit,
		                                         boundary.get());
		return OperatorResultType::NEED_MORE_INPUT;
	}
	auto &state = state_p.Cast<TopKeyFilterState>();
	if (state.pass_through) {
		// contract: passing a row is always allowed
		chunk.Reference(input);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	state.rows_seen += count;
	const auto warming_up = state.rows_seen <= state.warmup_rows;
	const auto has_boundary = state.selector.Refresh(*boundary);
	if (warming_up && !has_boundary) {
		// no bound to filter with and no key to offer yet: the rows pass as they are (contract: extra rows may pass)
		chunk.Reference(input);
		return OperatorResultType::NEED_MORE_INPUT;
	}
	state.key_chunk.Reset();
	state.executor.Execute(input, state.key_chunk);

	// the rows up to the global bound, as far as this thread knows it
	idx_t pass_count = count;
	if (has_boundary) {
		// the rows of the bound key itself pass (it is the key of a group that can be returned), in the order of the
		// input (the aggregate may depend on it)
		pass_count =
		    state.selector.Select(state.key_chunk, state.selector.BoundaryValues(), nullptr, count,
		                          TopNBoundaryTies::INCLUDE, TopNBoundaryRowOrder::INPUT_ORDER, state.pass_sel);
		if (!dynamic_filter && !warming_up) {
			// without a dynamic filter in the scans this operator sees every row: if too many of them pass, the
			// filter costs more than the aggregate saves. Passing every row is always correct. Every compared chunk
			// counts, also one that is rejected as a whole (clustered input).
			state.checked_rows += count;
			state.passed_rows += pass_count;
			if (state.checked_rows >= TopKeyFilterState::INEFFECTIVE_CHECK_ROWS) {
				state.pass_through =
				    state.passed_rows > state.checked_rows / TopKeyFilterState::INEFFECTIVE_PASS_FRACTION;
				state.checked_rows = 0;
				state.passed_rows = 0;
			}
		}
		if (pass_count == 0) {
			return OperatorResultType::NEED_MORE_INPUT;
		}
	}
	const auto filtered = pass_count < count;
	// offer the rows that pass to the local set. A row after the bound cannot enter it, and a thread that is still
	// warming up only filters with the bound of the other threads.
	if (!warming_up) {
		state.OfferKeys(filtered ? &state.pass_sel : nullptr, pass_count, *boundary);
	}
	if (filtered) {
		chunk.Slice(input, state.pass_sel, pass_count);
	} else {
		chunk.Reference(input);
	}
	return OperatorResultType::NEED_MORE_INPUT;
}

InsertionOrderPreservingMap<string> PhysicalTopKeyFilter::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	string keys;
	for (idx_t i = 0; i < orders.size(); i++) {
		if (i > 0) {
			keys += "\n";
		}
		keys += orders[i].ToString();
	}
	result["Keys"] = keys;
	result["Limit"] = to_string(limit);
	if (mode == TopKeyFilterMode::CHECK) {
		result["Mode"] = "Check";
	} else if (mode == TopKeyFilterMode::ADMIT) {
		result["Mode"] = "Admit";
	}
	if (dynamic_filter) {
		result["Dynamic Filter"] = "true";
	}
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb
