#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/radix_partitioning.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/types/row/tuple_data_collection.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <algorithm>
#include <cstring>

using namespace duckdb;

namespace {

struct FreedBlocks : public PrivateAllocatorData {
	vector<pair<data_ptr_t, idx_t>> blocks;
};

data_ptr_t AllocateBlock(PrivateAllocatorData *, idx_t size) {
	return data_ptr_cast(malloc(size));
}

void KeepFreedBlock(PrivateAllocatorData *private_data, data_ptr_t pointer, idx_t size) {
	memset(pointer, 0x5a, size);
	static_cast<FreedBlocks &>(*private_data).blocks.emplace_back(pointer, size);
}

data_ptr_t ReallocateBlock(PrivateAllocatorData *, data_ptr_t pointer, idx_t, idx_t size) {
	return data_ptr_cast(realloc(pointer, size));
}

} // namespace

TEST_CASE("A segment taken over by Combine is destroyed before the arena it lives in is freed", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);

	auto freed_data = make_uniq<FreedBlocks>();
	auto &freed = freed_data->blocks;
	Allocator allocator(AllocateBlock, KeepFreedBlock, ReallocateBlock, std::move(freed_data));

	auto layout = make_shared_ptr<TupleDataLayout>();
	layout->Initialize({LogicalType::BIGINT}, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
	auto source = make_uniq<TupleDataCollection>(buffer_manager, layout, MemoryTag::HASH_TABLE,
	                                             make_shared_ptr<ArenaAllocator>(allocator));
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::BIGINT});
	chunk.SetValue(0, 0, Value::BIGINT(42));
	chunk.SetCardinality(1);
	source->Append(chunk);

	auto target = make_uniq<TupleDataCollection>(buffer_manager, layout, MemoryTag::HASH_TABLE);
	target->Combine(*source);
	source.reset();
	REQUIRE(target->Count() == 1);
	REQUIRE(freed.empty());

	target.reset();
	REQUIRE(!freed.empty());
	for (auto &block : freed) {
		REQUIRE(std::all_of(block.first, block.first + block.second, [](data_t byte) { return byte == 0x5a; }));
		free(block.first);
	}
}

TEST_CASE("Rows with strings appended one at a time take one chunk part", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);

	auto layout = make_shared_ptr<TupleDataLayout>();
	layout->Initialize({LogicalType::VARCHAR}, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
	TupleDataCollection row_appends(buffer_manager, layout, MemoryTag::HASH_TABLE);

	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
	const string first_chunk_value = "a string that fills the first chunk";
	for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
		chunk.SetValue(0, i, Value(first_chunk_value));
	}
	chunk.SetCardinality(STANDARD_VECTOR_SIZE);
	row_appends.Append(chunk);

	const vector<string> values {
	    "short", "a string longer than twelve bytes",       "tiny",
	    "",      "another string longer than twelve bytes", "a third string longer than twelve bytes"};
	constexpr idx_t ROW_COUNT = 1000;
	DataChunk row;
	row.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
	for (idx_t i = 0; i < ROW_COUNT; i++) {
		row.Reset();
		row.SetValue(0, 0, Value(values[i % values.size()]));
		row.SetCardinality(1);
		row_appends.Append(row);
	}

	TupleDataScanState scan_state;
	row_appends.InitializeScan(scan_state);
	DataChunk result;
	row_appends.InitializeScanChunk(scan_state, result);
	REQUIRE(row_appends.Scan(scan_state, result));
	REQUIRE(result.size() == STANDARD_VECTOR_SIZE);
	REQUIRE(result.GetValue(0, STANDARD_VECTOR_SIZE - 1).ToString() == first_chunk_value);
	REQUIRE(row_appends.Scan(scan_state, result));
	REQUIRE(result.size() == ROW_COUNT);
	REQUIRE(scan_state.chunk_state.chunk_parts.size() == 1);
	for (idx_t i = 0; i < ROW_COUNT; i++) {
		REQUIRE(result.GetValue(0, i).ToString() == values[i % values.size()]);
	}
}

static Value PartitionedRowString(const int64_t value) {
	if (value % 7 == 0) {
		return Value();
	}
	return Value(value % 3 == 0 ? "short" : "a string longer than twelve bytes " + to_string(value));
}

static void CheckPartitionedRows(PartitionedTupleData &data, const idx_t radix_bits, const vector<int64_t> &expected) {
	REQUIRE(data.Count() == expected.size());
	vector<int64_t> seen;
	auto &partitions = data.GetPartitions();
	for (idx_t partition_index = 0; partition_index < partitions.size(); partition_index++) {
		auto &partition = *partitions[partition_index];
		TupleDataScanState scan_state;
		partition.InitializeScan(scan_state);
		DataChunk result;
		partition.InitializeScanChunk(scan_state, result);
		while (partition.Scan(scan_state, result)) {
			for (idx_t i = 0; i < result.size(); i++) {
				const auto value = result.GetValue(0, i).GetValue<int64_t>();
				REQUIRE(Value::NotDistinctFrom(result.GetValue(1, i), PartitionedRowString(value)));
				const auto hash = result.GetValue(2, i).GetValue<hash_t>();
				REQUIRE(RadixPartitioning::ApplyMask(hash, radix_bits) == partition_index);
				seen.push_back(value);
			}
		}
	}
	std::sort(seen.begin(), seen.end());
	REQUIRE(seen == expected);
}

TEST_CASE("Partitioned appends and repartitions put every row into its partition", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);

	const vector<LogicalType> types {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::HASH};
	auto layout = make_shared_ptr<TupleDataLayout>();
	layout->Initialize(types, TupleDataValidityType::CAN_HAVE_NULL_VALUES);

	constexpr idx_t CHUNK_COUNT = 8;
	vector<unique_ptr<DataChunk>> chunks;
	for (idx_t chunk_index = 0; chunk_index < CHUNK_COUNT; chunk_index++) {
		chunks.push_back(make_uniq<DataChunk>());
		auto &chunk = *chunks.back();
		chunk.Initialize(Allocator::DefaultAllocator(), types);
		for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
			const auto value = int64_t(chunk_index * STANDARD_VECTOR_SIZE + i);
			chunk.SetValue(0, i, Value::BIGINT(value));
			chunk.SetValue(1, i, PartitionedRowString(value));
			chunk.SetValue(2, i, Value::HASH(Hash(value)));
		}
		chunk.SetCardinality(STANDARD_VECTOR_SIZE);
	}
	SelectionVector every_other(STANDARD_VECTOR_SIZE);
	for (idx_t i = 0; i < STANDARD_VECTOR_SIZE / 2; i++) {
		every_other.set_index(i, i * 2);
	}
	vector<int64_t> expected;
	for (idx_t chunk_index = 0; chunk_index < CHUNK_COUNT; chunk_index++) {
		const idx_t step = chunk_index % 2 == 0 ? 1 : 2;
		for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i += step) {
			expected.push_back(int64_t(chunk_index * STANDARD_VECTOR_SIZE + i));
		}
	}

	for (const auto properties :
	     {TupleDataPinProperties::UNPIN_AFTER_DONE, TupleDataPinProperties::KEEP_EVERYTHING_PINNED}) {
		for (const auto &[radix_bits, repartition_bits] :
		     vector<pair<idx_t, idx_t>> {{0, 2}, {0, 7}, {0, 10}, {4, 12}, {6, 8}, {7, 9}, {8, 10}, {10, 12}}) {
			RadixPartitionedTupleData data(buffer_manager, layout, MemoryTag::HASH_TABLE, radix_bits, 2);
			PartitionedTupleDataAppendState state;
			data.InitializeAppendState(state, properties);
			for (idx_t chunk_index = 0; chunk_index < CHUNK_COUNT; chunk_index++) {
				if (chunk_index % 2 == 0) {
					data.Append(state, *chunks[chunk_index]);
				} else {
					data.Append(state, *chunks[chunk_index], every_other, STANDARD_VECTOR_SIZE / 2);
				}
			}
			data.FlushAppendState(state);
			CheckPartitionedRows(data, radix_bits, expected);

			RadixPartitionedTupleData repartitioned(buffer_manager, layout, MemoryTag::HASH_TABLE, repartition_bits, 2);
			data.Repartition(*con.context, repartitioned);
			CheckPartitionedRows(repartitioned, repartition_bits, expected);
		}
	}
}
