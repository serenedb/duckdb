#include "catch.hpp"
#include "test_helpers.hpp"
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

TEST_CASE("Rows with strings appended one at a time take one chunk part and no more metadata", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);

	auto layout = make_shared_ptr<TupleDataLayout>();
	layout->Initialize({LogicalType::VARCHAR}, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
	TupleDataCollection one_append(buffer_manager, layout, MemoryTag::HASH_TABLE);
	TupleDataCollection row_appends(buffer_manager, layout, MemoryTag::HASH_TABLE);

	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
	const string first_chunk_value = "a string that fills the first chunk";
	for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
		chunk.SetValue(0, i, Value(first_chunk_value));
	}
	chunk.SetCardinality(STANDARD_VECTOR_SIZE);
	one_append.Append(chunk);
	row_appends.Append(chunk);

	const vector<string> values {
	    "short", "a string longer than twelve bytes",       "tiny",
	    "",      "another string longer than twelve bytes", "a third string longer than twelve bytes"};
	constexpr idx_t ROW_COUNT = 1000;
	chunk.Reset();
	for (idx_t i = 0; i < ROW_COUNT; i++) {
		chunk.SetValue(0, i, Value(values[i % values.size()]));
	}
	chunk.SetCardinality(ROW_COUNT);
	one_append.Append(chunk);
	DataChunk row;
	row.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
	for (idx_t i = 0; i < ROW_COUNT; i++) {
		row.Reset();
		row.SetValue(0, 0, Value(values[i % values.size()]));
		row.SetCardinality(1);
		row_appends.Append(row);
	}

	REQUIRE(row_appends.SizeInBytes() == one_append.SizeInBytes());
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
