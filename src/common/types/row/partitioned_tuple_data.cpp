#include "duckdb/common/types/row/partitioned_tuple_data.hpp"
#include "duckdb/main/client_context.hpp"

#include "duckdb/common/radix_partitioning.hpp"
#include "duckdb/common/types/row/tuple_data_iterator.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <absl/cleanup/cleanup.h>

namespace duckdb {

PartitionedTupleData::PartitionedTupleData(PartitionedTupleDataType type_p, BufferManager &buffer_manager_p,
                                           shared_ptr<TupleDataLayout> &layout_ptr_p, MemoryTag tag_p,
                                           QueryContext context_p)
    : type(type_p), buffer_manager(buffer_manager_p), context(context_p),
      stl_allocator(make_shared_ptr<ArenaAllocator>(buffer_manager.GetBufferAllocator())), layout_ptr(layout_ptr_p),
      layout(*layout_ptr), tag(tag_p), count(0), data_size(0) {
}

PartitionedTupleData::PartitionedTupleData(PartitionedTupleData &other)
    : PartitionedTupleData(other.type, other.buffer_manager, other.layout_ptr, other.tag, other.context) {
}

PartitionedTupleData::~PartitionedTupleData() {
}

shared_ptr<TupleDataLayout> PartitionedTupleData::GetLayoutPtr() const {
	return layout_ptr;
}

const TupleDataLayout &PartitionedTupleData::GetLayout() const {
	return *layout_ptr;
}

PartitionedTupleDataType PartitionedTupleData::GetType() const {
	return type;
}

void PartitionedTupleData::InitializeAppendState(PartitionedTupleDataAppendState &state,
                                                 TupleDataPinProperties properties) const {
	InitializeAppendStateInternal(state, properties);
}

void PartitionedTupleData::ResetAppendState(PartitionedTupleDataAppendState &state,
                                            TupleDataPinProperties properties) const {
	// Default: fall back to full re-initialization (subclasses can override with a faster path)
	InitializeAppendState(state, properties);
}

void PartitionedTupleData::Append(PartitionedTupleDataAppendState &state, DataChunk &input,
                                  const SelectionVector &append_sel, const idx_t append_count) {
	TupleDataCollection::ToUnifiedFormat(state.chunk_state, input);
	AppendUnified(state, input, append_sel, append_count);
}

void PartitionedTupleData::FlushAppendState(PartitionedTupleDataAppendState &state) {
	for (idx_t partition_index = 0; partition_index < partitions.size(); partition_index++) {
		FinishAppend(state, partition_index);
	}
	state.advanced_partitions.clear();
	Verify();
}

void PartitionedTupleData::FinishAppend(PartitionedTupleDataAppendState &state, const idx_t partition_index) {
	auto &cursor = state.cursors[partition_index];
	data_size += cursor.UncommittedBytes();
	count += partitions[partition_index]->FinishAppend(state.partition_pin_states[partition_index], cursor);
}

void PartitionedTupleData::CommitCursors(PartitionedTupleDataAppendState &state) {
	D_ASSERT(state.cursors.size() == partitions.size());
	for (idx_t partition_index = 0; partition_index < partitions.size(); partition_index++) {
		auto &cursor = state.cursors[partition_index];
		data_size += cursor.UncommittedBytes();
		count += partitions[partition_index]->CommitCursor(cursor);
	}
	Verify();
}

void PartitionedTupleData::AdvanceCursor(PartitionedTupleDataAppendState &state, const idx_t partition_index,
                                         const idx_t heap_size) {
	auto &cursor = state.cursors[partition_index];
	auto &pin_state = state.partition_pin_states[partition_index];
	data_size += cursor.UncommittedBytes();
	count += partitions[partition_index]->AdvanceCursor(pin_state, cursor, heap_size);
	if (pin_state.properties == TupleDataPinProperties::UNPIN_AFTER_DONE) {
		state.advanced_partitions.push_back(partition_index);
	}
}

void PartitionedTupleData::ReleaseLeftBlocks(PartitionedTupleDataAppendState &state) {
	for (const auto partition_index : state.advanced_partitions) {
		partitions[partition_index]->ReleaseLeftBlocks(state.partition_pin_states[partition_index]);
	}
	state.advanced_partitions.clear();
}

void PartitionedTupleData::Combine(PartitionedTupleData &other) {
	if (other.Count() == 0) {
		return;
	}

	// Now combine the state's partitions into this
	lock_guard<mutex> guard(lock);
	if (partitions.empty()) {
		// This is the first merge, we just copy them over
		partitions = std::move(other.partitions);
	} else {
		D_ASSERT(partitions.size() == other.partitions.size());
		// Combine the append state's partitions into this PartitionedTupleData
		for (idx_t i = 0; i < other.partitions.size(); i++) {
			partitions[i]->Combine(*other.partitions[i]);
		}
	}
	this->count += other.count;
	this->data_size += other.data_size;
	other.count = 0;
	other.data_size = 0;
	Verify();
}

void PartitionedTupleData::Reset() {
	for (auto &partition : partitions) {
		partition->Reset();
	}
	this->count = 0;
	this->data_size = 0;
	Verify();
}

void PartitionedTupleData::Repartition(ClientContext &context, PartitionedTupleData &new_partitioned_data,
                                       optional_ptr<PartitionedTupleDataRepartitionKeyTracker> key_tracker) {
	D_ASSERT(layout.GetTypes() == new_partitioned_data.layout.GetTypes());

	if (partitions.size() == new_partitioned_data.partitions.size()) {
		new_partitioned_data.Combine(*this);
		return;
	}

	// Repartitioning only ever goes to more partitions - fewer would underflow the partition math and index
	// out of bounds, so throw instead of corrupting memory.
	if (partitions.size() > new_partitioned_data.partitions.size()) {
		throw InternalException("PartitionedTupleData::Repartition into fewer partitions (%llu -> %llu)",
		                        partitions.size(), new_partitioned_data.partitions.size());
	}

	PartitionedTupleDataAppendState append_state;
	new_partitioned_data.InitializeAppendState(append_state);
	absl::Cleanup keep_moved = [&] {
		try {
			new_partitioned_data.FlushAppendState(append_state);
		} catch (const OutOfMemoryException &) {
		} catch (const IOException &) {
		}
	};

	for (idx_t partition_idx = 0; partition_idx < partitions.size(); partition_idx++) {
		auto &partition = *partitions[partition_idx];

		if (partition.Count() > 0) {
			TupleDataChunkIterator iterator(partition, TupleDataPinProperties::DESTROY_AFTER_DONE, true);
			auto &chunk_state = iterator.GetChunkState();
			bool tracked_chunk_moved = false;
			absl::Cleanup drop_moved = [&] {
				partition.RemoveFirstChunks(iterator.GetCurrentChunkIndex() + (tracked_chunk_moved ? 1 : 0));
				count = 0;
				data_size = 0;
				for (auto &remaining : partitions) {
					count += remaining->Count();
					data_size += remaining->data_size;
				}
			};
			do {
				// Check for interrupts with each chunk
				context.InterruptCheck();
				const auto count = iterator.GetCurrentChunkCount();
				new_partitioned_data.Append(append_state, chunk_state, count, partitions.size());
				if (key_tracker) {
					tracked_chunk_moved = true;
					key_tracker->RepartitionChunk(partition, chunk_state, append_state, count);
					tracked_chunk_moved = false;
				}
			} while (iterator.Next());
			std::move(drop_moved).Cancel();

			RepartitionFinalizeStates(*this, new_partitioned_data, append_state, partition_idx);
		}
		partitions[partition_idx]->Reset();
	}
	std::move(keep_moved).Cancel();
	new_partitioned_data.FlushAppendState(append_state);

	count = 0;
	data_size = 0;

	Verify();
}

void PartitionedTupleData::Unpin() {
	for (auto &partition : partitions) {
		partition->Unpin();
	}
}

unsafe_vector<unique_ptr<TupleDataCollection>> &PartitionedTupleData::GetPartitions() {
	return partitions;
}

unique_ptr<TupleDataCollection> PartitionedTupleData::GetUnpartitioned() {
	auto data_collection = std::move(partitions[0]);
	partitions[0] = make_uniq<TupleDataCollection>(buffer_manager, layout_ptr, tag, nullptr, context);

	for (idx_t i = 1; i < partitions.size(); i++) {
		data_collection->Combine(*partitions[i]);
	}
	count = 0;
	data_size = 0;

	data_collection->Verify();
	Verify();

	return data_collection;
}

idx_t PartitionedTupleData::Count() const {
	return count;
}

idx_t PartitionedTupleData::SizeInBytes() const {
	return data_size + stl_allocator->AllocationSize();
}

idx_t PartitionedTupleData::PartitionCount() const {
	return partitions.size();
}

void PartitionedTupleData::GetSizesAndCounts(vector<idx_t> &partition_sizes, vector<idx_t> &partition_counts) const {
	D_ASSERT(partition_sizes.size() == PartitionCount());
	D_ASSERT(partition_sizes.size() == partition_counts.size());
	for (idx_t i = 0; i < PartitionCount(); i++) {
		auto &partition = *partitions[i];
		partition_sizes[i] += partition.SizeInBytes();
		partition_counts[i] += partition.Count();
	}
}

void PartitionedTupleData::Verify() const {
#ifdef D_ASSERT_IS_ENABLED
	DUCKDB_DEBUG_VERIFY_GUARD();
	idx_t total_count = 0;
	idx_t total_size = 0;
	for (auto &partition : partitions) {
		partition->Verify();
		total_count += partition->Count();
		total_size += partition->data_size;
	}
	D_ASSERT(total_count == this->count);
	D_ASSERT(total_size == this->data_size);
#endif
}

// LCOV_EXCL_START
string PartitionedTupleData::ToString() {
	string result =
	    StringUtil::Format("PartitionedTupleData - [%llu Partitions, %llu Rows]\n", partitions.size(), Count());
	for (idx_t partition_idx = 0; partition_idx < partitions.size(); partition_idx++) {
		result += StringUtil::Format("Partition %llu: ", partition_idx) + partitions[partition_idx]->ToString();
	}
	return result;
}

void PartitionedTupleData::Print() {
	Printer::Print(ToString());
}
// LCOV_EXCL_STOP

} // namespace duckdb
