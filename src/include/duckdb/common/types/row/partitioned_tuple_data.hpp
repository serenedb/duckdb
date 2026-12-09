//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/types/row/partitioned_tuple_data.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types/row/tuple_data_allocator.hpp"
#include "duckdb/common/types/row/tuple_data_collection.hpp"

namespace duckdb {

//! Local state for parallel partitioning
struct PartitionedTupleDataAppendState {
public:
	unsafe_vector<TupleDataCursor> cursors;
	unsafe_vector<TupleDataPinState> partition_pin_states;
	unsafe_vector<idx_t> advanced_partitions;
	TupleDataChunkState chunk_state;

	//! Utility Vector for when repartitioning and copying rows straight from one collection to another
	unique_ptr<Vector> utility_vector;
};

enum class PartitionedTupleDataType : uint8_t {
	INVALID,
	//! Radix partitioning on a hash column
	RADIX
};

class PartitionedTupleDataRepartitionKeyTracker {
public:
	virtual ~PartitionedTupleDataRepartitionKeyTracker() = default;

	virtual void RepartitionChunk(TupleDataCollection &source_partition, TupleDataChunkState &source_chunk,
	                              PartitionedTupleDataAppendState &target_append, idx_t count) = 0;
};

//! PartitionedTupleData represents partitioned row data, which serves as an interface for different types of
//! partitioning, e.g., radix, hive
class PartitionedTupleData {
public:
	virtual ~PartitionedTupleData();

public:
	//! Get the layout of this PartitionedTupleData
	shared_ptr<TupleDataLayout> GetLayoutPtr() const;
	const TupleDataLayout &GetLayout() const;
	//! Get the partitioning type of this PartitionedTupleData
	PartitionedTupleDataType GetType() const;
	//! Initializes a local state for parallel partitioning that can be merged into this PartitionedTupleData
	void InitializeAppendState(PartitionedTupleDataAppendState &state,
	                           TupleDataPinProperties properties = TupleDataPinProperties::UNPIN_AFTER_DONE) const;
	//! Reuses an existing append state for a new iteration - faster than InitializeAppendState when the
	//! append state already has pre-allocated buffers (selection vectors, partition pin states, chunk state)
	virtual void ResetAppendState(PartitionedTupleDataAppendState &state,
	                              TupleDataPinProperties properties = TupleDataPinProperties::UNPIN_AFTER_DONE) const;
	//! Appends a DataChunk to this PartitionedTupleData
	void Append(PartitionedTupleDataAppendState &state, DataChunk &input,
	            const SelectionVector &append_sel = *FlatVector::IncrementalSelectionVector(),
	            const idx_t append_count = DConstants::INVALID_INDEX);
	//! Appends a DataChunk to this PartitionedTupleData
	//! - ToUnifiedFormat has already been called
	virtual void AppendUnified(PartitionedTupleDataAppendState &state, DataChunk &input,
	                           const SelectionVector &append_sel = *FlatVector::IncrementalSelectionVector(),
	                           const idx_t append_count = DConstants::INVALID_INDEX) = 0;
	//! Appends rows of one partition of a PartitionedTupleData with source_partition_count partitions
	virtual void Append(PartitionedTupleDataAppendState &state, TupleDataChunkState &input, const idx_t count,
	                    const idx_t source_partition_count) = 0;
	//! Flushes any remaining data in the append state into this PartitionedTupleData
	void FlushAppendState(PartitionedTupleDataAppendState &state);
	void CommitCursors(PartitionedTupleDataAppendState &state);
	void AdvanceCursor(PartitionedTupleDataAppendState &state, idx_t partition_index, idx_t heap_size);
	void FinishAppend(PartitionedTupleDataAppendState &state, idx_t partition_index);
	//! Combine another PartitionedTupleData into this PartitionedTupleData
	void Combine(PartitionedTupleData &other);
	//! Resets this PartitionedTupleData
	void Reset();
	//! Repartition this PartitionedTupleData into the new PartitionedTupleData
	void Repartition(ClientContext &context, PartitionedTupleData &new_partitioned_data,
	                 optional_ptr<PartitionedTupleDataRepartitionKeyTracker> key_tracker = nullptr);
	//! Unpins the data
	void Unpin();
	//! Get the partitions in this PartitionedTupleData
	unsafe_vector<unique_ptr<TupleDataCollection>> &GetPartitions();
	//! Get the data of this PartitionedTupleData as a single unpartitioned TupleDataCollection
	unique_ptr<TupleDataCollection> GetUnpartitioned();
	//! Get the count of this PartitionedTupleData
	idx_t Count() const;
	//! Get the size (in bytes) of this PartitionedTupleData
	idx_t SizeInBytes() const;
	//! Get the number of partitions of this PartitionedTupleData
	idx_t PartitionCount() const;
	//! Get the count and size of the largest partition
	void GetSizesAndCounts(vector<idx_t> &partition_sizes, vector<idx_t> &partition_counts) const;
	//! Converts this PartitionedTupleData to a string representation
	string ToString();
	//! Prints the string representation of this PartitionedTupleData
	void Print();

protected:
	//===--------------------------------------------------------------------===//
	// Partitioning type implementation interface
	//===--------------------------------------------------------------------===//
	//! Initialize a PartitionedTupleDataAppendState for this type of partitioning (optional)
	virtual void InitializeAppendStateInternal(PartitionedTupleDataAppendState &state,
	                                           TupleDataPinProperties properties) const {
	}

	//! Finalize states while repartitioning - useful for unpinning blocks that are no longer needed (optional)
	virtual void RepartitionFinalizeStates(PartitionedTupleData &old_partitioned_data,
	                                       PartitionedTupleData &new_partitioned_data,
	                                       PartitionedTupleDataAppendState &state, idx_t finished_partition_idx) const {
	}

protected:
	//! PartitionedTupleData can only be instantiated by derived classes
	PartitionedTupleData(PartitionedTupleDataType type, BufferManager &buffer_manager,
	                     shared_ptr<TupleDataLayout> &layout_ptr, MemoryTag tag, QueryContext context = QueryContext());
	PartitionedTupleData(PartitionedTupleData &other);

	void ReleaseLeftBlocks(PartitionedTupleDataAppendState &state);
	//! Create a collection for a specific a partition
	unique_ptr<TupleDataCollection> CreatePartitionCollection() {
		return make_uniq<TupleDataCollection>(buffer_manager, layout_ptr, tag, stl_allocator, context);
	}
	//! Verify count/data size of this PartitionedTupleData
	void Verify() const;

protected:
	PartitionedTupleDataType type;

	BufferManager &buffer_manager;
	//! The query context, used to attribute eviction/spill I/O of the partitions to the query
	QueryContext context;
	shared_ptr<ArenaAllocator> stl_allocator;

	shared_ptr<TupleDataLayout> layout_ptr;
	const TupleDataLayout &layout;

	const MemoryTag tag;

	idx_t count;
	idx_t data_size;

	mutex lock;
	unsafe_vector<unique_ptr<TupleDataCollection>> partitions;

public:
	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<const TARGET &>(*this);
	}
};

} // namespace duckdb
