#include "catch.hpp"
#include "test_helpers.hpp"
#include "../common/caching_test_utils.hpp"
#include "bound_file_system.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/parallel/scan_read_ahead.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "thrift_tools.hpp"

// Thrift's Windows headers define macros that collide with DuckDB identifiers.
#include "duckdb/common/windows_undefs.hpp"

using namespace duckdb;

namespace {

class HeldReadFileSystem : public SimpleTrackingFileSystem {
public:
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		reading.Hold();
		SimpleTrackingFileSystem::Read(handle, buffer, nr_bytes, location);
	}

	HeldStep reading;
};

} // namespace

TEST_CASE("Parquet read-head affinity inspects owned backing without materializing it",
          "[api][parquet][scan_affinity]") {
	auto db = MakeCacheLocalFilesDB();
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_remote_min_block_size=262144"));
	const idx_t block_size = 262144;
	const string content(3 * block_size, 'x');
	CachingTestFileGuard file("read_head_affinity.bin", content);
	SimpleTrackingFileSystem tracking;
	BoundFileSystem bound(tracking, db.instance->GetContext());
	CachingFileSystem fs(bound, *db.instance);
	auto handle = fs.OpenFile(db.instance->GetContext(), OpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	auto warm = handle->Read(content.size(), 0);
	tracking.TakeReads();

	auto &allocator = BlockAllocator::Get(*db.instance);
	const FileRange range {137, block_size + 503};
	auto pinned = handle->TryReadResident(range.size, range.offset);
	REQUIRE(pinned);
	REQUIRE(pinned->GetHandles().size() == 2);
	REQUIRE(pinned->GetHandles()[0].Ptr() != pinned->GetHandles()[0].GetFileBuffer()->GetData());
	REQUIRE(pinned->GetHandles()[0].Size() != pinned->GetHandles()[1].Size());
	vector<idx_t> expected(allocator.GetFallbackShardCount(), 0);
	for (auto &entry : pinned->GetHandles()) {
		auto buffer = entry.GetFileBuffer();
		auto shard = allocator.GetAllocationShard(buffer->InternalBuffer(), buffer->AllocSize());
		if (!shard.IsValid()) {
			SKIP_TEST("requires mapped allocation pools");
			return;
		}
		expected[shard.GetIndex()] += entry.Size();
	}

	ReadHead head(range.offset, range.size);
	REQUIRE(head.TryPinResident(*handle));
	REQUIRE(head.HasBacking());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto memory_before = manager.GetUsedMemory();
	vector<idx_t> weights(expected.size(), 0);
	head.AccumulateScanAffinity(allocator, weights);
	CHECK(weights == expected);
	CHECK(manager.GetUsedMemory() == memory_before);
	CHECK(tracking.TakeReads().empty());

	// Borrowing a pointer into a known allocation must not confer ownership.
	ReadHead borrowed(range.offset, 17, pinned->GetHandles()[0].Ptr());
	ReadHead unfetched(range.offset, range.size);
	vector<idx_t> unknown(expected.size(), 0);
	borrowed.AccumulateScanAffinity(allocator, unknown);
	unfetched.AccumulateScanAffinity(allocator, unknown);
	CHECK(unknown == vector<idx_t>(expected.size(), 0));

	// Decoding reads the pinned blocks, so fetching the head keeps its placement.
	head.Fetch(*handle);
	weights.assign(weights.size(), 0);
	head.AccumulateScanAffinity(allocator, weights);
	CHECK(weights == expected);
	CHECK(manager.GetUsedMemory() == memory_before);
	CHECK(tracking.TakeReads().empty());
	string decoded(range.size, '\0');
	head.CopyTo(data_ptr_cast(&decoded[0]), 0, range.size);
	CHECK(decoded == content.substr(range.offset, range.size));
}

TEST_CASE("Parquet read-head affinity knows the placement of cache blocks of the default size",
          "[api][parquet][scan_affinity]") {
	auto db = MakeCacheLocalFilesDB();
	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	CachingTestFileGuard file("read_head_default_affinity.bin", string(3 * block_size, 'x'));
	SimpleTrackingFileSystem tracking;
	BoundFileSystem bound(tracking, db.instance->GetContext());
	CachingFileSystem fs(bound, *db.instance);
	auto handle = fs.OpenFile(db.instance->GetContext(), OpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	auto warm = handle->Read(3 * block_size, 0);
	tracking.TakeReads();

	ReadHead head(137, block_size + 503);
	REQUIRE(head.TryPinResident(*handle));
	auto &allocator = BlockAllocator::Get(*db.instance);
	vector<idx_t> weights(allocator.GetFallbackShardCount(), 0);
	head.AccumulateScanAffinity(allocator, weights);
	idx_t known = 0;
	for (auto weight : weights) {
		known += weight;
	}
	CHECK(known == head.size);
	CHECK(tracking.TakeReads().empty());
}

TEST_CASE("Parquet read-head affinity leaves small fallback allocations unknown", "[api][parquet][scan_affinity]") {
	auto db = MakeCacheLocalFilesDB();
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache=false"));
	CachingTestFileGuard file("read_head_unknown_affinity.bin", string(16384, 'x'));
	SimpleTrackingFileSystem tracking;
	BoundFileSystem bound(tracking, db.instance->GetContext());
	CachingFileSystem fs(bound, *db.instance);
	auto handle = fs.OpenFile(db.instance->GetContext(), OpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);

	ReadHead head(137, 5003);
	head.Fetch(*handle);
	REQUIRE(head.HasBacking());
	auto &allocator = BlockAllocator::Get(*db.instance);
	vector<idx_t> weights(allocator.GetFallbackShardCount(), 0);
	head.AccumulateScanAffinity(allocator, weights);
	CHECK(weights == vector<idx_t>(weights.size(), 0));
}

TEST_CASE("Waiting for a Parquet read head that another session fetches gives the CPU slot to other sessions",
          "[api][parquet]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("external_threads", Value::UBIGINT(0));
	DuckDB db(nullptr, &config);
	CachingTestFileGuard file("read_head_held.bin", string(16384, 'x'));
	HeldReadFileSystem held_fs;
	BoundFileSystem bound(held_fs, db.instance->GetContext());
	CachingFileSystem fs(bound, *db.instance);
	auto handle = fs.OpenFile(db.instance->GetContext(), OpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);

	ReadHead head(137, 5003);
	const auto fetch = [&]() {
		head.Fetch(*handle);
	};
	REQUIRE(GivesSlotWhileWaiting(*db.instance, held_fs.reading, fetch, fetch));
	REQUIRE(head.HasBacking());
	REQUIRE(held_fs.TakeReads() == vector<FileRange> {{137, 5003}});
}

TEST_CASE("Parquet scan jobs preserve resident placement through the multi-file reader",
          "[api][parquet][scan_affinity]") {
	const idx_t block_size = GENERATE(idx_t(ExternalFileCache::DEFAULT_BLOCK_SIZE), idx_t(262144));
	auto db = MakeCacheLocalFilesDB();
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size=8388608"));
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_remote_min_block_size=" + to_string(block_size)));
	const auto path = TestCreatePath("parquet_job_affinity.parquet");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT hash(i) AS i FROM range(262144) t(i)) TO '" + path +
	                          "' (ROW_GROUP_SIZE 65536, COMPRESSION uncompressed)"));

	// Retain allocations with one known placement for the file. Every prepared row group must inherit that placement.
	auto fs = CachingFileSystem::Get(*con.context);
	auto handle = fs.OpenFile(con.context->GetContext(), OpenFileInfo(path), FileFlags::FILE_FLAGS_READ);
	auto warm = handle->Read(handle->GetFileSize(), 0);
	REQUIRE(warm.GetHandles().size() > 1);
	auto &allocator = BlockAllocator::Get(*db.instance);
	optional_idx expected;
	for (idx_t i = 0; i + 1 < warm.GetHandles().size(); i++) {
		auto &pin = warm.GetHandles()[i];
		auto buffer = pin.GetFileBuffer();
		auto shard = allocator.GetAllocationShard(buffer->InternalBuffer(), buffer->AllocSize());
		if (!shard.IsValid()) {
			shard = pin.GetLoadShard();
		}
		REQUIRE(shard.IsValid());
		if (expected.IsValid() && shard != expected) {
			SKIP_TEST("requires a thread that loads the file in one shard");
			return;
		}
		expected = shard;
	}

	con.BeginTransaction();
	auto plan = TestExtractPlan(con, "SELECT i FROM read_parquet('" + path + "')");
	auto op = plan.get();
	while (op->type != LogicalOperatorType::LOGICAL_GET) {
		REQUIRE(op->children.size() == 1);
		op = op->children[0].get();
	}
	auto &bind_data = op->Cast<LogicalGet>().bind_data.write().Cast<MultiFileBindData>();
	auto reader = bind_data.initial_reader;
	REQUIRE(reader);
	reader->column_ids.emplace_back(0);
	reader->column_indexes.emplace_back(0);
	MultiFileGlobalState file_state(*bind_data.file_list);
	auto global_state = bind_data.interface->InitializeGlobalState(*con.context, bind_data, file_state);
	reader->PrepareReadAhead(*con.context, *global_state);

	vector<unique_ptr<ScanReadAheadJob>> jobs;
	for (idx_t i = 0; i < 2; i++) {
		auto job = make_uniq<MultiFileScanJob>();
		job->reader = reader;
		job->batch_index = i;
		job->scan_state = bind_data.interface->InitializeLocalState(*con.context, *global_state);
		REQUIRE(reader->TryInitializeScan(*con.context, *global_state, *job->scan_state));
		reader->PrepareScan(*con.context, *global_state, *job->scan_state);
		if (i == 0) {
			// A state with no retained read heads has unknown placement even when the file is cached.
			REQUIRE_FALSE(job->ResolveAffinity().IsValid());
		} else {
			auto io = reader->ScheduleIO(*con.context, *global_state, *job->scan_state);
			REQUIRE_FALSE(io.HasTasks());
			REQUIRE(io.GetPreparedIOSize() > 0);
			// The heads pin whole cache blocks, not only the bytes they ask for.
			REQUIRE(io.GetPreparedIOSize() % block_size == 0);
			REQUIRE(job->ResolveAffinity() == expected);
		}
		jobs.push_back(std::move(job));
	}

	// Queue the unknown job first: losing the Parquet hint must not silently fall back to FIFO claims.
	auto scan =
	    ScanReadAhead::Create(*con.context, ScanReadAheadPolicy::AFFINITY, false, allocator.GetFallbackShardCount());
	idx_t produced = 0;
	auto produce = [&](AsyncResult &) -> unique_ptr<ScanReadAheadJob> {
		return produced < jobs.size() ? std::move(jobs[produced++]) : nullptr;
	};
	TableFunctionInput input(nullptr, nullptr, nullptr);
	for (const auto expected_job : {idx_t(1), idx_t(0)}) {
		unique_ptr<ScanReadAheadJob> job;
		REQUIRE(scan->AcquireReadyJob(*con.context, input, produce, job, expected.GetIndex()) ==
		        ScanReadAheadAcquire::ACQUIRED);
		REQUIRE(job->batch_index == expected_job);
	}
	unique_ptr<ScanReadAheadJob> job;
	REQUIRE(scan->AcquireReadyJob(*con.context, input, produce, job, expected.GetIndex()) ==
	        ScanReadAheadAcquire::EXHAUSTED);
	con.Rollback();
}
