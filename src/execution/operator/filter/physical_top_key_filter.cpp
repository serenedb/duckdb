#include "duckdb/execution/operator/filter/physical_top_key_filter.hpp"

#include "duckdb/common/sorting/sort_key.hpp"
#include "duckdb/common/sorting/topn_heap.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/execution/chunk_hasher.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/temporary_memory_manager.hpp"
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
bool KeepSmallest(KEY *keys, idx_t &count, idx_t limit) {
	const auto equal = [](const KEY &l, const KEY &r) {
		return !(l < r);
	};
	while (count >= limit) {
		const auto end = keys + limit;
		duckdb_pdqsort::nth_element_branchless(keys, end - 1, keys + count);
		duckdb_pdqsort::pdqsort_branchless(keys, end);
		const auto distinct_end = std::unique(keys, end, equal);
		if (distinct_end == end) {
			count = limit;
			return true;
		}
		count = NumericCast<idx_t>(std::move(end, keys + count, distinct_end) - keys);
	}
	duckdb_pdqsort::pdqsort_branchless(keys, keys + count);
	count = NumericCast<idx_t>(std::unique(keys, keys + count, equal) - keys);
	return false;
}

class TopKeyMemory {
public:
	static constexpr idx_t MINIMUM_RESERVATION_PER_SET =
	    STANDARD_VECTOR_SIZE * sizeof(SortKey<SortKeyType::NO_PAYLOAD_FIXED_32>);

public:
	TopKeyMemory(ClientContext &context_p, idx_t sets)
	    : context(context_p), allocator(BufferManager::GetBufferManager(context_p).GetBufferAllocator()),
	      state(TemporaryMemoryManager::Get(context_p.GetContext()).Register(context_p.GetContext())) {
		state->SetMinimumReservation(sets * MINIMUM_RESERVATION_PER_SET);
		state->SetZero();
	}

	Allocator &GetAllocator() {
		return allocator;
	}

	bool Reserve(idx_t size) {
		const annotated_lock_guard<annotated_mutex> guard(lock);
		const auto required = used.load(std::memory_order_relaxed) + size;
		if (required > state->GetReservation()) {
			state->SetRemainingSizeAndUpdateReservation(context.GetContext(), 2 * required);
			if (required > state->GetReservation()) {
				return false;
			}
		}
		used.store(required, std::memory_order_relaxed);
		return true;
	}

	void Release(idx_t size) {
		const annotated_lock_guard<annotated_mutex> guard(lock);
		ReleaseLocked(size);
	}

	bool ReleaseIfShrunk(idx_t size) {
		if (used.load(std::memory_order_relaxed) <= state->GetReservation()) {
			return false;
		}
		const annotated_lock_guard<annotated_mutex> guard(lock);
		if (used.load(std::memory_order_relaxed) <= state->GetReservation()) {
			return false;
		}
		ReleaseLocked(size);
		return true;
	}

private:
	void ReleaseLocked(idx_t size) DUCKDB_REQUIRES(lock) {
		const auto remaining = used.load(std::memory_order_relaxed) - size;
		used.store(remaining, std::memory_order_relaxed);
		if (remaining == 0) {
			state->SetZero();
		}
	}

	ClientContext &context;
	Allocator &allocator;
	const unique_ptr<TemporaryMemoryState> state;
	annotated_mutex lock;
	atomic<idx_t> used {0};
};

class TopKeys {
public:
	virtual ~TopKeys() {
		Release(reserved);
	}

	bool Add(DataChunk &chunk, const vector<OrderModifiers> &modifiers) {
		if (stopped) {
			return false;
		}
		if (reserved > 0 && memory->ReleaseIfShrunk(reserved)) {
			reserved = 0;
			Stop();
			return false;
		}
		return AddKeys(chunk, modifiers);
	}

	virtual string_t LimitKey() = 0;

	bool Full() const {
		return full;
	}

	bool Stopped() const {
		return stopped;
	}

protected:
	TopKeys(idx_t limit_p, shared_ptr<TopKeyMemory> memory_p)
	    : memory(std::move(memory_p)), limit(limit_p), next_compaction(MinValue<idx_t>(limit_p, STANDARD_VECTOR_SIZE)) {
	}

	virtual bool AddKeys(DataChunk &chunk, const vector<OrderModifiers> &modifiers) = 0;
	virtual void Clear() = 0;

	idx_t NextCompaction(idx_t size) const {
		return 2 * MaxValue<idx_t>(size, MinValue<idx_t>(limit, STANDARD_VECTOR_SIZE));
	}

	AllocatedData Allocate(idx_t size) {
		if (!memory->Reserve(size)) {
			Stop();
			return AllocatedData();
		}
		reserved += size;
		return memory->GetAllocator().Allocate(size);
	}

	void Free(AllocatedData &data) {
		const auto size = data.GetSize();
		data.Reset();
		Release(size);
	}

	const shared_ptr<TopKeyMemory> memory;
	const idx_t limit;
	bool full = false;
	idx_t next_compaction;

private:
	void Stop() {
		Clear();
		Release(reserved);
		stopped = true;
	}

	void Release(idx_t size) {
		if (size == 0) {
			return;
		}
		reserved -= size;
		memory->Release(size);
	}

	idx_t reserved = 0;
	bool stopped = false;
};

template <class SORT_KEY>
class FixedTopKeys final : public TopKeys {
public:
	FixedTopKeys(idx_t limit, idx_t width_p, shared_ptr<TopKeyMemory> memory_p)
	    : TopKeys(limit, std::move(memory_p)), width(width_p),
	      encoded(make_unsafe_uniq_array_uninitialized<SORT_KEY>(STANDARD_VECTOR_SIZE)),
	      targets(make_unsafe_uniq_array_uninitialized<data_ptr_t>(STANDARD_VECTOR_SIZE)) {
	}

	string_t LimitKey() override {
		for (idx_t i = 0; i < SORT_KEY::PARTS; i++) {
			Store<uint64_t>(BSwapIfLE((&limit_key.part0)[i]), limit_bytes + i * sizeof(uint64_t));
		}
		return string_t(const_char_ptr_cast(limit_bytes), UnsafeNumericCast<uint32_t>(width));
	}

protected:
	bool AddKeys(DataChunk &chunk, const vector<OrderModifiers> &modifiers) override {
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
			if (size == capacity && !Grow()) {
				return changed;
			}
			Keys()[size++] = encoded[i];
			if (size >= next_compaction) {
				changed = Compact() || changed;
			}
		}
		return changed;
	}

	void Clear() override {
		keys.Reset();
		size = 0;
		capacity = 0;
	}

private:
	SORT_KEY *Keys() {
		return reinterpret_cast<SORT_KEY *>(keys.get());
	}

	bool Grow() {
		auto grown = Allocate(next_compaction * sizeof(SORT_KEY));
		if (!grown.IsSet()) {
			return false;
		}
		if (size > 0) {
			memcpy(grown.get(), keys.get(), size * sizeof(SORT_KEY));
		}
		Free(keys);
		keys = std::move(grown);
		capacity = next_compaction;
		return true;
	}

	bool Compact() {
		const auto kept_limit = KeepSmallest(Keys(), size, limit);
		next_compaction = NextCompaction(size);
		if (!kept_limit) {
			return false;
		}
		const auto changed = !full || Keys()[size - 1] < limit_key;
		full = true;
		limit_key = Keys()[size - 1];
		return changed;
	}

	const idx_t width;
	unsafe_unique_array<SORT_KEY> encoded;
	unsafe_unique_array<data_ptr_t> targets;
	CreateSortKeyState state;
	AllocatedData keys;
	idx_t size = 0;
	idx_t capacity = 0;
	SORT_KEY limit_key;
	data_t limit_bytes[SORT_KEY::INLINE_LENGTH];
};

class StringTopKeys final : public TopKeys {
public:
	StringTopKeys(idx_t limit, shared_ptr<TopKeyMemory> memory_p) : TopKeys(limit, std::move(memory_p)) {
		encoded.Initialize(memory->GetAllocator(), {LogicalType::BLOB});
	}

	string_t LimitKey() override {
		return limit_key;
	}

protected:
	bool AddKeys(DataChunk &chunk, const vector<OrderModifiers> &modifiers) override {
		encoded.Reset();
		CreateSortKeyHelpers::CreateSortKey(chunk, modifiers, encoded.data[0], state);
		const auto sort_keys = FlatVector::GetData<string_t>(encoded.data[0]);
		bool changed = false;
		for (idx_t i = 0; i < chunk.size(); i++) {
			auto key = sort_keys[i];
			if (full && !(key < limit_key)) {
				continue;
			}
			if (size == capacity && !GrowKeys()) {
				return changed;
			}
			if (!key.IsInlined()) {
				if (heap_size + key.GetSize() > heap.GetSize() && !GrowHeap(key.GetSize())) {
					return changed;
				}
				const auto target = heap.get() + heap_size;
				memcpy(target, key.GetData(), key.GetSize());
				key.SetPointer(char_ptr_cast(target));
				heap_size += key.GetSize();
			}
			Keys()[size++] = key;
			if (size >= next_compaction) {
				changed = Compact() || changed;
			}
		}
		return changed;
	}

	void Clear() override {
		keys.Reset();
		heap.Reset();
		size = 0;
		capacity = 0;
		heap_size = 0;
	}

private:
	string_t *Keys() {
		return reinterpret_cast<string_t *>(keys.get());
	}

	bool GrowKeys() {
		auto grown = Allocate(next_compaction * sizeof(string_t));
		if (!grown.IsSet()) {
			return false;
		}
		if (size > 0) {
			memcpy(grown.get(), keys.get(), size * sizeof(string_t));
		}
		Free(keys);
		keys = std::move(grown);
		capacity = next_compaction;
		return true;
	}

	bool GrowHeap(idx_t key_size) {
		auto grown =
		    Allocate(MaxValue(heap_size + key_size, MaxValue<idx_t>(2 * heap.GetSize(), STANDARD_VECTOR_SIZE)));
		if (!grown.IsSet()) {
			return false;
		}
		if (heap_size > 0) {
			memcpy(grown.get(), heap.get(), heap_size);
		}
		const auto stored = Keys();
		for (idx_t i = 0; i < size; i++) {
			if (!stored[i].IsInlined()) {
				const auto offset = data_ptr_cast(stored[i].GetPointer()) - heap.get();
				stored[i].SetPointer(char_ptr_cast(grown.get() + offset));
			}
		}
		Free(heap);
		heap = std::move(grown);
		return true;
	}

	bool Compact() {
		const auto stored = Keys();
		const auto kept_limit = KeepSmallest(stored, size, limit);
		next_compaction = NextCompaction(size);
		const auto changed = kept_limit && (!full || stored[size - 1] < limit_key);
		if (kept_limit) {
			full = true;
			limit_data = stored[size - 1].GetString();
			limit_key = string_t(limit_data);
		}
		const auto end = stored + size;
		const auto in_heap = std::partition(stored, end, [](const string_t &key) { return key.IsInlined(); });
		std::sort(in_heap, end, [](const string_t &l, const string_t &r) { return l.GetPointer() < r.GetPointer(); });
		heap_size = 0;
		for (auto key = in_heap; key != end; key++) {
			const auto target = heap.get() + heap_size;
			memmove(target, key->GetPointer(), key->GetSize());
			key->SetPointer(char_ptr_cast(target));
			heap_size += key->GetSize();
		}
		return changed;
	}

	DataChunk encoded;
	CreateSortKeyState state;
	AllocatedData keys;
	idx_t size = 0;
	idx_t capacity = 0;
	AllocatedData heap;
	idx_t heap_size = 0;
	string limit_data;
	string_t limit_key;
};

unique_ptr<TopKeys> CreateTopKeys(const vector<LogicalType> &types, idx_t limit, shared_ptr<TopKeyMemory> memory) {
	idx_t width = 0;
	for (auto &type : types) {
		const auto physical = type.InternalType();
		if (!TypeIsConstantSize(physical)) {
			return make_uniq<StringTopKeys>(limit, std::move(memory));
		}
		width += 1 + GetTypeIdSize(physical);
	}
	if (width <= 8) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_8>>>(limit, width, std::move(memory));
	}
	if (width <= 16) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_16>>>(limit, width, std::move(memory));
	}
	if (width <= 24) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_24>>>(limit, width, std::move(memory));
	}
	if (width <= 32) {
		return make_uniq<FixedTopKeys<SortKey<SortKeyType::NO_PAYLOAD_FIXED_32>>>(limit, width, std::move(memory));
	}
	return make_uniq<StringTopKeys>(limit, std::move(memory));
}

} // namespace

//===--------------------------------------------------------------------===//
// Global State
//===--------------------------------------------------------------------===//
class TopKeyFilterGlobalState : public GlobalOperatorState {
public:
	explicit TopKeyFilterGlobalState(ClientContext &context)
	    : memory(make_shared_ptr<TopKeyMemory>(context, TaskScheduler::QueryThreads(context))) {
	}

	const shared_ptr<TopKeyMemory> memory;
};

class TopKeyCheckGlobalState : public GlobalOperatorState {
public:
	explicit TopKeyCheckGlobalState(string bound_p) : bound(std::move(bound_p)) {
	}

	const string bound;
};

struct AdmittedKeys {
	AdmittedKeys(shared_ptr<GroupedAggregateHashTable> keys_p, string bound_p)
	    : keys(std::move(keys_p)), bound(std::move(bound_p)) {
	}

	const shared_ptr<GroupedAggregateHashTable> keys;
	const string bound;
};

class TopKeyAdmitGlobalState : public GlobalOperatorState {
public:
	TopKeyAdmitGlobalState(ClientContext &context_p, const PhysicalTopKeyFilter &op)
	    : context(context_p), allocator(BufferManager::GetBufferManager(context_p).GetBufferAllocator()),
	      key_types(KeyTypes(op.orders)),
	      admitted(make_shared_ptr<GroupedAggregateHashTable>(context_p, allocator, key_types)) {
		for (auto &order : op.orders) {
			modifiers.emplace_back(order.type, order.null_order);
		}
		if (op.mode == TopKeyFilterMode::ORDERED_ADMIT) {
			smallest = CreateTopKeys(key_types, op.limit, make_shared_ptr<TopKeyMemory>(context_p, 1));
		}
	}

	ClientContext &context;
	Allocator &allocator;
	const vector<LogicalType> key_types;
	vector<OrderModifiers> modifiers;
	annotated_mutex lock;
	shared_ptr<GroupedAggregateHashTable> admitted DUCKDB_GUARDED_BY(lock);
	unique_ptr<TopKeys> smallest DUCKDB_GUARDED_BY(lock);
	string limit_key DUCKDB_GUARDED_BY(lock);
	bool closed DUCKDB_GUARDED_BY(lock) = false;
	shared_ptr<AdmittedKeys> frozen DUCKDB_GUARDED_BY(lock);
	idx_t frozen_count DUCKDB_GUARDED_BY(lock) = 0;
	atomic<bool> pass_through {false};

public:
	template <class FUNC>
	void ScanAdmitted(FUNC &&func) DUCKDB_REQUIRES(lock) {
		AggregateHTScanState scan;
		admitted->InitializeScan(scan);
		DataChunk keys;
		keys.Initialize(allocator, key_types);
		while (admitted->ScanGroups(scan, keys)) {
			if (keys.size() > 0) {
				func(keys);
			}
		}
	}

	void Close(const PhysicalTopKeyFilter &op) DUCKDB_REQUIRES(lock) {
		closed = true;
		if (op.boundary) {
			const OrderModifiers modifier(op.orders[0].type, op.orders[0].null_order);
			string max_key;
			ScanAdmitted([&](DataChunk &keys) {
				Vector sort_keys(LogicalType::BLOB);
				CreateSortKeyHelpers::CreateSortKey(keys.data[0], keys.size(), modifier, sort_keys);
				const auto data = FlatVector::GetData<string_t>(sort_keys);
				for (idx_t i = 0; i < keys.size(); i++) {
					if (max_key.empty() || string_t(max_key) < data[i]) {
						max_key = data[i].GetString();
					}
				}
			});
			op.boundary->UpdateValue(string_t(max_key));
		}
		Freeze();
	}

	void Freeze() DUCKDB_REQUIRES(lock) {
		frozen_count = admitted->Count();
		if (!smallest) {
			frozen = make_shared_ptr<AdmittedKeys>(admitted, string());
			return;
		}
		auto copy = make_shared_ptr<GroupedAggregateHashTable>(context, allocator, key_types);
		Vector addresses(LogicalType::POINTER);
		ScanAdmitted([&](DataChunk &keys) { copy->FindOrCreateGroups(keys, addresses); });
		frozen = make_shared_ptr<AdmittedKeys>(std::move(copy), limit_key);
	}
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
	static constexpr idx_t MAX_CACHED_KEYS = 10000;
	static constexpr idx_t PASS_THROUGH_ROWS_PER_KEY = 256;

public:
	TopKeyAdmitState(ExecutionContext &context, const PhysicalTopKeyFilter &op)
	    : executor(context.client),
	      cache(context.client, BufferManager::GetBufferManager(context.client).GetBufferAllocator(),
	            KeyTypes(op.orders)),
	      selector(BufferManager::GetBufferManager(context.client).GetBufferAllocator(), op.orders),
	      pass_through_rows(MaxValue(TopKeyFilterState::INEFFECTIVE_CHECK_ROWS,
	                                 PASS_THROUGH_ROWS_PER_KEY * MinValue(op.limit, MAX_CACHED_KEYS))),
	      passes(make_unsafe_uniq_array_uninitialized<bool>(STANDARD_VECTOR_SIZE)), found(STANDARD_VECTOR_SIZE),
	      missing_sel(STANDARD_VECTOR_SIZE), undecided_sel(STANDARD_VECTOR_SIZE), lock_sel(STANDARD_VECTOR_SIZE),
	      new_sel(STANDARD_VECTOR_SIZE), admit_sel(STANDARD_VECTOR_SIZE), pass_sel(STANDARD_VECTOR_SIZE),
	      addresses(LogicalType::POINTER) {
		auto &allocator = BufferManager::GetBufferManager(context.client).GetBufferAllocator();
		const auto key_types = KeyTypes(op.orders);
		for (auto &order : op.orders) {
			executor.AddExpression(*order.expression);
		}
		key_chunk.Initialize(allocator, key_types);
		batch.InitializeEmpty(key_types);
		frozen_bound.Initialize(allocator, key_types);
		limit_values.Initialize(allocator, key_types);
	}

	ExpressionExecutor executor;
	DataChunk key_chunk;
	GroupedAggregateHashTable cache;
	AggregateHTLookupState cache_lookup;
	AggregateHTLookupState admitted_lookup;
	unique_ptr<AggregateHTLookupState> frozen_lookup;
	TopNBoundarySelector selector;
	shared_ptr<AdmittedKeys> frozen;
	DataChunk frozen_bound;
	string decoded_limit_key;
	DataChunk limit_values;
	idx_t pass_through_rows;
	idx_t rows_seen = 0;
	unsafe_unique_array<bool> passes;
	SelectionVector found;
	SelectionVector missing_sel;
	SelectionVector undecided_sel;
	SelectionVector lock_sel;
	SelectionVector new_sel;
	SelectionVector admit_sel;
	SelectionVector pass_sel;
	DataChunk batch;
	Vector addresses;

public:
	void Finalize(const PhysicalOperator &op, ExecutionContext &context) override {
		context.thread.profiler.Flush(op);
	}

	DataChunk &Slice(const SelectionVector &sel, idx_t count) {
		batch.Reset();
		batch.Slice(key_chunk, sel, count);
		return batch;
	}

	idx_t Probe(const GroupedAggregateHashTable &table, AggregateHTLookupState &lookup,
	            optional_ptr<const SelectionVector> sel, idx_t count, SelectionVector &missing) {
		idx_t found_count = 0;
		if (count > 0 && table.Count() > 0) {
			found_count = table.LookupGroups(sel ? Slice(*sel, count) : key_chunk, lookup, found);
		}
		idx_t missing_count = 0;
		for (idx_t i = 0, next = 0; i < count; i++) {
			const auto row = sel ? sel->get_index(i) : i;
			if (next < found_count && found.get_index(next) == i) {
				next++;
				passes[row] = true;
			} else {
				missing.set_index(missing_count++, row);
			}
		}
		return missing_count;
	}

	void AdmitFirst(TopKeyAdmitGlobalState &gstate, const PhysicalTopKeyFilter &op, idx_t new_count)
	    DUCKDB_REQUIRES(gstate.lock) {
		auto &admitted = *gstate.admitted;
		idx_t offset = 0;
		while (offset < new_count && admitted.Count() < op.limit) {
			const auto batch_count = MinValue(op.limit - admitted.Count(), new_count - offset);
			admitted.FindOrCreateGroups(Slice(SelectionVector(new_sel.data() + offset, batch_count), batch_count),
			                            addresses);
			offset += batch_count;
		}
		for (idx_t i = 0; i < offset; i++) {
			passes[new_sel.get_index(i)] = true;
		}
		if (offset > 0 && offset < new_count) {
			const SelectionVector rest(new_sel.data() + offset, new_count - offset);
			Probe(admitted, admitted_lookup, &rest, new_count - offset, missing_sel);
		}
		if (admitted.Count() >= op.limit && !gstate.closed) {
			gstate.Close(op);
		}
	}

	void AdmitSmallest(TopKeyAdmitGlobalState &gstate, const PhysicalTopKeyFilter &op, idx_t new_count)
	    DUCKDB_REQUIRES(gstate.lock) {
		if (gstate.smallest->Add(Slice(new_sel, new_count), gstate.modifiers)) {
			gstate.limit_key = gstate.smallest->LimitKey().GetString();
		}
		idx_t admit_count = new_count;
		optional_ptr<const SelectionVector> admit = &new_sel;
		if (!gstate.limit_key.empty()) {
			if (decoded_limit_key != gstate.limit_key) {
				selector.Decode(gstate.limit_key, limit_values);
				decoded_limit_key = gstate.limit_key;
			}
			admit_count = selector.Select(key_chunk, limit_values, &new_sel, new_count, TopNBoundaryTies::INCLUDE,
			                              TopNBoundaryRowOrder::ANY, admit_sel);
			admit = &admit_sel;
		}
		if (admit_count > 0) {
			gstate.admitted->FindOrCreateGroups(Slice(*admit, admit_count), addresses);
			for (idx_t i = 0; i < admit_count; i++) {
				passes[admit->get_index(i)] = true;
			}
		}
		if (admit_count < new_count && !gstate.closed) {
			gstate.Close(op);
		} else if (gstate.closed && gstate.admitted->Count() >= 2 * gstate.frozen_count) {
			gstate.Freeze();
		}
	}

	bool Decide(TopKeyAdmitGlobalState &gstate, const PhysicalTopKeyFilter &op, idx_t lock_count) {
		bool refreshed = false;
		{
			const annotated_lock_guard<annotated_mutex> guard(gstate.lock);
			if (gstate.pass_through.load(std::memory_order_relaxed)) {
				return true;
			}
			const auto new_count = Probe(*gstate.admitted, admitted_lookup, &lock_sel, lock_count, new_sel);
			if (new_count > 0) {
				if (gstate.smallest) {
					AdmitSmallest(gstate, op, new_count);
				} else {
					AdmitFirst(gstate, op, new_count);
				}
			}
			if (rows_seen >= pass_through_rows) {
				pass_through_rows = NumericLimits<idx_t>::Maximum();
				if (!gstate.closed) {
					gstate.pass_through.store(true, std::memory_order_relaxed);
					return true;
				}
			}
			if (gstate.frozen != frozen) {
				frozen = gstate.frozen;
				frozen_lookup = make_uniq<AggregateHTLookupState>();
				refreshed = true;
			}
		}
		if (refreshed && frozen && !frozen->bound.empty()) {
			selector.Decode(frozen->bound, frozen_bound);
		}
		if (lock_count > 0 && (!frozen || !frozen->bound.empty()) && cache.Count() < MAX_CACHED_KEYS) {
			idx_t cached = 0;
			for (idx_t i = 0; i < lock_count; i++) {
				const auto row = lock_sel.get_index(i);
				undecided_sel.set_index(cached, row);
				cached += passes[row];
			}
			if (cached > 0) {
				cache.FindOrCreateGroups(Slice(undecided_sel, cached), addresses);
			}
		}
		return false;
	}

	void Execute(DataChunk &input, DataChunk &chunk, TopKeyAdmitGlobalState &gstate, const PhysicalTopKeyFilter &op) {
		if (gstate.pass_through.load(std::memory_order_relaxed)) {
			chunk.Reference(input);
			return;
		}
		key_chunk.Reset();
		executor.Execute(input, key_chunk);
		const auto count = input.size();
		if (frozen && frozen->bound.empty()) {
			Output(input, chunk, found, frozen->keys->LookupGroups(key_chunk, *frozen_lookup, found));
			return;
		}
		rows_seen += count;
		std::fill_n(passes.get(), count, false);
		idx_t lock_count;
		if (frozen) {
			const auto missing_count = Probe(*frozen->keys, *frozen_lookup, nullptr, count, missing_sel);
			const auto undecided_count = missing_count == 0 ? idx_t(0)
			                                                : selector.Select(key_chunk, frozen_bound, &missing_sel,
			                                                                  missing_count, TopNBoundaryTies::INCLUDE,
			                                                                  TopNBoundaryRowOrder::ANY, undecided_sel);
			lock_count = Probe(cache, cache_lookup, &undecided_sel, undecided_count, lock_sel);
		} else {
			lock_count = Probe(cache, cache_lookup, nullptr, count, lock_sel);
		}
		if ((lock_count > 0 || rows_seen >= pass_through_rows) && Decide(gstate, op, lock_count)) {
			chunk.Reference(input);
			return;
		}
		idx_t pass_count = 0;
		for (idx_t row = 0; row < count; row++) {
			pass_sel.set_index(pass_count, row);
			pass_count += passes[row];
		}
		Output(input, chunk, pass_sel, pass_count);
	}

	static void Output(DataChunk &input, DataChunk &chunk, const SelectionVector &sel, idx_t pass_count) {
		if (pass_count == input.size()) {
			chunk.Reference(input);
		} else if (pass_count > 0) {
			chunk.Slice(input, sel, pass_count);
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
	case TopKeyFilterMode::ORDERED_ADMIT:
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
	if (mode == TopKeyFilterMode::ADMIT || mode == TopKeyFilterMode::ORDERED_ADMIT) {
		return make_uniq<TopKeyAdmitGlobalState>(context, *this);
	}
	return make_uniq<TopKeyFilterGlobalState>(context);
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
	if (mode == TopKeyFilterMode::ADMIT || mode == TopKeyFilterMode::ORDERED_ADMIT) {
		state_p.Cast<TopKeyAdmitState>().Execute(input, chunk, gstate.Cast<TopKeyAdmitGlobalState>(), *this);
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
	if (!warming_up && !state.keys) {
		state.keys = CreateTopKeys(KeyTypes(orders), limit, gstate.Cast<TopKeyFilterGlobalState>().memory);
	}
	const auto offer = !warming_up && !state.keys->Stopped();
	if (!offer && !has_boundary) {
		// no bound to filter with and no key to offer: the rows pass as they are (contract: extra rows may pass)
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
	// warming up or whose set has stopped only filters with the published bound.
	if (offer) {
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
	} else if (mode == TopKeyFilterMode::ORDERED_ADMIT) {
		result["Mode"] = "Ordered Admit";
	}
	if (dynamic_filter) {
		result["Dynamic Filter"] = "true";
	}
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb
