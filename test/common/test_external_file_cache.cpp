#include "test_helpers.hpp"
#include "catch.hpp"
#include "test_exception_matcher.hpp"
#include "bound_file_system.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/common/file_system.hpp"
#include "caching_test_utils.hpp"
#include "duckdb/common/algorithm.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/array.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/fault_points.hpp"
#include "duckdb/common/gzip_file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/memory_file_system.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/common/serializer/buffered_file_writer.hpp"
#include "duckdb/storage/external_file_cache/memory_reader.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_file_system.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/storage/block_copy_store.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/external_file_cache/cache_validation.hpp"
#include "duckdb/storage/external_file_cache/input_file_reader.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system_wrapper.hpp"
#include "duckdb/formats/row_remote.hpp"
#include "duckdb/storage/external_file_cache/external_file_cache.hpp"
#include "duckdb/storage/external_file_cache/read_ahead_window.hpp"

#include <absl/cleanup/cleanup.h>
#include <absl/crc/crc32c.h>
#include <absl/time/clock.h>
#include <chrono>
#include <future>
#include <thread>

namespace duckdb {

namespace {

using EFCTestFileGuard = CachingTestFileGuard;
using EFCTrackingFileSystem = SimpleTrackingFileSystem;
using EFCNoMetadataFileSystem = NoValidationMetadataFileSystem;

class CachePolicyFileSystem : public SimpleTrackingFileSystem {
public:
	FileMetadata Stats(FileHandle &handle) override {
		stats_count++;
		auto metadata = SimpleTrackingFileSystem::Stats(handle);
		metadata.version_tag = version_tag;
		metadata.cache_valid_until = cache_valid_until;
		return metadata;
	}

	optional<timestamp_t> GetCacheValidUntil(FileHandle &handle) override {
		return cache_valid_until;
	}

	string version_tag = "v1";
	timestamp_t cache_valid_until = timestamp_t::infinity();
	idx_t stats_count = 0;
};

//! File system whose positional reads can be held back, to control the timing of in-flight block fetches.
class BlockingCachePolicyFileSystem : public CachePolicyFileSystem {
public:
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		{
			annotated_lock_guard<annotated_mutex> guard(lock);
			read_count++;
			auto released = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
				return !block_reads;
			};
			lock.Await(absl::Condition(&released));
		}
		CachePolicyFileSystem::Read(handle, buffer, nr_bytes, location);
	}

	void BlockReads() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		block_reads = true;
	}

	void WaitForReadCount(idx_t count) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		auto reached = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
			return read_count >= count;
		};
		lock.Await(absl::Condition(&reached));
	}

	void ReleaseReads() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		block_reads = false;
	}

	idx_t GetReadCount() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		return read_count;
	}

private:
	annotated_mutex lock;
	bool block_reads DUCKDB_GUARDED_BY(lock) = false;
	idx_t read_count DUCKDB_GUARDED_BY(lock) = 0;
};

class LocationBlockingFileSystem : public SimpleTrackingFileSystem {
public:
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		{
			annotated_lock_guard<annotated_mutex> guard(lock);
			if (block_reads && location == blocked_location) {
				read_blocked = true;
				auto released = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
					return !block_reads;
				};
				lock.Await(absl::Condition(&released));
			}
		}
		SimpleTrackingFileSystem::Read(handle, buffer, nr_bytes, location);
	}

	void BlockReadsAt(idx_t location) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		blocked_location = location;
		block_reads = true;
	}

	void WaitForBlockedRead() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		auto blocked = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
			return read_blocked;
		};
		lock.Await(absl::Condition(&blocked));
	}

	void ReleaseReads() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		block_reads = false;
	}

private:
	annotated_mutex lock;
	idx_t blocked_location DUCKDB_GUARDED_BY(lock) = 0;
	bool block_reads DUCKDB_GUARDED_BY(lock) = false;
	bool read_blocked DUCKDB_GUARDED_BY(lock) = false;
};

//! A server that gives every version of a file the same ETag, or none and the same second of its last modification
class UnchangedValidatorsFileSystem : public SimpleTrackingFileSystem {
public:
	explicit UnchangedValidatorsFileSystem(bool has_tag_p) : has_tag(has_tag_p) {
	}

	FileMetadata Stats(FileHandle &handle) override {
		auto metadata = SimpleTrackingFileSystem::Stats(handle);
		metadata.version_tag = has_tag ? "v1" : "";
		metadata.last_modification_time = Timestamp::FromEpochSeconds(1700000000);
		return metadata;
	}

private:
	const bool has_tag;
};

class HeldOpenFileSystem : public SimpleTrackingFileSystem {
public:
	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		if (hold) {
			opening.Hold();
		}
		return SimpleTrackingFileSystem::OpenFile(context, path, flags);
	}

	//! Whether opens stay in [opening]
	atomic<bool> hold {false};
	HeldStep opening;
};

//! Reads take as long as the test asks them to
class SlowReadFileSystem : public SimpleTrackingFileSystem {
public:
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		std::this_thread::sleep_for(duration);
		SimpleTrackingFileSystem::Read(handle, buffer, nr_bytes, location);
	}

	std::chrono::steady_clock::duration duration = std::chrono::milliseconds(25);
};

constexpr int64_t SHORT_MAX_AGE_MICROS = 100 * 1000LL;

OpenFileInfo MakeTestOpenFileInfo(const string &path) {
	OpenFileInfo info(path);
	info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);
	return info;
}

OpenFileInfo MakeValidatingOpenFileInfo(const string &path) {
	OpenFileInfo info(path);
	info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(true);
	return info;
}

string MakeTestContent(idx_t size) {
	string content(size, '\0');
	for (idx_t i = 0; i < size; i++) {
		content[i] = static_cast<char>('A' + (i % 26));
	}
	return content;
}

string ReadFull(CachingFileHandle &handle, idx_t size, idx_t offset = 0, const vector<FileRange> &absorb_ranges = {}) {
	auto group = handle.Read(size, offset, absorb_ranges);
	string result(size, '\0');
	group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), size);
	return result;
}

string ReadSequential(CachingFileHandle &handle, idx_t size) {
	auto read_size = size;
	auto group = handle.Read(read_size);
	string result(read_size, '\0');
	group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), read_size);
	return result;
}

void WriteTestContent(const string &path, const string &content) {
	auto &local_fs = TestLocalFileSystem();
	auto handle = local_fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
	handle->Write(TestServicesContext(), const_cast<char *>(content.data()), content.size(), 0);
	handle->Sync();
}

idx_t CountCachedBlocks(ExternalFileCache &cache) {
	return cache.GetCachedFileInformation().size();
}

idx_t TotalCachedBytes(ExternalFileCache &cache) {
	idx_t total = 0;
	for (auto &info : cache.GetCachedFileInformation()) {
		total += info.nr_bytes;
	}
	return total;
}

void WaitPast(timestamp_t deadline) {
	while (Timestamp::GetCurrentTimestamp() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

} // namespace

TEST_CASE("Resident reads need the whole range in memory", "[external_file_cache]") {
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();
	Connection con(db);

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(BLOCK_SIZE)));
	const idx_t FILE_SIZE = 4 * BLOCK_SIZE + 50;
	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_resident.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	auto resident_blocks = [&](idx_t size, idx_t offset) -> idx_t {
		auto resident = handle->TryReadResident(size, offset);
		if (!resident) {
			return 0;
		}
		string result(size, '\0');
		resident->CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), result.size());
		REQUIRE(result == content.substr(offset, size));
		return resident->GetHandles().size();
	};

	REQUIRE(resident_blocks(5000, 1000) == 0);
	REQUIRE(CountCachedBlocks(cache) == 0);
	REQUIRE(ReadFull(*handle, 100, 1000) == content.substr(1000, 100));
	REQUIRE(ReadFull(*handle, 100, 2 * BLOCK_SIZE) == content.substr(2 * BLOCK_SIZE, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{0, BLOCK_SIZE}, {2 * BLOCK_SIZE, BLOCK_SIZE}});

	REQUIRE(resident_blocks(BLOCK_SIZE, 0) == 1);
	REQUIRE(resident_blocks(100, 3 * BLOCK_SIZE - 100) == 1);
	REQUIRE(resident_blocks(BLOCK_SIZE + 1, 0) == 0);
	REQUIRE(resident_blocks(100, 2 * BLOCK_SIZE - 50) == 0);
	REQUIRE(resident_blocks(3 * BLOCK_SIZE, 0) == 0);
	REQUIRE(resident_blocks(BLOCK_SIZE + 1, 2 * BLOCK_SIZE) == 0);
	REQUIRE(recording_fs->TakeReads().empty());

	// A read over the range only fetches the blocks that are not in memory yet
	REQUIRE(ReadFull(*handle, 4 * BLOCK_SIZE) == content.substr(0, 4 * BLOCK_SIZE));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{BLOCK_SIZE, BLOCK_SIZE}, {3 * BLOCK_SIZE, BLOCK_SIZE}});
	REQUIRE(resident_blocks(4 * BLOCK_SIZE, 0) == 4);
	REQUIRE(resident_blocks(FILE_SIZE, 0) == 0);
	REQUIRE(CountCachedBlocks(cache) == 4);

	// A failed attempt lets go of the blocks it found
	auto &buffer_pool = db_instance.GetBufferPool();
	buffer_pool.SetLimit(db.instance->GetContext(), buffer_pool.GetUsedMemory() - 4 * BLOCK_SIZE, "");
	REQUIRE(CountCachedBlocks(cache) == 0);
	REQUIRE(recording_fs->TakeReads().empty());
}

TEST_CASE("Uncached reads are split at the cache block size", "[external_file_cache]") {
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();

	const idx_t BLOCK_SIZE = 4096;
	const idx_t FILE_SIZE = BLOCK_SIZE * 3 + 100;
	Connection con(db);
	con.Query(StringUtil::Format("SET external_file_cache_local_max_block_size=%llu", BLOCK_SIZE));
	auto &cache = db_instance.GetExternalFileCache();
	cache.SetEnabled(false);

	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_uncached_split_reads.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);

	// The same reads as with the cache enabled, but nothing is kept
	REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
	REQUIRE(recording_fs->TakeReads() ==
	        vector<FileRange> {
	            {0, BLOCK_SIZE}, {BLOCK_SIZE, BLOCK_SIZE}, {2 * BLOCK_SIZE, BLOCK_SIZE}, {3 * BLOCK_SIZE, 100}});
	REQUIRE(CountCachedBlocks(cache) == 0);

	// A read of at most one block stays a single read
	REQUIRE(ReadFull(*handle, BLOCK_SIZE, 100) == content.substr(100, BLOCK_SIZE));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{100, BLOCK_SIZE}});

	// Without async threads, worker threads still run the pieces in parallel, so the read is still split
	REQUIRE(!con.Query("SET GLOBAL threads=4")->HasError());
	REQUIRE(!con.Query("SET GLOBAL async_threads=0")->HasError());
	REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
	REQUIRE(recording_fs->TakeReads().size() == 4);

	// Without any other thread the pieces cannot run in parallel, so the read stays whole
	REQUIRE(!con.Query("SET GLOBAL threads=1")->HasError());
	REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{0, FILE_SIZE}});
}

TEST_CASE("Uncached remote reads honor EXACT request sizing", "[external_file_cache]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t BLOCK_SIZE = 16384;
	REQUIRE(!con.Query("SET GLOBAL threads=4")->HasError());
	REQUIRE(!con.Query("SET GLOBAL async_threads=0")->HasError());
	REQUIRE(!con.Query("SET enable_external_file_cache=false")->HasError());
	REQUIRE(
	    !con.Query(StringUtil::Format("SET external_file_cache_remote_max_block_size=%llu", BLOCK_SIZE))->HasError());

	const idx_t READ_OFFSET = 100;
	const idx_t READ_SIZE = 2 * BLOCK_SIZE + 1;
	auto content = MakeTestContent(READ_OFFSET + READ_SIZE);
	EFCTestFileGuard test_file("test_efc_uncached_exact_reads.bin", content);
	EFCTrackingFileSystem recording_fs;
	BoundFileSystem cfs_bound(recording_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(CACHING_TEST_REMOTE_PREFIX + test_file.GetPath()),
	                 FileFlags::FILE_FLAGS_READ);

	REQUIRE(ReadFull(*handle, READ_SIZE, READ_OFFSET) == content.substr(READ_OFFSET));
	REQUIRE(recording_fs.TakeReads() == vector<FileRange> {{READ_OFFSET, BLOCK_SIZE},
	                                                       {READ_OFFSET + BLOCK_SIZE, BLOCK_SIZE},
	                                                       {READ_OFFSET + 2 * BLOCK_SIZE, 1}});

	REQUIRE(!con.Query("SET external_file_cache_request_sizing='EXACT'")->HasError());
	REQUIRE(ReadFull(*handle, READ_SIZE, READ_OFFSET) == content.substr(READ_OFFSET));
	auto reads = recording_fs.TakeReads();
	REQUIRE(reads.size() == 1);
	REQUIRE(reads[0] == FileRange(READ_OFFSET, READ_SIZE));
}

TEST_CASE("Reads of files the cache does not handle are not split", "[external_file_cache]") {
	DuckDB db(nullptr);
	auto &db_instance = *db.instance;
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();

	const idx_t BLOCK_SIZE = 4096;
	const idx_t FILE_SIZE = BLOCK_SIZE * 3 + 100;
	Connection con(db);
	con.Query(StringUtil::Format("SET external_file_cache_local_max_block_size=%llu", BLOCK_SIZE));

	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_local_unsplit_reads.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);

	// Local files are not cached by default, so their reads stay whole
	REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{0, FILE_SIZE}});
}

TEST_CASE("A handle can still read after its caching file system is destroyed", "[external_file_cache]") {
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();

	const idx_t FILE_SIZE = 65536;
	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_handle_outlives_fs.bin", content);

	// Readers own their caching file system, but read-ahead tasks can keep the handle alive longer
	BoundFileSystem recording_bound_fs(*recording_fs, db.instance->GetContext());
	auto cfs = make_uniq<CachingFileSystem>(recording_bound_fs, db_instance);
	auto handle =
	    cfs->OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	cfs.reset();

	REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
	db_instance.GetExternalFileCache().SetEnabled(false);
	REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
}

TEST_CASE("Compressed remote files are read in chunks of up to the file size", "[external_file_cache]") {
	DuckDB db(nullptr);
	Connection con(db);
	EFCTestFileGuard test_file("test_compressed_read_chunks.csv.gz", "");
	REQUIRE(!con.Query(StringUtil::Format("COPY (SELECT i, md5(i::VARCHAR) AS h FROM range(20000) t(i)) TO '%s' "
	                                      "(FORMAT csv, COMPRESSION gzip)",
	                                      test_file.GetPath()))
	             ->HasError());

	GZipFileSystem gzip_fs;
	SimpleTrackingFileSystem tracking_fs;
	auto open_compressed = [&](const string &path) {
		auto child = tracking_fs.OpenFile(*con.context, path, FileFlags::FILE_FLAGS_READ);
		return gzip_fs.OpenCompressedFile(*con.context, std::move(child), false);
	};
	auto read_all = [](FileHandle &handle) {
		string result;
		vector<char> buffer(65536);
		int64_t read;
		while ((read = handle.Read(buffer.data(), buffer.size())) > 0) {
			result.append(buffer.data(), NumericCast<idx_t>(read));
		}
		return result;
	};

	SECTION("local files keep the buffer size of the compression") {
		auto local = open_compressed(test_file.GetPath());
		REQUIRE(local->Cast<CompressedFile>().stream_data.in_buf_size == gzip_fs.InBufferSize());
	}
	SECTION("remote files smaller than a chunk are read whole") {
		auto local = open_compressed(test_file.GetPath());
		auto remote = open_compressed(CACHING_TEST_REMOTE_PREFIX + test_file.GetPath());
		REQUIRE(remote->GetFileSize() > gzip_fs.InBufferSize());
		REQUIRE(remote->Cast<CompressedFile>().stream_data.in_buf_size == remote->GetFileSize());
		REQUIRE(read_all(*remote) == read_all(*local));
	}
	SECTION("the buffers count toward the memory limit") {
		auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
		const auto used_before = buffer_manager.GetUsedMemory();
		auto remote = open_compressed(CACHING_TEST_REMOTE_PREFIX + test_file.GetPath());
		auto &stream_data = remote->Cast<CompressedFile>().stream_data;
		REQUIRE(buffer_manager.GetUsedMemory() >= used_before + stream_data.in_buf_size + stream_data.out_buf_size);
		remote.reset();
		REQUIRE(buffer_manager.GetUsedMemory() == used_before);
	}
}

TEST_CASE("A read re-fetches the cached blocks between missing ones only within the ranges it asks for",
          "[external_file_cache]") {
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t READ_SIZE = 30 * BLOCK_SIZE;
	const FileRange cached {8 * BLOCK_SIZE, 5 * BLOCK_SIZE};
	REQUIRE(cached.size > ExternalFileCache::MERGE_GAP);
	auto content = MakeTestContent(40 * BLOCK_SIZE);
	EFCTestFileGuard plain_file("test_efc_absorb_plain.bin", content);
	EFCTestFileGuard elsewhere_file("test_efc_absorb_elsewhere.bin", content);
	EFCTestFileGuard absorbed_file("test_efc_absorb_asked.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto reads_around_cached = [&](const string &path, const vector<FileRange> &absorb_ranges) {
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(path), FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, cached.size, cached.offset) == content.substr(cached.offset, cached.size));
		REQUIRE(recording_fs->TakeReads() == vector<FileRange> {cached});
		REQUIRE(ReadFull(*handle, READ_SIZE, 0, absorb_ranges) == content.substr(0, READ_SIZE));
		auto reads = recording_fs->TakeReads();
		REQUIRE(ReadFull(*handle, READ_SIZE) == content.substr(0, READ_SIZE));
		REQUIRE(recording_fs->TakeReads().empty());
		return reads;
	};
	const auto cached_end = cached.offset + cached.size;
	const vector<FileRange> kept_reads {{0, cached.offset}, {cached_end, READ_SIZE - cached_end}};

	// more cached blocks than two requests may bridge are kept by an ordinary read: the gaps around them are fetched
	REQUIRE(reads_around_cached(plain_file.GetPath(), {}) == kept_reads);
	// a read that asks for absorption elsewhere in the file keeps them as well
	REQUIRE(reads_around_cached(elsewhere_file.GetPath(), {{20 * BLOCK_SIZE, 10 * BLOCK_SIZE}}) == kept_reads);
	// a read whose asked-for range covers them re-fetches them with their gaps, saving a request
	REQUIRE(reads_around_cached(absorbed_file.GetPath(), {cached}) == vector<FileRange> {{0, READ_SIZE}});
}

TEST_CASE("A file that fits in one request is fetched whole on the first read", "[external_file_cache]") {
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t FILE_SIZE = 3 * BLOCK_SIZE + 50;
	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_small_file.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	auto &cache = db_instance.GetExternalFileCache();

	REQUIRE(ReadFull(*handle, 100, 2 * BLOCK_SIZE + 800) == content.substr(2 * BLOCK_SIZE + 800, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{0, FILE_SIZE}});
	REQUIRE(CountCachedBlocks(cache) == 4);
	REQUIRE(TotalCachedBytes(cache) == FILE_SIZE);

	// Any later read of the file is served from the cache
	REQUIRE(ReadFull(*handle, 500, 100) == content.substr(100, 500));
	REQUIRE(ReadFull(*handle, 10, FILE_SIZE - 10) == content.substr(FILE_SIZE - 10));
	REQUIRE(recording_fs->TakeReads().empty());
}

TEST_CASE("Reads of a file that takes several requests fetch the cache blocks around them", "[external_file_cache]") {
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();
	Connection con(db);

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(BLOCK_SIZE)));
	const idx_t FILE_SIZE = 3 * BLOCK_SIZE + 50;
	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_cache_sized.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);

	REQUIRE(ReadFull(*handle, 100, 0) == content.substr(0, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{0, BLOCK_SIZE}});

	for (idx_t offset = 100; offset + 1000 <= BLOCK_SIZE; offset += 1000) {
		REQUIRE(ReadFull(*handle, 1000, offset) == content.substr(offset, 1000));
	}
	REQUIRE(recording_fs->TakeReads().empty());

	REQUIRE(ReadFull(*handle, 100, BLOCK_SIZE) == content.substr(BLOCK_SIZE, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{BLOCK_SIZE, BLOCK_SIZE}});

	REQUIRE(ReadFull(*handle, 100, 2 * BLOCK_SIZE + 100) == content.substr(2 * BLOCK_SIZE + 100, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{2 * BLOCK_SIZE, BLOCK_SIZE}});

	REQUIRE(ReadFull(*handle, 10, FILE_SIZE - 10) == content.substr(FILE_SIZE - 10, 10));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{3 * BLOCK_SIZE, 50}});
	REQUIRE(CountCachedBlocks(cache) == 4);
}

TEST_CASE("Reads past the end of the file fetch only the bytes in it", "[external_file_cache]") {
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();
	Connection con(db);

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(BLOCK_SIZE)));
	const idx_t FILE_SIZE = 2 * BLOCK_SIZE + 50;
	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_past_end.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);

	auto group = handle->Read(100, FILE_SIZE - 10);
	REQUIRE(group.GetHandles().size() == 1);
	REQUIRE(group.GetHandles()[0].Size() == 10);
	string tail(10, '\0');
	group.CopyTo(reinterpret_cast<data_ptr_t>(&tail[0]), 10);
	REQUIRE(tail == content.substr(FILE_SIZE - 10));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{2 * BLOCK_SIZE, 50}});

	REQUIRE(handle->Read(10, FILE_SIZE).GetHandles().empty());
	REQUIRE(recording_fs->TakeReads().empty());
	REQUIRE(CountCachedBlocks(cache) == 1);
}

TEST_CASE("Disabled external file cache does not cache blocks", "[external_file_cache]") {
	auto tracking_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();
	Connection con(db);

	const idx_t FILE_SIZE = 16384;
	const auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_disabled.bin", content);

	BoundFileSystem cfs_bound(*tracking_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, db_instance);

	// Disable the cache.
	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache=false"));
	REQUIRE(cache.GetCachedFileInformation().empty());

	// Open and fully read the file with caching disabled.
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
	}

	// With caching disabled, no block should be cached.
	REQUIRE(cache.GetCachedFileInformation().empty());

	// When cache enabled, opening and reading the file does cache its block.
	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache=true"));
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);
}

TEST_CASE("Sequential read preserves its position when the cache is disabled", "[external_file_cache]") {
	auto tracking_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string first_block(block_size, 'A');
	const string second_block(block_size, 'B');
	EFCTestFileGuard test_file("test_efc_disabled_sequential_position.bin", first_block + second_block);

	BoundFileSystem cfs_bound(*tracking_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, *db.instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadSequential(*handle, block_size) == first_block);
	REQUIRE(CountCachedBlocks(cache) == 2);

	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache=false"));
	REQUIRE(ReadSequential(*handle, block_size) == second_block);
}

TEST_CASE("Concurrent SET and Read do not corrupt data or cache state", "[external_file_cache]") {
	auto tracking_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	constexpr idx_t FILE_SIZE = 2 * ExternalFileCache::DEFAULT_BLOCK_SIZE + 137; // odd tail to stress boundaries
	const auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_set_vs_read.bin", content);

	BoundFileSystem cfs_bound(*tracking_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, db_instance);

	constexpr idx_t READER_COUNT = 4;
	constexpr idx_t SETTER_COUNT = 2;

	atomic<bool> stop {false};
	atomic<idx_t> mismatches {0};

	struct ReadFixture {
		idx_t off;
		idx_t len;
	};
	const array<ReadFixture, 5> FIXTURES = {{
	    {0, 4096},
	    {123, 8000},
	    {ExternalFileCache::DEFAULT_BLOCK_SIZE - 8500, 17000},
	    {FILE_SIZE - 1024, 1024},
	    {0, FILE_SIZE},
	}};

	vector<std::thread> threads;
	threads.reserve(READER_COUNT + SETTER_COUNT);

	for (idx_t r = 0; r < READER_COUNT; r++) {
		threads.emplace_back([&, r]() {
			auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
			                           FileFlags::FILE_FLAGS_READ);
			idx_t i = r;
			while (!stop.load()) {
				const auto &fx = FIXTURES[i % FIXTURES.size()];
				if (ReadFull(*handle, fx.len, fx.off) != content.substr(fx.off, fx.len)) {
					mismatches.fetch_add(1);
				}
				i++;
			}
		});
	}

	for (idx_t s = 0; s < SETTER_COUNT; s++) {
		threads.emplace_back([&, s]() {
			Connection con(db);
			idx_t i = s;
			while (!stop.load()) {
				con.Query(StringUtil::Format("SET enable_external_file_cache=%s", i % 2 == 0 ? "false" : "true"));
				i++;
			}
		});
	}

	// Run the set and read for a while.
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	stop.store(true);
	for (auto &t : threads) {
		t.join();
	}
	REQUIRE(mismatches.load() == 0);

	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache=true"));
	auto &cache = db_instance.GetExternalFileCache();
	idx_t total_cached_bytes = 0;
	for (auto &info : cache.GetCachedFileInformation()) {
		REQUIRE(info.location + info.nr_bytes <= FILE_SIZE);
		total_cached_bytes += info.nr_bytes;
	}

	REQUIRE(total_cached_bytes <= FILE_SIZE);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*handle, FILE_SIZE) == content);
}

TEST_CASE("Disabling external file cache drops its blocks", "[external_file_cache]") {
	const bool keep_lazy_handle = GENERATE(false, true);
	auto tracking_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem cfs_bound(*tracking_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, db_instance);
	auto &cache = db_instance.GetExternalFileCache();
	Connection con(db);

	const auto content = MakeTestContent(ExternalFileCache::DEFAULT_BLOCK_SIZE);
	EFCTestFileGuard test_file("test_efc_disable_drops_blocks.bin", content);

	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, content.size()) == content);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);

	unique_ptr<CachingFileHandle> handle;
	if (keep_lazy_handle) {
		handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                      FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->GetFileSize() == content.size());
	}

	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache=false"));
	REQUIRE(CountCachedBlocks(cache) == 0);

	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache=true"));
	if (!handle) {
		handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                      FileFlags::FILE_FLAGS_READ);
	}
	REQUIRE(handle->GetFileSize() == content.size());
	REQUIRE(ReadFull(*handle, content.size()) == content);
	REQUIRE(CountCachedBlocks(cache) == 1);
}

TEST_CASE("A failed open leaves nothing in the cache", "[external_file_cache]") {
	auto tracking_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem cfs_bound(*tracking_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, db_instance);
	auto &cache = db_instance.GetExternalFileCache();

	const auto missing = TestCreatePath("test_efc_missing.bin");
	TestLocalFileSystem().TryRemoveFile(missing);
	REQUIRE_THROWS(cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(missing), FileFlags::FILE_FLAGS_READ));
	ExternalFileCacheFileInfo info;
	REQUIRE_FALSE(cache.TryGetFile(missing, info));

	const auto content = MakeTestContent(ExternalFileCache::DEFAULT_BLOCK_SIZE);
	EFCTestFileGuard test_file("test_efc_missing.bin", content);
	auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(missing), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*handle, content.size()) == content);
	REQUIRE(cache.TryGetFile(missing, info));
	REQUIRE(CountCachedBlocks(cache) == 1);
}

TEST_CASE("File with freshness deadline but no validators is cached and reused", "[external_file_cache]") {
	auto fresh_fs = make_uniq<FreshnessOnlyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(BLOCK_SIZE, 'A');
	const string content_b(BLOCK_SIZE, 'B'); // same size as content_a
	EFCTestFileGuard test_file("test_efc_freshness_reuse.bin", content_a);

	BoundFileSystem cfs_bound(*fresh_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);

	// First read populates the cache.
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_a);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);
	ExternalFileCacheFileInfo info;
	REQUIRE(cache.TryGetFile(test_file.GetPath(), info));
	const auto original_valid_until = info.validation.cache_valid_until;

	// Overwrite with same-size content. Within the freshness deadline the cached content is still served,
	// because the file provides no validators to detect the change.
	WriteTestContent(test_file.GetPath(), content_b);
	fresh_fs->max_age_micros *= 2;
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_a);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);
	REQUIRE(cache.TryGetFile(test_file.GetPath(), info));
	REQUIRE(info.validation.cache_valid_until == original_valid_until);
}

TEST_CASE("NO_VALIDATION retains and enforces the initial freshness deadline", "[external_file_cache]") {
	auto fresh_fs = make_uniq<FreshnessOnlyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();

	const auto max_age_micros = fresh_fs->max_age_micros;
	fresh_fs->max_age_micros = SHORT_MAX_AGE_MICROS;

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(BLOCK_SIZE, 'A');
	const string content_b(BLOCK_SIZE, 'B');
	const string content_c(BLOCK_SIZE, 'C');
	EFCTestFileGuard test_file("test_efc_no_validation_freshness.bin", content_a);

	BoundFileSystem cfs_bound(*fresh_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_a);
	}

	const auto initial_deadline = timestamp_t(Timestamp::GetCurrentTimestamp().value + fresh_fs->max_age_micros);
	WaitPast(initial_deadline);
	ExternalFileCacheFileInfo info;
	REQUIRE_FALSE(cache.TryGetFile(test_file.GetPath(), info));

	fresh_fs->max_age_micros = max_age_micros;
	WriteTestContent(test_file.GetPath(), content_b);
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_b);
	}

	// Validate cache metadata.
	REQUIRE(cache.TryGetFile(test_file.GetPath(), info));
	REQUIRE(info.validation.cache_valid_until != nullopt);
	REQUIRE(*info.validation.cache_valid_until > initial_deadline);

	// The refreshed metadata allows the current file contents to be cached again.
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_b);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);

	// NO_VALIDATION reuses the refreshed cache while its new deadline is fresh.
	WriteTestContent(test_file.GetPath(), content_c);
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_b);
	}
}

TEST_CASE("File with freshness deadline is invalidated when the file size changes", "[external_file_cache]") {
	auto fresh_fs = make_uniq<FreshnessOnlyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(BLOCK_SIZE, 'A');
	const string content_b(BLOCK_SIZE * 2, 'B');
	EFCTestFileGuard test_file("test_efc_freshness_size_change.bin", content_a);

	BoundFileSystem cfs_bound(*fresh_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);

	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_a);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);

	// Overwrite with larger content: the size mismatch invalidates the cache despite the freshness deadline.
	WriteTestContent(test_file.GetPath(), content_b);
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->GetFileSize() == content_b.size());
		REQUIRE(ReadFull(*handle, content_b.size()) == content_b);
	}
	REQUIRE(TotalCachedBytes(cache) == content_b.size());
}

TEST_CASE("A file of another size is another version although its validators are the same", "[external_file_cache]") {
	const bool has_tag = GENERATE(true, false);
	const bool grows = GENERATE(true, false);
	UnchangedValidatorsFileSystem unchanged_fs(has_tag);
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();

	const string short_content(1000, 'A');
	const string long_content(ExternalFileCache::DEFAULT_BLOCK_SIZE + 500, 'B');
	const auto &before = grows ? short_content : long_content;
	const auto &after = grows ? long_content : short_content;
	EFCTestFileGuard test_file("test_efc_unchanged_validators.bin", before);

	BoundFileSystem cfs_bound(unchanged_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	const auto read_through_cache = [&](const string &content) {
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->GetFileSize() == content.size());
		REQUIRE(ReadFull(*handle, content.size()) == content);
		REQUIRE(TotalCachedBytes(cache) == content.size());
	};
	read_through_cache(before);
	TestLocalFileSystem().RemoveFile(test_file.GetPath());
	WriteTestContent(test_file.GetPath(), after);
	read_through_cache(after);
}

TEST_CASE("Cached Parquet metadata is that of one file size although the validators are the same",
          "[external_file_cache][parquet]") {
	const bool has_tag = GENERATE(true, false);
	DuckDB db = MakeCacheLocalFilesDB();
	FileSystem::GetFileSystem(*db.instance).RegisterSubSystem(make_uniq<UnchangedValidatorsFileSystem>(has_tag));
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET parquet_metadata_cache = true"));
	const auto path = TestCreatePath("test_efc_unchanged_validators.parquet");
	for (const int64_t rows : {10, 5000, 1000}) {
		TestLocalFileSystem().TryRemoveFile(path);
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT range AS i FROM range(" + to_string(rows) + ")) TO '" + path +
		                          "' (FORMAT parquet)"));
		auto result = con.Query("SELECT count(*), max(i) FROM read_parquet('" + path + "')");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(rows)}));
		REQUIRE(CHECK_COLUMN(result, 1, {Value::BIGINT(rows - 1)}));
	}
	TestLocalFileSystem().TryRemoveFile(path);
}

TEST_CASE("Cached Parquet metadata is that of the version its reader opens also without validation",
          "[external_file_cache][parquet]") {
	DuckDB db = MakeCacheLocalFilesDB();
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET parquet_metadata_cache = true"));
	REQUIRE_NO_FAIL(con.Query("SET validate_external_file_cache = 'NO_VALIDATION'"));
	const auto path = TestCreatePath("test_efc_unvalidated.parquet");
	for (const int64_t rows : {10, 5000, 1000}) {
		TestLocalFileSystem().TryRemoveFile(path);
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT range AS i FROM range(" + to_string(rows) + ")) TO '" + path +
		                          "' (FORMAT parquet)"));
		REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache = false"));
		REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache = true"));
		auto result = con.Query("SELECT count(*), sum(i)::BIGINT FROM read_parquet('" + path + "')");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(rows)}));
		REQUIRE(CHECK_COLUMN(result, 1, {Value::BIGINT(rows * (rows - 1) / 2)}));
	}
	TestLocalFileSystem().TryRemoveFile(path);
}

TEST_CASE("Waiting for a file that another session opens gives the CPU slot to other sessions",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("cache_local_files", true);
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("external_threads", Value::UBIGINT(0));
	DuckDB db(nullptr, &config);
	const auto content = MakeTestContent(1000);
	EFCTestFileGuard test_file("test_efc_held_open.bin", content);

	HeldOpenFileSystem held_fs;
	BoundFileSystem cfs_bound(held_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	const auto open = [&] {
		return cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                    FileFlags::FILE_FLAGS_READ);
	};
	REQUIRE(ReadFull(*open(), content.size()) == content);

	// the cache knows the file, so this handle opens it only when asked to
	const auto handle = open();
	held_fs.hold = true;
	atomic<idx_t> opened {0};
	const auto open_file = [&] {
		opened += handle->GetFileHandle() != nullptr;
	};
	REQUIRE(GivesSlotWhileWaiting(*db.instance, held_fs.opening, open_file, open_file));
	REQUIRE(opened.load() == 2);
}

TEST_CASE("The memory that reads pin counts as whole blocks of a cached file, each of them once",
          "[external_file_cache]") {
	DuckDB db = MakeCacheLocalFilesDB();
	Connection con(db);
	constexpr idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	EFCTestFileGuard test_file("test_efc_pinned_memory.bin", MakeTestContent(3 * BLOCK_SIZE + 1000));

	EFCTrackingFileSystem tracking_fs;
	BoundFileSystem cfs_bound(tracking_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);

	idx_t counted = 0;
	REQUIRE(handle->GetPinnedMemory(100, 8192, counted) == BLOCK_SIZE);
	REQUIRE(handle->GetPinnedMemory(10000, 8192, counted) == 0);
	REQUIRE(handle->GetPinnedMemory(BLOCK_SIZE - 10, 20, counted) == BLOCK_SIZE);
	REQUIRE(handle->GetPinnedMemory(2 * BLOCK_SIZE + 10, 0, counted) == 0);
	REQUIRE(handle->GetPinnedMemory(3 * BLOCK_SIZE + 10, 20, counted) == BufferManager::GetAllocSize(1000));
	counted = 0;
	REQUIRE(handle->GetPinnedMemory(BLOCK_SIZE - 10, BLOCK_SIZE + 20, counted) == 3 * BLOCK_SIZE);

	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache = false"));
	counted = 0;
	for (idx_t i = 0; i < 2; i++) {
		REQUIRE(handle->GetPinnedMemory(100, 8192, counted) ==
		        BufferManager::GetAllocSize(8192 + Storage::DEFAULT_BLOCK_HEADER_SIZE));
	}
}

TEST_CASE("The fetches of a cached local file tell how fast it is read", "[external_file_cache]") {
	DuckDB db = MakeCacheLocalFilesDB();
	Connection con(db);
	constexpr idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(BLOCK_SIZE)));
	const auto content = MakeTestContent(BLOCK_SIZE + 100);
	EFCTestFileGuard test_file("test_efc_throughput.bin", content);

	SlowReadFileSystem slow_fs;
	BoundFileSystem cfs_bound(slow_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	NetworkThroughputEstimate estimate;
	REQUIRE_FALSE(handle->TryGetNetworkThroughput(estimate));
	const auto start = std::chrono::steady_clock::now();
	REQUIRE(ReadFull(*handle, 100, BLOCK_SIZE) == content.substr(BLOCK_SIZE, 100));
	slow_fs.duration = 2 * (std::chrono::steady_clock::now() - start);
	REQUIRE(ReadFull(*handle, 100) == content.substr(0, 100));
	REQUIRE(slow_fs.TakeReads() == vector<FileRange> {{0, BLOCK_SIZE}, {BLOCK_SIZE, 100}});
	REQUIRE(handle->TryGetNetworkThroughput(estimate));
	REQUIRE(estimate.latency_seconds > 0);
	REQUIRE(estimate.bandwidth_bytes_per_s > 0);
}

TEST_CASE("Long-lived handle does not use cache after the freshness deadline", "[external_file_cache]") {
	auto fresh_fs = make_uniq<FreshnessOnlyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	fresh_fs->max_age_micros = SHORT_MAX_AGE_MICROS;

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(BLOCK_SIZE, 'A');
	const string content_b(BLOCK_SIZE, 'B');
	EFCTestFileGuard test_file("test_efc_freshness_long_lived_handle.bin", content_a);

	BoundFileSystem cfs_bound(*fresh_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
	                           FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_a);

	WaitPast(timestamp_t(Timestamp::GetCurrentTimestamp().value + fresh_fs->max_age_micros));
	WriteTestContent(test_file.GetPath(), content_b);
	REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_b);
}

TEST_CASE("Long-lived handle with validators stops using cache after the freshness deadline", "[external_file_cache]") {
	auto validating_fs = make_uniq<CachePolicyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(block_size, 'A');
	const string content_b(block_size, 'B');
	EFCTestFileGuard test_file("test_efc_validator_freshness_long_lived_handle.bin", content_a);

	BoundFileSystem cfs_bound(*validating_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, *db.instance);
	validating_fs->cache_valid_until = timestamp_t(Timestamp::GetCurrentTimestamp().value + SHORT_MAX_AGE_MICROS);
	auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
	                           FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*handle, block_size) == content_a);
	REQUIRE(validating_fs->stats_count == 1);

	WaitPast(validating_fs->cache_valid_until);
	WriteTestContent(test_file.GetPath(), content_b);

	REQUIRE(ReadFull(*handle, block_size) == content_b);
	REQUIRE(validating_fs->stats_count == 1);
}

TEST_CASE("An earlier freshness deadline in the response to a fetch ends the reuse of the cached file sooner",
          "[external_file_cache]") {
	auto policy_fs = make_uniq<CachePolicyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t size = 40 * block_size;
	const string content_a(size, 'A');
	const string content_b(size, 'B');
	EFCTestFileGuard test_file("test_efc_earlier_deadline.bin", content_a);
	BoundFileSystem cfs_bound(*policy_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);

	const auto late = timestamp_t(Timestamp::GetCurrentTimestamp().value + 3600LL * 1000 * 1000);
	policy_fs->cache_valid_until = late;
	auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
	                           FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*handle, block_size) == content_a.substr(0, block_size));
	ExternalFileCacheFileInfo info;
	REQUIRE(cache.TryGetFile(test_file.GetPath(), info));
	REQUIRE(info.validation.cache_valid_until == late);

	const auto earlier = timestamp_t(late.value - 60LL * 1000 * 1000);
	policy_fs->cache_valid_until = earlier;
	REQUIRE(ReadFull(*handle, block_size, size - block_size) == content_a.substr(size - block_size));
	REQUIRE(cache.TryGetFile(test_file.GetPath(), info));
	REQUIRE(info.validation.cache_valid_until == earlier);

	policy_fs->cache_valid_until = late;
	REQUIRE(ReadFull(*handle, block_size, block_size) == content_a.substr(block_size, block_size));
	REQUIRE(cache.TryGetFile(test_file.GetPath(), info));
	REQUIRE(info.validation.cache_valid_until == earlier);

	const auto soon = timestamp_t(Timestamp::GetCurrentTimestamp().value + SHORT_MAX_AGE_MICROS);
	policy_fs->cache_valid_until = soon;
	REQUIRE(ReadFull(*handle, block_size, 20 * block_size) == content_a.substr(20 * block_size, block_size));
	WaitPast(soon);
	WriteTestContent(test_file.GetPath(), content_b);
	REQUIRE(ReadFull(*handle, block_size) == content_b.substr(0, block_size));
	REQUIRE_FALSE(cache.TryGetFile(test_file.GetPath(), info));
}

TEST_CASE("File marked as not cacheable does not retain cached blocks", "[external_file_cache]") {
	auto policy_fs = make_uniq<CachePolicyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(block_size, 'A');
	const string content_b(block_size, 'B');
	EFCTestFileGuard test_file("test_efc_no_store.bin", content_a);
	BoundFileSystem cfs_bound(*policy_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);

	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, block_size) == content_a);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);

	WriteTestContent(test_file.GetPath(), content_b);
	policy_fs->cache_valid_until = timestamp_t::ninfinity();
	policy_fs->version_tag = "v2";
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, block_size) == content_b);
	}
	REQUIRE(CountCachedBlocks(cache) == 0);
}

TEST_CASE("Explicit cache reuse prohibition is honored under NO_VALIDATION", "[external_file_cache]") {
	auto policy_fs = make_uniq<CachePolicyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();
	policy_fs->cache_valid_until = timestamp_t::ninfinity();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(block_size, 'A');
	const string content_b(block_size, 'B');
	EFCTestFileGuard test_file("test_efc_no_reuse_no_validation.bin", content_a);
	BoundFileSystem cfs_bound(*policy_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);

	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, block_size) == content_a);
	}
	REQUIRE(CountCachedBlocks(cache) == 0);

	WriteTestContent(test_file.GetPath(), content_b);
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, block_size) == content_b);
	}
	REQUIRE(CountCachedBlocks(cache) == 0);
}

TEST_CASE("Expired freshness deadline is not served from cache", "[external_file_cache]") {
	auto fresh_fs = make_uniq<FreshnessOnlyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	fresh_fs->max_age_micros = -1000000; // deadline is always in the past

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(BLOCK_SIZE, 'A');
	const string content_b(BLOCK_SIZE, 'B'); // same size as content_a
	EFCTestFileGuard test_file("test_efc_freshness_expired.bin", content_a);

	BoundFileSystem cfs_bound(*fresh_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);

	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_a);
	}

	// Overwrite with same-size content: the expired deadline prevents serving stale cached data.
	WriteTestContent(test_file.GetPath(), content_b);
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_b);
	}
}

TEST_CASE("Cache-only reads do not undo a renewed freshness deadline", "[external_file_cache]") {
	CachePolicyFileSystem fs;
	DuckDB db = MakeCacheLocalFilesDB();
	BoundFileSystem bound(fs, db.instance->GetContext());
	CachingFileSystem cfs(bound, *db.instance);
	const string content(4096, 'x');
	EFCTestFileGuard file("test_efc_renewed_deadline.bin", content);
	fs.cache_valid_until = timestamp_t(Timestamp::GetCurrentTimestamp().value + 60LL * 1000000);
	auto initial =
	    cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*initial, content.size()) == content);
	auto lazy =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);

	fs.cache_valid_until = timestamp_t(fs.cache_valid_until.value + 60LL * 1000000);
	auto renewed =
	    cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*renewed, content.size()) == content);
	REQUIRE(lazy->TryReadResident(content.size(), 0));
	REQUIRE(ReadFull(*lazy, content.size()) == content);
	ExternalFileCacheFileInfo info;
	REQUIRE(db.instance->GetExternalFileCache().TryGetFile(file.GetPath(), info));
	REQUIRE(info.validation.cache_valid_until == optional<timestamp_t>(fs.cache_valid_until));
	REQUIRE(fs.stats_count == 2);
}

TEST_CASE("A revalidated file stays cached past the freshness deadline of its first open", "[external_file_cache]") {
	CachePolicyFileSystem fs;
	DuckDB db = MakeCacheLocalFilesDB();
	BoundFileSystem bound(fs, db.instance->GetContext());
	CachingFileSystem cfs(bound, *db.instance);
	const string content(4096, 'x');
	EFCTestFileGuard file("test_efc_revalidated.bin", content);
	const auto first_deadline = timestamp_t(Timestamp::GetCurrentTimestamp().value + SHORT_MAX_AGE_MICROS);
	fs.cache_valid_until = first_deadline;
	{
		auto initial = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(file.GetPath()),
		                            FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*initial, content.size()) == content);
	}

	fs.cache_valid_until = timestamp_t(first_deadline.value + 60LL * 1000000);
	auto renewed =
	    cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*renewed, content.size()) == content);
	WaitPast(first_deadline);
	fs.TakeReads();
	REQUIRE(renewed->TryReadResident(content.size(), 0));
	REQUIRE(ReadFull(*renewed, content.size()) == content);
	REQUIRE(fs.TakeReads().empty());
}

TEST_CASE("A handle of an earlier open leaves a renewed or replaced version alone", "[external_file_cache]") {
	const bool change_version = GENERATE(false, true);
	CachePolicyFileSystem fs;
	DuckDB db = MakeCacheLocalFilesDB();
	BoundFileSystem bound(fs, db.instance->GetContext());
	CachingFileSystem cfs(bound, *db.instance);
	const string content(4096, 'x');
	EFCTestFileGuard file("test_efc_earlier_handle.bin", content);
	fs.cache_valid_until = timestamp_t(Timestamp::GetCurrentTimestamp().value + 60LL * 1000000);
	auto initial =
	    cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*initial, content.size()) == content);

	fs.cache_valid_until = timestamp_t(fs.cache_valid_until.value + 60LL * 1000000);
	if (change_version) {
		fs.version_tag = "v2";
	}
	auto renewed =
	    cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	REQUIRE(ReadFull(*renewed, content.size()) == content);
	REQUIRE(renewed->TryReadResident(content.size(), 0));
	REQUIRE(bool(initial->TryReadResident(content.size(), 0)) == !change_version);

	fs.TakeReads();
	REQUIRE(ReadFull(*initial, content.size()) == content);
	REQUIRE(fs.TakeReads().size() == (change_version ? 1 : 0));
	auto &cache = db.instance->GetExternalFileCache();
	ExternalFileCacheFileInfo info;
	REQUIRE(cache.TryGetFile(file.GetPath(), info));
	REQUIRE(info.validation.version_tag == fs.version_tag);
	REQUIRE(info.validation.cache_valid_until == optional<timestamp_t>(fs.cache_valid_until));
	REQUIRE(CountCachedBlocks(cache) == 1);
	REQUIRE(fs.stats_count == 2);
}

TEST_CASE("Waiter on a loading block refetches when the response prohibits sharing", "[external_file_cache]") {
	auto policy_fs = make_uniq<BlockingCachePolicyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content(block_size, 'A');
	EFCTestFileGuard test_file("test_efc_loading_waiter.bin", content);
	BoundFileSystem cfs_bound(*policy_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);

	// Open both handles while the policy still allows sharing.
	auto handle_a = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
	                             FileFlags::FILE_FLAGS_READ);
	auto handle_b = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
	                             FileFlags::FILE_FLAGS_READ);

	// Content responses prohibit reuse, and hang until released.
	policy_fs->cache_valid_until = timestamp_t::ninfinity();
	policy_fs->BlockReads();

	string result_a;
	string result_b;
	std::thread reader_a([&]() { result_a = ReadFull(*handle_a, block_size); });
	// Once reader A's fetch is in flight, the block is LOADING, so reader B waits on it.
	policy_fs->WaitForReadCount(1);
	const bool resident_while_loading = bool(handle_b->TryReadResident(block_size, 0));

	annotated_mutex reader_b_lock;
	bool reader_b_is_started = false;
	std::thread reader_b([&]() {
		{
			annotated_lock_guard<annotated_mutex> guard(reader_b_lock);
			reader_b_is_started = true;
		}
		result_b = ReadFull(*handle_b, block_size);
	});
	{
		annotated_lock_guard<annotated_mutex> guard(reader_b_lock);
		reader_b_lock.Await(absl::Condition(&reader_b_is_started));
	}
	policy_fs->ReleaseReads();

	reader_a.join();
	reader_b.join();
	REQUIRE_FALSE(resident_while_loading);
	REQUIRE(result_a == content);
	REQUIRE(result_b == content);
	// Reader B must not consume reader A's response: each reader issues its own request.
	REQUIRE(policy_fs->GetReadCount() == 2);
	REQUIRE(CountCachedBlocks(cache) == 0);
}

TEST_CASE("A block held by an in-flight read stays in memory and is fetched once", "[external_file_cache]") {
	auto blocking_fs = make_uniq<LocationBlockingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	Connection con(db);
	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(BLOCK_SIZE)));

	auto content = MakeTestContent(BLOCK_SIZE * 3);
	EFCTestFileGuard test_file("test_efc_held_block.bin", content);
	BoundFileSystem cfs_bound(*blocking_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	auto handle_a =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	auto handle_b =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);

	REQUIRE(ReadFull(*handle_b, 100, BLOCK_SIZE) == content.substr(BLOCK_SIZE, 100));
	REQUIRE(blocking_fs->TakeReads() == vector<FileRange> {{BLOCK_SIZE, BLOCK_SIZE}});

	blocking_fs->BlockReadsAt(0);
	string result_a;
	std::thread reader_a([&]() { result_a = ReadFull(*handle_a, BLOCK_SIZE + 100); });
	blocking_fs->WaitForBlockedRead();
	const bool resident_while_loading = bool(handle_a->TryReadResident(BLOCK_SIZE + 100, 0));
	auto &buffer_pool = db.instance->GetBufferPool();
	bool evicted = true;
	try {
		buffer_pool.SetLimit(db.instance->GetContext(), buffer_pool.GetUsedMemory() - BLOCK_SIZE / 2, "");
	} catch (const OutOfMemoryException &) {
		evicted = false;
	}
	auto result_b = ReadFull(*handle_b, 100, BLOCK_SIZE);
	blocking_fs->ReleaseReads();
	reader_a.join();

	REQUIRE_FALSE(resident_while_loading);
	REQUIRE_FALSE(evicted);
	REQUIRE(result_a == content.substr(0, BLOCK_SIZE + 100));
	REQUIRE(result_b == content.substr(BLOCK_SIZE, 100));
	REQUIRE(blocking_fs->TakeReads() == vector<FileRange> {{0, BLOCK_SIZE}});
}

TEST_CASE("Content response can prohibit cache reuse", "[external_file_cache]") {
	auto policy_fs = make_uniq<CachePolicyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(block_size, 'A');
	const string content_b(block_size, 'B');
	EFCTestFileGuard test_file("test_efc_content_policy.bin", content_a);
	BoundFileSystem cfs_bound(*policy_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);

	auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
	                           FileFlags::FILE_FLAGS_READ);
	// Cache validation expiration is found after a successful open.
	policy_fs->cache_valid_until = timestamp_t::ninfinity();
	REQUIRE(ReadFull(*handle, block_size) == content_a);
	REQUIRE(CountCachedBlocks(cache) == 0);

	WriteTestContent(test_file.GetPath(), content_b);
	REQUIRE(ReadFull(*handle, block_size) == content_b);
	REQUIRE(CountCachedBlocks(cache) == 0);
}

TEST_CASE("No-metadata file is not cached and always returns fresh content", "[external_file_cache]") {
	auto no_meta_fs = make_uniq<EFCNoMetadataFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &cache = db_instance.GetExternalFileCache();

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(BLOCK_SIZE, 'A');
	const string content_b(BLOCK_SIZE * 2, 'B');
	EFCTestFileGuard test_file("test_efc_no_metadata.bin", content_a);

	BoundFileSystem cfs_bound(*no_meta_fs, db.instance->GetContext());

	CachingFileSystem cfs(cfs_bound, db_instance);

	// First read: data is fetched from source.  No blocks should be stored in the cache.
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->GetFileSize() == content_a.size());
		REQUIRE(ReadFull(*handle, BLOCK_SIZE) == content_a);
	}
	REQUIRE(CountCachedBlocks(cache) == 0);

	// Overwrite the file with larger content.
	WriteTestContent(test_file.GetPath(), content_b);

	// Second read: file size and content must reflect the new version, not the cached one.
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->GetFileSize() == content_b.size());
		REQUIRE(ReadFull(*handle, content_b.size()) == content_b);
	}
	REQUIRE(CountCachedBlocks(cache) == 0);
}

TEST_CASE("Dropping cache blocks preserves existing readers", "[external_file_cache]") {
	auto policy_fs = make_uniq<CachePolicyFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();

	const idx_t block_size = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const string content_a(block_size, 'A');
	const string content_b(block_size, 'B');
	EFCTestFileGuard test_file("test_efc_drop_blocks.bin", content_a);
	BoundFileSystem cfs_bound(*policy_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);

	auto reader = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
	                           FileFlags::FILE_FLAGS_READ);
	auto group = reader->Read(block_size, 0);

	WriteTestContent(test_file.GetPath(), content_b);
	policy_fs->version_tag = "v2";

	// Future readers receive fresh blocks
	{
		auto handle = cfs.OpenFile(db.instance->GetContext(), MakeValidatingOpenFileInfo(test_file.GetPath()),
		                           FileFlags::FILE_FLAGS_READ);
		REQUIRE(ReadFull(*handle, block_size) == content_b);
	}
	REQUIRE(CountCachedBlocks(cache) == 1);

	// Existing readers retain the blocks they hold
	string held(block_size, '\0');
	group.CopyTo(reinterpret_cast<data_ptr_t>(&held[0]), block_size);
	REQUIRE(held == content_a);
}

namespace {

constexpr idx_t BLOCK = ExternalFileCache::DEFAULT_BLOCK_SIZE;
constexpr idx_t PIECE_SIZE = 4ULL * 1024ULL * 1024ULL;

constexpr idx_t BlockCountOf(idx_t size) {
	return (size + BLOCK - 1) / BLOCK;
}

constexpr idx_t PIECE_BLOCKS = BlockCountOf(PIECE_SIZE);
constexpr idx_t REQUEST_BLOCKS = BlockCountOf(ExternalFileCache::MAX_REQUEST);

uint8_t ExpectedByte(idx_t offset) {
	return static_cast<uint8_t>((offset * 31 + offset / BLOCK * 7) & 0xFF);
}

class CountingSourceFileSystem : public LocalFileSystem {
public:
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		absl::Duration delay;
		{
			annotated_lock_guard<annotated_mutex> guard(lock);
			reads.emplace_back(location, NumericCast<idx_t>(nr_bytes));
			auto released = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
				return !hold || released_reads.contains(location);
			};
			lock.Await(absl::Condition(&released));
			if (failures > 0) {
				failures--;
				throw IOException("injected read failure");
			}
			delay = latency + absl::Seconds(bandwidth > 0 ? double(nr_bytes) / bandwidth : 0);
		}
		absl::SleepFor(delay);
		LocalFileSystem::Read(handle, buffer, nr_bytes, location);
	}
	void ReadScattered(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location) override {
		BaseFileSystem::ReadScattered(handle, targets, location);
	}
	void ReadStreamed(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location,
	                  FileReadProgress &progress) override {
		bool streamed;
		{
			annotated_lock_guard<annotated_mutex> guard(lock);
			streamed = streams;
			if (streamed) {
				reads.emplace_back(location, FileReadTarget::TotalSize(targets));
			}
		}
		if (!streamed) {
			BaseFileSystem::ReadStreamed(handle, targets, location, progress);
			return;
		}
		for (idx_t i = 0; i < targets.size(); i++) {
			{
				annotated_lock_guard<annotated_mutex> guard(lock);
				auto let_in = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
					return arrived > i;
				};
				lock.Await(absl::Condition(&let_in));
				if (failures > 0) {
					failures--;
					throw IOException("injected read failure");
				}
			}
			if (targets[i].data) {
				LocalFileSystem::Read(handle, targets[i].data, NumericCast<int64_t>(targets[i].size), location);
			}
			location += targets[i].size;
			progress.Filled(i + 1);
		}
	}

	//! Makes a request arrive target by target, as the body of a response does: its first [count] targets are let
	//! in, the next one waits
	void Arrive(idx_t count) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		streams = true;
		arrived = count;
	}

	//! Makes every read take [latency_p] plus the time its bytes take at [bandwidth_p] bytes per second, as one request
	//! to an object store does
	void Throttle(absl::Duration latency_p, double bandwidth_p) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		latency = latency_p;
		bandwidth = bandwidth_p;
	}

	idx_t ReadCount() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		return reads.size();
	}

	void AwaitReads(idx_t count) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		auto arrived = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
			return reads.size() >= count;
		};
		lock.Await(absl::Condition(&arrived));
	}

	//! Whether [count] reads arrive within [timeout]
	bool AwaitReadsFor(idx_t count, absl::Duration timeout) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		auto arrived = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
			return reads.size() >= count;
		};
		return lock.AwaitWithTimeout(absl::Condition(&arrived), timeout);
	}

	//! Lets the read at [location] go while the others are held
	void ReleaseRead(idx_t location) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		released_reads.insert(location);
	}

	vector<pair<idx_t, idx_t>> TakeReads() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		return std::move(reads);
	}

	void Fail(idx_t count) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		failures = count;
	}

	void Hold(bool value) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		hold = value;
	}

	optional<timestamp_t> GetCacheValidUntil(FileHandle &handle) override {
		annotated_lock_guard<annotated_mutex> guard(lock);
		if (no_store) {
			return timestamp_t::ninfinity();
		}
		return optional<timestamp_t>();
	}

	void NoStore(bool value) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		no_store = value;
	}

	annotated_mutex lock;
	vector<pair<idx_t, idx_t>> reads DUCKDB_GUARDED_BY(lock);
	idx_t failures DUCKDB_GUARDED_BY(lock) = 0;
	bool hold DUCKDB_GUARDED_BY(lock) = false;
	unordered_set<idx_t> released_reads DUCKDB_GUARDED_BY(lock);
	bool no_store DUCKDB_GUARDED_BY(lock) = false;
	absl::Duration latency DUCKDB_GUARDED_BY(lock) = absl::ZeroDuration();
	double bandwidth DUCKDB_GUARDED_BY(lock) = 0;
	bool streams DUCKDB_GUARDED_BY(lock) = false;
	idx_t arrived DUCKDB_GUARDED_BY(lock) = 0;
};

class TestFile {
public:
	TestFile(const string &name, idx_t size) : path(TestCreatePath(name)) {
		auto handle =
		    TestLocalFileSystem().OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		vector<uint8_t> data(size);
		for (idx_t i = 0; i < size; i++) {
			data[i] = ExpectedByte(i);
		}
		handle->Write(TestServicesContext(), data.data(), size, 0);
		handle->Sync();
	}
	~TestFile() {
		TestLocalFileSystem().TryRemoveFile(path);
	}

	shared_ptr<InputFile> Open(ExternalFileCache &cache, CountingSourceFileSystem &fs, const string &version = "v1",
	                           bool on_disk = false) const {
		shared_ptr<FileHandle> handle = fs.OpenFile(TestServicesContext(), path,
		                                            FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);
		ExternalFileCacheFileInfo info;
		info.validation.file_size = handle->GetFileSize();
		info.validation.version_tag = version;
		info.on_disk = on_disk;
		return cache.OpenFile(path, info, true, std::move(handle));
	}

	const string path;
};

//! Appends [blocks] blocks to the unbacked [file], block b filled with the byte fill(b)
template <class FILL>
void AppendBlocks(const shared_ptr<InputFile> &file, idx_t blocks, FILL &&fill) {
	ExternalFileCacheAppender appender(file);
	vector<data_t> bytes(BLOCK);
	for (idx_t block = 0; block < blocks; block++) {
		memset(bytes.data(), int(fill(block)), BLOCK);
		appender.Append(bytes.data(), BLOCK);
	}
	appender.Finish();
}

//! Whether the [size] bytes at [data] are the bytes of the file from [offset] on
bool HoldsExpectedBytesAt(const_data_ptr_t data, idx_t size, idx_t offset) {
	for (idx_t i = 0; i < size; i++) {
		if (data[i] != ExpectedByte(offset + i)) {
			return false;
		}
	}
	return true;
}

//! Whether [pin] holds the bytes of the file from [offset] on
bool HoldsExpectedBytesAt(const FilePin &pin, idx_t offset) {
	return HoldsExpectedBytesAt(pin.Ptr(), pin.Size(), offset);
}

//! The value the bytes of the file hold at [offset]
template <class T>
T ExpectedValue(idx_t offset) {
	data_t bytes[sizeof(T)];
	for (idx_t i = 0; i < sizeof(T); i++) {
		bytes[i] = ExpectedByte(offset + i);
	}
	return Load<T>(bytes);
}

bool HoldsExpectedBytes(const FilePin &pin, idx_t block) {
	return HoldsExpectedBytesAt(pin, block * BLOCK);
}

//! Starts fetching every missing block of [offset, offset + size)
void PrefetchNeeded(ExternalFileCache &cache, InputFile &file, idx_t offset, idx_t size) {
	FileRange range {offset, size};
	cache.Prefetch(file, std::span(&range, 1), ExternalFileCachePrefetch::NEED);
}

constexpr idx_t BURST_PIECES = ExternalFileCache::MAX_BURST / PIECE_SIZE;
constexpr idx_t BURST_ROOM = 8 * BLOCK;
constexpr idx_t WAITING_PIECES = 4;
constexpr idx_t WAITING_END = (BURST_PIECES + WAITING_PIECES) * PIECE_SIZE;

bool FillBurst(ExternalFileCache &cache, InputFile &file, CountingSourceFileSystem &fs) {
	constexpr idx_t LAST_PIECE = (BURST_PIECES - 1) * PIECE_SIZE;
	fs.Hold(true);
	PrefetchNeeded(cache, file, 0, LAST_PIECE);
	PrefetchNeeded(cache, file, LAST_PIECE, PIECE_SIZE - BURST_ROOM);
	fs.AwaitReads(BURST_PIECES);
	PrefetchNeeded(cache, file, BURST_PIECES * PIECE_SIZE, WAITING_PIECES * PIECE_SIZE);
	return !fs.AwaitReadsFor(BURST_PIECES + 1, absl::Milliseconds(200));
}

//! A flag one task sets and another awaits
class Signal {
public:
	void Set() {
		annotated_lock_guard<annotated_mutex> guard(lock);
		set = true;
	}
	//! Whether the flag is set within [timeout]
	bool AwaitFor(absl::Duration timeout) {
		annotated_lock_guard<annotated_mutex> guard(lock);
		auto is_set = [&]() DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
			return set;
		};
		return lock.AwaitWithTimeout(absl::Condition(&is_set), timeout);
	}

private:
	annotated_mutex lock;
	bool set DUCKDB_GUARDED_BY(lock) = false;
};

//! The files in [directory] whose names end in [suffix]
idx_t CountFiles(const string &directory, const string &suffix) {
	auto &local = TestLocalFileSystem();
	if (!local.DirectoryExists(directory)) {
		return 0;
	}
	idx_t count = 0;
	local.ListFiles(directory, [&](const string &name, bool is_directory) {
		if (!is_directory && StringUtil::EndsWith(name, suffix)) {
			count++;
		}
	});
	return count;
}

//! Gives the buffer pool of [config] room for [blocks] cache blocks, evicting to [temporary_directory], or nowhere
//! when it is empty
void LimitMemory(DBConfig &config, idx_t blocks, const string &temporary_directory) {
	config.options.maximum_memory = blocks * BLOCK;
	config.options.temporary_directory = temporary_directory;
	config.options.use_temporary_directory = !temporary_directory.empty();
}

//! What a read past the end of a file or of its bytes throws
auto PastEnd() {
	return ExceptionMatches(ExceptionType::DATA_CORRUPTION, Catch::Contains("Read past the end of"));
}

} // namespace

TEST_CASE("External file cache pins hold the bytes of their block", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_pins.bin", 5 * BLOCK + 1000);
	auto cached = file.Open(cache, fs);

	REQUIRE(BlockCountOf(cached->GetSize()) == 6);
	for (idx_t block = 0; block < 6; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(pin.Size() == (block == 5 ? 1000 : BLOCK));
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	REQUIRE(fs.ReadCount() == 6);

	for (idx_t block = 0; block < 6; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	REQUIRE(fs.ReadCount() == 6);
}

TEST_CASE("External file cache reads of no bytes take nothing", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_no_bytes.bin", 3 * BLOCK);
	auto cached = file.Open(cache, fs);
	REQUIRE(cache.PinRange(*cached, BLOCK, 0).empty());
	const auto none = cached->PinCopy(BLOCK, 0);
	REQUIRE(!none.IsValid());
	REQUIRE(none.Size() == 0);
	REQUIRE_THROWS_MATCHES(cached->PinCopy(2 * BLOCK, BLOCK + 1), std::exception, PastEnd());
	REQUIRE(fs.ReadCount() == 0);

	auto memory = cache.CreateUnbackedFile("memory://no_bytes/file");
	{
		ExternalFileCacheAppender appender(memory);
		appender.Commit(0);
		REQUIRE(appender.Size() == 0);
	}
	AppendBlocks(memory, 2, [](idx_t block) { return block + 1; });
	REQUIRE(cache.Pin(*memory, 1).Ptr()[0] == 2);
}

TEST_CASE("External file cache pins a byte range in one piece", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_pin_bytes.bin", 5 * BLOCK + 1000);
	auto cached = file.Open(cache, fs);

	const auto holds = [](const FilePin &pin, idx_t offset) {
		for (idx_t i = 0; i < pin.Size(); i++) {
			if (pin.Ptr()[i] != ExpectedByte(offset + i)) {
				return false;
			}
		}
		return true;
	};
	auto inside = cache.PinBytes(*cached, BLOCK + 100, 1000);
	REQUIRE(inside.Size() == 1000);
	REQUIRE(holds(inside, BLOCK + 100));
	auto block = cache.Pin(*cached, 1);
	REQUIRE(inside.Ptr() == block.Ptr() + 100);

	auto across = cache.PinBytes(*cached, 2 * BLOCK - 16, 2 * BLOCK + 32);
	REQUIRE(across.Size() == 2 * BLOCK + 32);
	REQUIRE(holds(across, 2 * BLOCK - 16));

	auto tail = cache.PinBytes(*cached, 5 * BLOCK + 900, 100);
	REQUIRE(tail.Size() == 100);
	REQUIRE(holds(tail, 5 * BLOCK + 900));
}

TEST_CASE("External file cache keeps one copy of bytes that lie in several blocks for all their readers",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_copies");
	DBConfig config;
	LimitMemory(config, 16, directory);
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_spill_size = 0"));
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_copies.bin", 40 * BLOCK);
	auto cached = file.Open(cache, fs);
	constexpr idx_t SHORT = BLOCK - 100;
	constexpr idx_t LONG = 4 * BLOCK + 8;
	constexpr idx_t LONG_SIZE = 2 * BLOCK;

	// less than a block comes through the blocks its neighbours share, in one request
	const_data_ptr_t copied;
	{
		auto first = cached->PinCopy(SHORT, 300);
		auto second = cached->PinCopy(SHORT, 300);
		REQUIRE(first.Size() == 300);
		REQUIRE(HoldsExpectedBytesAt(first, SHORT));
		REQUIRE(first.Ptr() == second.Ptr());
		copied = first.Ptr();
	}
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{0, 2 * BLOCK}});
	REQUIRE(cached->PinCopy(SHORT, 300).Ptr() == copied);

	// a pin of bytes read again and again is in place in one block, the shared copy in several, and its own copy
	// when the bytes are few
	{
		const InputFileReader reader(*cached);
		auto inside = reader.PinShared(BLOCK + 100, 8192);
		REQUIRE(inside.Ptr() == cache.Pin(*cached, 1).Ptr() + 100);
		auto across = reader.PinShared(2 * BLOCK - 4096, 8192);
		REQUIRE(HoldsExpectedBytesAt(across, 2 * BLOCK - 4096));
		REQUIRE(across.Ptr() == cached->PinCopy(2 * BLOCK - 4096, 8192).Ptr());
		auto few = reader.PinShared(2 * BLOCK - 100, 300);
		REQUIRE(HoldsExpectedBytesAt(few, 2 * BLOCK - 100));
		REQUIRE(few.Ptr() != reader.PinShared(2 * BLOCK - 100, 300).Ptr());
	}
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{2 * BLOCK, BLOCK}});

	// of the blocks a copy came from, the ones it covers leave first, and nothing asks for them again while the copy
	// is there
	auto &buffers = BufferManager::GetBufferManager(*db.instance);
	const auto limit = buffers.GetMaxMemory();
	{
		auto kept = cached->PinCopy(LONG, LONG_SIZE);
		REQUIRE(HoldsExpectedBytesAt(kept, LONG));
		REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{4 * BLOCK, 3 * BLOCK}});
		buffers.SetMemoryLimit(buffers.GetUsedMemory() - BLOCK);
		buffers.SetMemoryLimit(limit);
	}
	REQUIRE(!cache.IsCached(*cached, 5 * BLOCK, BLOCK));
	REQUIRE(cache.IsCached(*cached, 4 * BLOCK, BLOCK));
	REQUIRE(cache.IsHeld(*cached, LONG, LONG_SIZE));
	REQUIRE(cached->IsResident(LONG, LONG_SIZE));
	REQUIRE(cached->Warm(LONG, LONG_SIZE) == LONG_SIZE);
	REQUIRE(!cached->Hint(LONG, LONG_SIZE));
	cached->Prefetch(LONG, LONG_SIZE);
	FileRange ranges[] = {{39 * BLOCK, BLOCK}, {LONG, LONG_SIZE}};
	cached->Prefetch(ranges);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 39), 39));
	REQUIRE(HoldsExpectedBytesAt(cached->PinCopy(LONG, LONG_SIZE), LONG));
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{39 * BLOCK, BLOCK}});
	// neither do hinted ranges, also when the bytes next to the copy are hinted with it
	FileRange hinted[] = {{LONG, LONG_SIZE}, {LONG + LONG_SIZE, 8 * BLOCK - LONG - LONG_SIZE}};
	cached->Hint(hinted);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 7), 7));
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{7 * BLOCK, BLOCK}});

	// a copy no one pins leaves memory before any block of the file does, and is made again from the blocks
	buffers.SetMemoryLimit(buffers.GetUsedMemory() - BLOCK);
	buffers.SetMemoryLimit(limit);
	REQUIRE(!cache.IsHeld(*cached, LONG, LONG_SIZE));
	REQUIRE(cache.IsCached(*cached, 4 * BLOCK, BLOCK));
	REQUIRE(cache.IsCached(*cached, 39 * BLOCK, BLOCK));
	REQUIRE(HoldsExpectedBytesAt(cached->PinCopy(LONG, LONG_SIZE), LONG));
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{5 * BLOCK, BLOCK}});

	// switching the cache off drops the copies with the blocks; a pin taken before keeps its bytes
	auto held = cached->PinCopy(LONG, LONG_SIZE);
	cache.SetEnabled(false);
	cache.SetEnabled(true);
	REQUIRE(HoldsExpectedBytesAt(held, LONG));
	REQUIRE(!cache.IsHeld(*cached, LONG, LONG_SIZE));
	{
		auto again = cached->PinCopy(LONG, LONG_SIZE);
		REQUIRE(HoldsExpectedBytesAt(again, LONG));
		REQUIRE(again.Ptr() != held.Ptr());
		REQUIRE(again.Ptr() == cached->PinCopy(LONG, LONG_SIZE).Ptr());
	}
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{4 * BLOCK, 3 * BLOCK}});

	// readers that ask for the same bytes at once, before their copy is made, get the one copy from one request
	constexpr idx_t TOGETHER = 20 * BLOCK + 8;
	{
		constexpr idx_t READERS = 8;
		vector<FilePin> pins(READERS);
		vector<std::thread> threads;
		threads.reserve(READERS);
		for (idx_t i = 0; i < READERS; i++) {
			threads.emplace_back([&, i]() { pins[i] = cached->PinCopy(TOGETHER, LONG_SIZE); });
		}
		for (auto &thread : threads) {
			thread.join();
		}
		for (auto &pin : pins) {
			REQUIRE(HoldsExpectedBytesAt(pin, TOGETHER));
			REQUIRE(pin.Ptr() == pins[0].Ptr());
		}
	}
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{20 * BLOCK, 3 * BLOCK}});

	// a response that forbids reuse leaves no copy behind: each reader's copy is its own
	constexpr idx_t FORBIDDEN = 10 * BLOCK + 8;
	fs.NoStore(true);
	{
		auto first = cached->PinCopy(FORBIDDEN, LONG_SIZE);
		auto second = cached->PinCopy(FORBIDDEN, LONG_SIZE);
		REQUIRE(HoldsExpectedBytesAt(first, FORBIDDEN));
		REQUIRE(HoldsExpectedBytesAt(second, FORBIDDEN));
		REQUIRE(first.Ptr() != second.Ptr());
	}
	REQUIRE(cached->ReuseForbidden());
	REQUIRE(!cache.IsHeld(*cached, FORBIDDEN, LONG_SIZE));
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{10 * BLOCK, 3 * BLOCK}, {10 * BLOCK, 3 * BLOCK}});
}

TEST_CASE("External file cache pins share their bytes and keep them after the cache drops their block",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_shared_pins.bin", 8 * BLOCK);
	auto cached = file.Open(cache, fs);

	auto pin = cache.Pin(*cached, 0);
	auto shared = pin.Share(100, 1000);
	REQUIRE(shared.IsValid());
	REQUIRE(shared.Ptr() == pin.Ptr() + 100);
	REQUIRE(shared.Size() == 1000);
	pin.Reset();
	REQUIRE(cache.IsCached(*cached, 0, BLOCK));
	auto copy = cache.PinBytes(*cached, BLOCK - 10, 20);
	auto copy_shared = copy.Share(5, 10);
	REQUIRE(copy_shared.Ptr() == copy.Ptr() + 5);
	cache.ForgetFile(file.path);
	REQUIRE_FALSE(cache.IsCached(*cached, 0, BLOCK));
	for (idx_t i = 0; i < shared.Size(); i++) {
		REQUIRE(shared.Ptr()[i] == ExpectedByte(100 + i));
	}
	copy.Reset();
	for (idx_t i = 0; i < copy_shared.Size(); i++) {
		REQUIRE(copy_shared.Ptr()[i] == ExpectedByte(BLOCK - 5 + i));
	}
}

TEST_CASE("External file cache reopens of an unchanged file share its blocks", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_reopen.bin", 3 * BLOCK);
	{
		auto cached = file.Open(cache, fs);
		auto pin = cache.Pin(*cached, 1);
	}
	auto again = file.Open(cache, fs);
	auto pin = cache.Pin(*again, 1);
	REQUIRE(HoldsExpectedBytes(pin, 1));
	REQUIRE(fs.ReadCount() == 1);

	auto changed = file.Open(cache, fs, "v2");
	auto changed_pin = cache.Pin(*changed, 1);
	REQUIRE(fs.ReadCount() == 2);
}

TEST_CASE("External file cache opens of different file sizes or version tags share no blocks",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_other_size.bin", 3 * BLOCK);
	const auto open = [&](idx_t size, bool validate, const string &version_tag = "v1") {
		ExternalFileCacheFileInfo info;
		info.validation.file_size = size;
		info.validation.version_tag = version_tag;
		return cache.OpenFile(file.path, info, validate,
		                      fs.OpenFile(TestServicesContext(), file.path,
		                                  FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS));
	};
	const auto cached = open(3 * BLOCK, true);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 0), 0));

	// without validation the blocks in the cache may be those of the newer version
	ExternalFileCacheFileInfo found;
	const auto unvalidated = open(BLOCK + 1000, false);
	REQUIRE(unvalidated->GetSize() == BLOCK + 1000);
	REQUIRE_FALSE(cache.IsCached(*unvalidated, 0, BLOCK));
	const auto last = cache.Pin(*unvalidated, 1);
	REQUIRE(last.Size() == 1000);
	REQUIRE(HoldsExpectedBytes(last, 1));
	REQUIRE_FALSE(cache.IsCached(*cached, BLOCK, BLOCK));
	REQUIRE(cache.TryGetFile(file.path, found));
	REQUIRE(found.validation.file_size == 3 * BLOCK);
	REQUIRE(cache.IsCached(*open(3 * BLOCK, false), 0, BLOCK));
	REQUIRE(cache.IsCached(*open(3 * BLOCK, false, ""), 0, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*open(3 * BLOCK, false, "v2"), 0, BLOCK));
	REQUIRE(cache.IsCached(*cached, 0, BLOCK));
	REQUIRE(fs.ReadCount() == 2);

	const auto validated = open(BLOCK + 1000, true);
	REQUIRE(validated->GetSize() == BLOCK + 1000);
	REQUIRE_FALSE(cache.IsCached(*validated, 0, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 0, BLOCK));
	REQUIRE(HoldsExpectedBytes(cache.Pin(*validated, 1), 1));
	REQUIRE(cache.TryGetFile(file.path, found));
	REQUIRE(found.validation.file_size == BLOCK + 1000);
	REQUIRE(cache.IsCached(*open(BLOCK + 1000, true), BLOCK, 1000));
	REQUIRE(fs.ReadCount() == 3);
}

TEST_CASE("External file cache never accesses a block past the end of its buffer", "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	constexpr idx_t SHORT = 100000;
	const TestFile file("external_file_cache_past_buffer.bin", 2 * BLOCK);
	// files of different sizes that share blocks, which the cache itself never makes
	const auto blocks = make_shared_ptr<ExternalFileCacheBlocks>(db.instance->GetBufferPool(), BLOCK, SHORT);
	const auto open = [&](idx_t size) {
		ExternalFileCacheFileInfo info;
		info.validation.file_size = size;
		info.on_disk = true;
		shared_ptr<FileHandle> source = fs.OpenFile(TestServicesContext(), file.path,
		                                            FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);
		return make_shared_ptr<InputFile>(cache, file.path, false, info, std::move(source), blocks);
	};
	const auto shorter = open(SHORT);
	const auto longer = open(2 * BLOCK);
	const auto past_buffer = [] {
		return ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Access to the bytes up to"));
	};
	REQUIRE(HoldsExpectedBytes(cache.Pin(*shorter, 0), 0));
	REQUIRE_THROWS_MATCHES(cache.Pin(*longer, 0), std::exception, past_buffer());
	REQUIRE_THROWS_MATCHES(cache.PinRange(*longer, 0, BLOCK), std::exception, past_buffer());
	REQUIRE_THROWS_MATCHES(cache.TryPinRange(*longer, 0, BLOCK), std::exception, past_buffer());
	REQUIRE(fs.ReadCount() == 1);

	auto &buffers = BufferManager::GetBufferManager(*db.instance);
	const auto limit = buffers.GetMaxMemory();
	buffers.SetMemoryLimit(buffers.GetUsedMemory() - 1);
	buffers.SetMemoryLimit(limit);
	REQUIRE_FALSE(cache.IsCached(*shorter, 0, SHORT));
	REQUIRE_THROWS_MATCHES(cache.Pin(*longer, 0), std::exception, past_buffer());
	REQUIRE(fs.ReadCount() == 1);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*shorter, 0), 0));
	REQUIRE(fs.ReadCount() == 2);
}

TEST_CASE("External file cache shares a copy with the readers that ask for no more bytes than it has",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_copy_sizes.bin", 2 * BLOCK);
	const auto cached = file.Open(cache, fs);
	constexpr idx_t OFFSET = BLOCK - 2000;
	const auto copy = cached->PinCopy(OFFSET, 5000);
	REQUIRE(HoldsExpectedBytesAt(copy, OFFSET));
	const auto longer = cached->PinCopy(OFFSET, 9000);
	REQUIRE(longer.Size() == 9000);
	REQUIRE(longer.Ptr() != copy.Ptr());
	REQUIRE(HoldsExpectedBytesAt(longer, OFFSET));
	const auto shorter = cached->PinCopy(OFFSET, 3000);
	REQUIRE(shorter.Size() == 3000);
	REQUIRE(shorter.Ptr() == copy.Ptr());
	REQUIRE(fs.ReadCount() == 1);
}

TEST_CASE("External file cache fetches a missing block once for concurrent readers", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_once.bin", 4 * BLOCK);
	auto cached = file.Open(cache, fs);

	fs.Hold(true);
	atomic<idx_t> correct {0};
	TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
	for (idx_t i = 0; i < 16; i++) {
		executor.ScheduleTask(
		    [&]() {
			    auto pin = cache.Pin(*cached, 2);
			    if (HoldsExpectedBytes(pin, 2)) {
				    correct++;
			    }
		    },
		    "ExternalFileCacheTestTask");
	}
	fs.AwaitReads(1);
	fs.Hold(false);
	executor.WorkOnTasks();
	REQUIRE(correct == 16);
	REQUIRE(fs.ReadCount() == 1);
}

TEST_CASE("External file cache starts the queued fetch a reader waits for while every worker is busy",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(2));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_fetch_itself.bin", 4 * BLOCK);
	auto cached = file.Open(cache, fs);

	auto &scheduler = TaskScheduler::GetScheduler(*db.instance);
	mutex lock;
	bool release = false;
	atomic<bool> occupied {false};
	TaskExecutor busy(scheduler, scheduler.CreateAccount(SchedulerClass::FOREGROUND));
	busy.ScheduleTask(
	    [&]() {
		    occupied = true;
		    lock.Lock();
		    lock.Await(absl::Condition(&release));
		    lock.Unlock();
	    },
	    "ExternalFileCacheOccupyWorker");
	REQUIRE(EventuallyTrue([&] { return occupied.load(); }));

	cached->ReadAhead(0, BLOCK, 0);
	atomic<bool> pinned {false};
	bool correct = false;
	std::thread reader([&]() {
		auto pin = cache.Pin(*cached, 0);
		correct = HoldsExpectedBytes(pin, 0);
		pinned = true;
	});
	const bool in_time = EventuallyTrue([&] { return pinned.load(); });
	{
		lock_guard<mutex> guard(lock);
		release = true;
	}
	reader.join();
	busy.WorkOnTasks();
	REQUIRE(in_time);
	REQUIRE(correct);
}

TEST_CASE("External file cache prefetch merges runs across small gaps and caps each request", "[external_file_cache]") {
	constexpr idx_t RANGE = REQUEST_BLOCKS + 2 * PIECE_BLOCKS + PIECE_BLOCKS / 4;
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_prefetch.bin", 2 * RANGE * BLOCK);
	auto cached = file.Open(cache, fs);

	for (idx_t block : {10, 11, 30}) {
		cache.Pin(*cached, block);
	}
	fs.TakeReads();

	cache.Prefetch(*cached, 0, RANGE * BLOCK);
	for (idx_t block = 0; block < RANGE; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	auto reads = fs.TakeReads();
	idx_t covered = 0;
	for (auto &read : reads) {
		REQUIRE(read.second <= PIECE_SIZE);
		REQUIRE(read.first % BLOCK == 0);
		covered += read.second;
	}
	REQUIRE(reads.size() == REQUEST_BLOCKS / PIECE_BLOCKS + 3);
	REQUIRE(covered == RANGE * BLOCK);
}

TEST_CASE("External file cache prefetch of several ranges reads the ones within the merge gap of each other at once",
          "[external_file_cache]") {
	constexpr idx_t GAP_BLOCKS = ExternalFileCache::MERGE_GAP / BLOCK;
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_prefetch_ranges.bin", 64 * BLOCK);
	auto cached = file.Open(cache, fs);

	FileRange ranges[] = {{40 * BLOCK, BLOCK}, {(1 + GAP_BLOCKS) * BLOCK, BLOCK}, {BLOCK + 5, 10}};
	cache.Prefetch(*cached, ranges, ExternalFileCachePrefetch::NEED);
	for (idx_t block = 1; block <= 1 + GAP_BLOCKS; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	auto pin = cache.Pin(*cached, 40);
	REQUIRE(HoldsExpectedBytes(pin, 40));
	auto reads = fs.TakeReads();
	std::sort(reads.begin(), reads.end());
	REQUIRE(reads == vector<pair<idx_t, idx_t>> {{BLOCK, (1 + GAP_BLOCKS) * BLOCK}, {40 * BLOCK, BLOCK}});
}

TEST_CASE("External file cache prefetch of several ranges keeps apart the ones a request would not cover together",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_remote_max_block_size = 262144"));
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_prefetch_apart.bin", 64 * BLOCK);
	auto cached = file.Open(cache, fs);

	FileRange ranges[] = {
	    {40 * BLOCK, BLOCK}, {5 * BLOCK, BLOCK}, {BLOCK + 5, 10}, {11 * BLOCK, 7}, {10 * BLOCK, BLOCK}};
	cache.Prefetch(*cached, ranges, ExternalFileCachePrefetch::NEED);
	for (const idx_t block : {1, 5, 10, 11, 40}) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	auto reads = fs.TakeReads();
	std::sort(reads.begin(), reads.end());
	REQUIRE(reads == vector<pair<idx_t, idx_t>> {
	                     {BLOCK, BLOCK}, {5 * BLOCK, BLOCK}, {10 * BLOCK, 2 * BLOCK}, {40 * BLOCK, BLOCK}});
}

TEST_CASE("Ranges hinted together are asked for in their order, the ones closer than a page as one, within a budget",
          "[external_file_cache]") {
	constexpr idx_t PAGE = PageResidency::PAGE_SIZE;
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_hinted_ranges.bin", 64 * BLOCK);
	auto cached = file.Open(cache, fs);

	FileRange ranges[] = {{2 * BLOCK - 100, 50},
	                      {2 * BLOCK + PAGE - 100, 200},
	                      {10 * BLOCK, 10},
	                      {20 * BLOCK, BLOCK},
	                      {30 * BLOCK, BLOCK}};
	// the first two are one hint of a page and 200 bytes; the budget ends inside the fourth
	REQUIRE(cached->Hint(ranges, PAGE + 200 + 10 + 5) == 0);
	for (const idx_t block : {1, 2, 10, 20}) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	REQUIRE_FALSE(cache.IsCached(*cached, 30 * BLOCK, BLOCK));
	auto reads = fs.TakeReads();
	std::sort(reads.begin(), reads.end());
	REQUIRE(reads == vector<pair<idx_t, idx_t>> {{BLOCK, 2 * BLOCK}, {10 * BLOCK, BLOCK}, {20 * BLOCK, BLOCK}});
	// what a budget has left comes back
	FileRange again[] = {{2 * BLOCK - 100, 50}};
	REQUIRE(cached->Hint(again, 1000) == 950);

	// the cache makes the requests of a batch: ranges a request covers together share it
	FileRange near[] = {{40 * BLOCK, 10}, {42 * BLOCK, 10}, {50 * BLOCK, 10}};
	cached->Hint(near);
	for (const idx_t block : {40, 42, 50}) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	reads = fs.TakeReads();
	std::sort(reads.begin(), reads.end());
	REQUIRE(reads == vector<pair<idx_t, idx_t>> {{40 * BLOCK, 3 * BLOCK}, {50 * BLOCK, BLOCK}});
}

TEST_CASE("External file cache fetches blocks it holds again between two runs only when that takes fewer requests",
          "[external_file_cache]") {
	const auto fetches = [](idx_t piece, idx_t held, idx_t first, idx_t count) {
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET external_file_cache_remote_max_block_size = " + to_string(piece)));
		CountingSourceFileSystem fs;
		ExternalFileCache cache(*db.instance);
		TestFile file("external_file_cache_bridged.bin", 64 * BLOCK);
		auto cached = file.Open(cache, fs);
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, held), held));
		fs.TakeReads();
		PrefetchNeeded(cache, *cached, first * BLOCK, count * BLOCK);
		for (idx_t block = first; block < first + count; block++) {
			REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
		}
		auto reads = fs.TakeReads();
		std::sort(reads.begin(), reads.end());
		return reads;
	};
	// one request holds the three blocks: one fewer than a request for each side
	REQUIRE(fetches(32 * BLOCK, 11, 10, 3) == vector<pair<idx_t, idx_t>> {{10 * BLOCK, 3 * BLOCK}});
	// with requests of two blocks, five blocks take three either way: the block in between is left out
	REQUIRE(fetches(2 * BLOCK, 5, 3, 5) == vector<pair<idx_t, idx_t>> {{3 * BLOCK, 2 * BLOCK}, {6 * BLOCK, 2 * BLOCK}});
}

TEST_CASE("External file cache evicts the blocks a reader marked unused before the blocks in use",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_unused.bin", 8 * BLOCK);
	auto cached = file.Open(cache, fs, "v1", true);
	for (idx_t block = 0; block < 8; block++) {
		cache.Pin(*cached, block);
	}
	cache.MarkUnused(*cached, 4 * BLOCK + BLOCK / 2, 4 * BLOCK);
	auto &buffers = BufferManager::GetBufferManager(*db.instance);
	buffers.SetMemoryLimit(buffers.GetUsedMemory() - 3 * BLOCK);
	for (idx_t block = 0; block < 8; block++) {
		REQUIRE(cache.IsCached(*cached, block * BLOCK, BLOCK) == (block < 5));
	}
}

TEST_CASE("External file cache drops a hinted prefetch past the bytes a file has in flight but never a needed one",
          "[external_file_cache]") {
	constexpr idx_t in_flight = BlockCountOf(ExternalFileCache::MAX_FILE_IN_FLIGHT);
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_need.bin", (in_flight + 44) * BLOCK);
	auto cached = file.Open(cache, fs);

	fs.Hold(true);
	cache.Prefetch(*cached, 0, in_flight * BLOCK);
	cache.Prefetch(*cached, in_flight * BLOCK, 4 * BLOCK);
	const bool hint_dropped = !cache.IsCached(*cached, in_flight * BLOCK, 4 * BLOCK);
	PrefetchNeeded(cache, *cached, in_flight * BLOCK, 4 * BLOCK);
	const bool need_started = cache.IsCached(*cached, in_flight * BLOCK, 4 * BLOCK);
	fs.Hold(false);
	REQUIRE(hint_dropped);
	REQUIRE(need_started);
	for (idx_t block = 0; block < in_flight + 4; block++) {
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
	}
}

TEST_CASE("External file cache reads ahead the bytes a reader reads next past the bytes in flight, and says where the "
          "bytes it asked for end",
          "[external_file_cache]") {
	constexpr idx_t in_flight = BlockCountOf(ExternalFileCache::MAX_FILE_IN_FLIGHT);
	constexpr idx_t first = in_flight + 8;
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_read_ahead_needed.bin", (first + 8) * BLOCK);
	auto cached = file.Open(cache, fs);

	fs.Hold(true);
	cache.Prefetch(*cached, 0, in_flight * BLOCK);
	const auto needed = cached->ReadAhead(first * BLOCK + 100, 8 * BLOCK - 100, 3 * BLOCK);
	const bool needed_asked = cache.IsCached(*cached, first * BLOCK, 4 * BLOCK);
	const bool rest_dropped = !cache.IsCached(*cached, (first + 4) * BLOCK, BLOCK);
	const auto hinted = cached->ReadAhead((first + 4) * BLOCK, 4 * BLOCK, 0);
	const auto held = cached->ReadAhead(first * BLOCK, 4 * BLOCK, 0);
	fs.Hold(false);
	REQUIRE(needed == (first + 4) * BLOCK);
	REQUIRE(needed_asked);
	REQUIRE(rest_dropped);
	REQUIRE(hinted == (first + 4) * BLOCK);
	REQUIRE(held == (first + 4) * BLOCK);
	for (idx_t block = first; block < first + 4; block++) {
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
	}
}

TEST_CASE("External file cache reads at most MAX_BURST bytes of remote files at once, a caller's read first",
          "[external_file_cache]") {
	constexpr idx_t SMALL = BlockCountOf(WAITING_END);
	constexpr idx_t LARGE = SMALL + 1;
	constexpr idx_t LARGE_SIZE = BURST_ROOM + BLOCK;
	DuckDB db(nullptr);
	TaskScheduler::GetScheduler(*db.instance).SetAsyncThreads(2 * BURST_PIECES);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_burst.bin", LARGE * BLOCK + LARGE_SIZE);
	const auto cached = file.Open(cache, fs);

	const bool gated = FillBurst(cache, *cached, fs);
	auto large = std::async(std::launch::async, [&] { return cache.PinRange(*cached, LARGE * BLOCK, LARGE_SIZE); });
	auto small = std::async(std::launch::async, [&] { return cache.Pin(*cached, SMALL); });
	const bool small_read = fs.AwaitReadsFor(BURST_PIECES + 1, absl::Seconds(30));
	const bool large_gated = !fs.AwaitReadsFor(BURST_PIECES + 2, absl::Milliseconds(200));
	const auto reads = fs.TakeReads();
	bool large_first = false;
	for (idx_t released = 0; released < WAITING_PIECES && !large_first; released++) {
		std::this_thread::sleep_for(std::chrono::seconds(5 * released));
		fs.ReleaseRead(released * PIECE_SIZE);
		fs.AwaitReadsFor(1, absl::Seconds(30));
		large_first = fs.TakeReads() == vector<pair<idx_t, idx_t>> {{LARGE * BLOCK, LARGE_SIZE}};
	}
	fs.Hold(false);
	REQUIRE(HoldsExpectedBytes(small.get(), SMALL));
	REQUIRE(HoldsExpectedBytes(large.get().back(), LARGE + BlockCountOf(BURST_ROOM)));
	REQUIRE(gated);
	REQUIRE(small_read);
	REQUIRE(large_gated);
	REQUIRE(large_first);
	REQUIRE(reads.size() == BURST_PIECES + 1);
	idx_t burst = 0;
	for (auto &read : reads) {
		burst += read.second;
	}
	REQUIRE(burst == ExternalFileCache::MAX_BURST - BURST_ROOM + BLOCK);
	REQUIRE(reads.back() == std::make_pair(SMALL * BLOCK, BLOCK));
	for (idx_t block = 0; block < SMALL; block += PIECE_BLOCKS) {
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
	}
}

TEST_CASE("External file cache reads the request of a block a reader waits for ahead of the prefetched ones",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	TaskScheduler::GetScheduler(*db.instance).SetAsyncThreads(2 * BURST_PIECES);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile prefetched_file("external_file_cache_awaited_prefetched.bin", WAITING_END);
	const TestFile read_file("external_file_cache_awaited_read.bin", 4 * BLOCK);
	const auto prefetched = prefetched_file.Open(cache, fs);
	const auto cached = read_file.Open(cache, fs);

	const bool gated = FillBurst(cache, *prefetched, fs);
	auto reader = std::async(std::launch::async, [&] {
		InputFileReader in(*cached);
		in.Seek(BLOCK);
		in.ReadAheadUntil(3 * BLOCK);
		return in.Read<uint64_t>();
	});
	const bool ahead = fs.AwaitReadsFor(BURST_PIECES + 1, absl::Seconds(30));
	const auto reads = fs.TakeReads();
	fs.Hold(false);
	REQUIRE(reader.get() == ExpectedValue<uint64_t>(BLOCK));
	REQUIRE(gated);
	REQUIRE(ahead);
	REQUIRE(reads.back() == std::make_pair(BLOCK, 2 * BLOCK));
}

TEST_CASE("External file cache reads a prefetched request ahead of the ones before it once a reader waits for it",
          "[external_file_cache]") {
	constexpr idx_t LAST = BlockCountOf(WAITING_END);
	DuckDB db(nullptr);
	TaskScheduler::GetScheduler(*db.instance).SetAsyncThreads(2 * BURST_PIECES);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_awaited_request.bin", (LAST + 1) * BLOCK);
	const auto cached = file.Open(cache, fs);

	const bool gated = FillBurst(cache, *cached, fs);
	PrefetchNeeded(cache, *cached, LAST * BLOCK, BLOCK);
	auto reader = std::async(std::launch::async, [&] { return cache.Pin(*cached, LAST); });
	const bool ahead = fs.AwaitReadsFor(BURST_PIECES + 1, absl::Seconds(30));
	const auto reads = fs.TakeReads();
	fs.Hold(false);
	REQUIRE(HoldsExpectedBytes(reader.get(), LAST));
	REQUIRE(gated);
	REQUIRE(ahead);
	REQUIRE(reads.back() == std::make_pair(LAST * BLOCK, BLOCK));
}

TEST_CASE("A read-ahead window doubles each time its reader comes within half of it of what was asked",
          "[external_file_cache]") {
	constexpr idx_t MAX = 16 * BLOCK;
	const auto asks = [](FileRange range, idx_t offset, idx_t size) {
		return range.offset == offset && range.size == size;
	};
	ReadAheadWindow window;
	REQUIRE(window.Extend(0, MAX).size == 0);

	window.Arm(0, 100 * BLOCK, BLOCK);
	REQUIRE(window.Stop() == 100 * BLOCK);
	REQUIRE(asks(window.Extend(0, MAX), 0, BLOCK));
	REQUIRE(window.Extend(0, MAX).size == 0);
	REQUIRE(asks(window.Extend(BLOCK / 2, MAX), BLOCK, 2 * BLOCK));
	REQUIRE(window.Extend(BLOCK, MAX).size == 0);
	REQUIRE(asks(window.Extend(2 * BLOCK, MAX), 3 * BLOCK, 4 * BLOCK));
	REQUIRE(window.Extend(4 * BLOCK, MAX).size == 0);
	REQUIRE(asks(window.Extend(5 * BLOCK, MAX), 7 * BLOCK, 8 * BLOCK));
	// no window is larger than the maximum
	REQUIRE(asks(window.Extend(11 * BLOCK, MAX), 15 * BLOCK, 16 * BLOCK));
	REQUIRE(window.Extend(22 * BLOCK, MAX).size == 0);
	REQUIRE(asks(window.Extend(23 * BLOCK, MAX), 31 * BLOCK, 16 * BLOCK));
	// a reader past what was asked is asked for from where it is
	REQUIRE(asks(window.Extend(60 * BLOCK, MAX), 60 * BLOCK, 16 * BLOCK));

	// out of its order nothing counts as asked behind the reader and the window is small again; past unread bytes
	// it is half as large
	window.Restart(70 * BLOCK, 2 * BLOCK);
	REQUIRE(asks(window.Extend(70 * BLOCK, MAX), 70 * BLOCK, 2 * BLOCK));
	window.Halve(3 * BLOCK);
	REQUIRE(asks(window.Extend(71 * BLOCK, MAX), 72 * BLOCK, 3 * BLOCK));
	// bytes the bytes in flight left out are asked for again, by a window that starts over from the least size
	window.Rewind(73 * BLOCK);
	REQUIRE(window.Extend(73 * BLOCK, MAX).size == 0);
	REQUIRE(asks(window.Extend(73 * BLOCK, MAX, 3 * BLOCK), 73 * BLOCK, 3 * BLOCK));
	// nothing is asked for past the offset the reader stops at
	REQUIRE(asks(window.Extend(75 * BLOCK, MAX), 76 * BLOCK, 6 * BLOCK));
	REQUIRE(asks(window.Extend(80 * BLOCK, MAX), 82 * BLOCK, 12 * BLOCK));
	REQUIRE(asks(window.Extend(89 * BLOCK, MAX), 94 * BLOCK, 6 * BLOCK));
	REQUIRE(window.Extend(99 * BLOCK, MAX).size == 0);
	window.Until(104 * BLOCK);
	REQUIRE(asks(window.Extend(99 * BLOCK, MAX), 100 * BLOCK, 4 * BLOCK));

	// a caller's least size is what a small window asks for, and what it doubles from
	window.Arm(0, 100 * BLOCK, 0);
	REQUIRE(asks(window.Extend(0, MAX, 3 * BLOCK), 0, 3 * BLOCK));
	REQUIRE(window.Extend(0, MAX, 3 * BLOCK).size == 0);
	REQUIRE(asks(window.Extend(2 * BLOCK, MAX, 3 * BLOCK), 3 * BLOCK, 6 * BLOCK));
}

TEST_CASE("A cached file reader reads the bytes of a block in place and copies only the ones across two blocks",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	constexpr idx_t SIZE = 5 * BLOCK + 1000;
	TestFile file("input_file_reader.bin", SIZE);
	auto cached = file.Open(cache, fs);

	REQUIRE_FALSE(InputFileReader());
	InputFileReader in(*cached);
	REQUIRE(in);
	REQUIRE(in.File().get() == cached.get());
	REQUIRE(in.Position() == 0);
	REQUIRE(fs.ReadCount() == 0);

	in.Seek(BLOCK + 100);
	const auto inside = in.Peek(1000);
	REQUIRE(inside);
	REQUIRE(inside == cache.Pin(*cached, 1).Ptr() + 100);
	REQUIRE(HoldsExpectedBytesAt(inside, 1000, BLOCK + 100));
	REQUIRE(in.Position() == BLOCK + 100);
	in.Consume(1000);
	REQUIRE(in.Read<uint32_t>() == ExpectedValue<uint32_t>(BLOCK + 1100));
	REQUIRE(in.Position() == BLOCK + 1104);

	// bytes across two blocks are not read in place
	in.Seek(2 * BLOCK - 5);
	REQUIRE(in.Peek(5));
	REQUIRE_FALSE(in.Peek(6));
	REQUIRE(in.Read<uint64_t>() == ExpectedValue<uint64_t>(2 * BLOCK - 5));
	data_t across[64];
	in.Seek(3 * BLOCK - 20);
	in.ReadData(across, sizeof(across));
	REQUIRE(HoldsExpectedBytesAt(across, sizeof(across), 3 * BLOCK - 20));
	REQUIRE(in.Position() == 3 * BLOCK + 44);

	in.Skip(BLOCK);
	REQUIRE(in.Position() == 4 * BLOCK + 44);
	REQUIRE(in.Read<uint8_t>() == ExpectedByte(4 * BLOCK + 44));

	in.Seek(SIZE - 2);
	REQUIRE(in.Peek(2));
	REQUIRE_FALSE(in.Peek(3));
	REQUIRE_THROWS_MATCHES(in.Read<uint32_t>(), std::exception, PastEnd());
	in.Seek(SIZE);
	REQUIRE_FALSE(in.Peek(1));
	REQUIRE_THROWS_MATCHES(in.Read<uint8_t>(), std::exception, PastEnd());

	InputFileReader moved(std::move(in));
	moved.Seek(10);
	REQUIRE(moved.Read<uint16_t>() == ExpectedValue<uint16_t>(10));
	in = std::move(moved);
	REQUIRE(in.Position() == 12);
	REQUIRE(in.Read<uint16_t>() == ExpectedValue<uint16_t>(12));
}

TEST_CASE("A cached file reader pins the bytes of the block it is in with that block's pin, and bytes anywhere else",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	constexpr idx_t SIZE = 5 * BLOCK + 1000;
	TestFile file("input_file_reader_pins.bin", SIZE);
	auto cached = file.Open(cache, fs);

	InputFileReader in(*cached);
	in.Seek(BLOCK + 10);
	const auto window = in.Peek(64);
	REQUIRE(window);
	auto inside = in.Pin(BLOCK + 10, 64);
	REQUIRE(inside.IsValid());
	REQUIRE(inside.Ptr() == window);
	REQUIRE(inside.Size() == 64);
	REQUIRE(fs.ReadCount() == 1);

	auto elsewhere = in.Pin(3 * BLOCK + 7, 100);
	REQUIRE(elsewhere.Size() == 100);
	REQUIRE(HoldsExpectedBytesAt(elsewhere, 3 * BLOCK + 7));
	auto across = in.Pin(2 * BLOCK - 10, 20);
	REQUIRE(across.Size() == 20);
	REQUIRE(HoldsExpectedBytesAt(across, 2 * BLOCK - 10));
	REQUIRE(in.Position() == BLOCK + 10);

	// a pin keeps its bytes after the reader left the block and the cache dropped it
	in.Seek(4 * BLOCK);
	REQUIRE(in.Read<uint8_t>() == ExpectedByte(4 * BLOCK));
	cache.ForgetFile(file.path);
	REQUIRE(HoldsExpectedBytesAt(inside, BLOCK + 10));

	REQUIRE(in.Pin(SIZE, 0).Size() == 0);
	REQUIRE_THROWS_MATCHES(in.Pin(SIZE - 1, 2), std::exception, PastEnd());
	REQUIRE_THROWS_MATCHES(in.Pin(SIZE + 1, 0), std::exception, PastEnd());
}

TEST_CASE("A cached file reader has the cache read ahead of values read through the ends of blocks, up to the end "
          "it named",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("input_file_reader_read_ahead.bin", 200 * BLOCK);
	auto cached = file.Open(cache, fs);
	const auto read_blocks = [](InputFileReader &in, idx_t blocks) {
		for (idx_t i = 0; i < blocks * BLOCK / sizeof(uint64_t); i++) {
			in.Read<uint64_t>();
		}
	};

	// a reader that named no end is read ahead of once it went through the end of a block
	InputFileReader in_order(*cached);
	in_order.Seek(50 * BLOCK);
	read_blocks(in_order, 1);
	REQUIRE_FALSE(cache.IsCached(*cached, 51 * BLOCK, BLOCK));
	REQUIRE(in_order.Read<uint64_t>() == ExpectedValue<uint64_t>(51 * BLOCK));
	REQUIRE(cache.IsCached(*cached, 52 * BLOCK, 2 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 54 * BLOCK, BLOCK));

	// one that named its end gets its second block with the first, and no block past that end
	InputFileReader bounded(*cached);
	bounded.Seek(60 * BLOCK);
	bounded.ReadAheadUntil(63 * BLOCK);
	REQUIRE(bounded.Read<uint64_t>() == ExpectedValue<uint64_t>(60 * BLOCK));
	REQUIRE(cache.IsCached(*cached, 61 * BLOCK, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 62 * BLOCK, BLOCK));
	bounded.Seek(60 * BLOCK);
	read_blocks(bounded, 3);
	REQUIRE(bounded.Position() == 63 * BLOCK);
	REQUIRE_FALSE(cache.IsCached(*cached, 63 * BLOCK, BLOCK));

	// a reader that scans up to its end goes on after a seek into the next block like one that read through; a
	// seek of its anywhere else starts anew
	InputFileReader scanning(*cached);
	scanning.Seek(140 * BLOCK);
	scanning.ReadAheadUntil(160 * BLOCK, ReadAheadSteps::SCANNING);
	REQUIRE(scanning.Read<uint64_t>() == ExpectedValue<uint64_t>(140 * BLOCK));
	REQUIRE(cache.IsCached(*cached, 141 * BLOCK, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 142 * BLOCK, BLOCK));
	scanning.Seek(141 * BLOCK + 8 * 1024);
	REQUIRE(scanning.Read<uint64_t>() == ExpectedValue<uint64_t>(141 * BLOCK + 8 * 1024));
	REQUIRE(cache.IsCached(*cached, 142 * BLOCK, 2 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 144 * BLOCK, BLOCK));
	scanning.Seek(150 * BLOCK + 8 * 1024);
	REQUIRE(scanning.Read<uint64_t>() == ExpectedValue<uint64_t>(150 * BLOCK + 8 * 1024));
	REQUIRE_FALSE(cache.IsCached(*cached, 151 * BLOCK, BLOCK));

	// the steps of a reader's user ask while it reads more than it skips; a read of its through the end of a
	// block it entered in order asks whatever it skipped, and starts small
	InputFileReader stepping(*cached);
	stepping.Seek(100 * BLOCK);
	stepping.ReadAheadUntil(120 * BLOCK, ReadAheadSteps::SKIPPING);
	for (idx_t step = 0; step < 8; step++) {
		stepping.Advance();
		REQUIRE(stepping.Read<uint64_t>() == ExpectedValue<uint64_t>(100 * BLOCK + step * 1024));
		stepping.Skip(1024 - sizeof(uint64_t));
	}
	REQUIRE(cache.IsCached(*cached, 102 * BLOCK, 2 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 104 * BLOCK, BLOCK));
	stepping.Seek(110 * BLOCK);
	stepping.Advance();
	REQUIRE(stepping.Read<uint64_t>() == ExpectedValue<uint64_t>(110 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 111 * BLOCK, BLOCK));
	stepping.Seek(110 * BLOCK);
	read_blocks(stepping, 1);
	REQUIRE(stepping.Read<uint64_t>() == ExpectedValue<uint64_t>(111 * BLOCK));
	REQUIRE(cache.IsCached(*cached, 112 * BLOCK, 2 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 114 * BLOCK, BLOCK));

	// a user that steps through every byte is asked ahead of in windows that double; a window larger than a mapped
	// file's is asked for only once the user is within half of the window before of its end
	InputFileReader sequential(*cached);
	sequential.ReadAheadUntil(48 * BLOCK, ReadAheadSteps::SKIPPING);
	const auto step_to = [&](idx_t position) {
		while (sequential.Position() < position) {
			sequential.Advance();
			sequential.Read<uint64_t>();
			sequential.Skip(1024 - sizeof(uint64_t));
		}
	};
	step_to(8 * BLOCK);
	REQUIRE(cache.IsCached(*cached, 16 * BLOCK, 15 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 32 * BLOCK, BLOCK));
	step_to(16 * BLOCK);
	REQUIRE_FALSE(cache.IsCached(*cached, 32 * BLOCK, BLOCK));
	step_to(24 * BLOCK);
	REQUIRE(cache.IsCached(*cached, 32 * BLOCK, 16 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 48 * BLOCK, BLOCK));

	// a seek of a reader that does not scan says nothing of what it reads next
	InputFileReader landing(*cached);
	landing.Seek(170 * BLOCK);
	landing.ReadAheadUntil(190 * BLOCK);
	REQUIRE(landing.Read<uint64_t>() == ExpectedValue<uint64_t>(170 * BLOCK));
	landing.Seek(171 * BLOCK + 8 * 1024);
	REQUIRE(landing.Read<uint64_t>() == ExpectedValue<uint64_t>(171 * BLOCK + 8 * 1024));
	REQUIRE_FALSE(cache.IsCached(*cached, 172 * BLOCK, BLOCK));

	// a value across two blocks is one of a sequence, a longer read says nothing of what its reader reads next
	InputFileReader values(*cached);
	values.Seek(131 * BLOCK - 4);
	REQUIRE(values.Read<uint64_t>() == ExpectedValue<uint64_t>(131 * BLOCK - 4));
	REQUIRE(cache.IsCached(*cached, 132 * BLOCK, BLOCK));
	InputFileReader exact(*cached);
	exact.Seek(121 * BLOCK - 4);
	data_t bytes[16];
	exact.ReadData(bytes, sizeof(bytes));
	REQUIRE(HoldsExpectedBytesAt(bytes, sizeof(bytes), 121 * BLOCK - 4));
	REQUIRE_FALSE(cache.IsCached(*cached, 122 * BLOCK, BLOCK));
}

TEST_CASE("A cached file reader asks for two blocks at a time while the bytes in flight leave out its read-ahead",
          "[external_file_cache]") {
	constexpr idx_t in_flight = BlockCountOf(ExternalFileCache::MAX_FILE_IN_FLIGHT);
	constexpr idx_t first = in_flight + 8;
	constexpr idx_t blocks = 24;
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("input_file_reader_read_ahead_budget.bin", (first + blocks) * BLOCK);
	auto cached = file.Open(cache, fs, "v1", true);

	fs.Hold(true);
	cache.Prefetch(*cached, 0, in_flight * BLOCK);
	for (idx_t block = first; block < first + blocks; block++) {
		fs.ReleaseRead(block * BLOCK);
	}
	bool read_back = true;
	{
		InputFileReader in(*cached);
		in.Seek(first * BLOCK);
		in.ReadAheadUntil((first + blocks) * BLOCK);
		for (idx_t offset = first * BLOCK; offset < (first + blocks) * BLOCK; offset += sizeof(uint64_t)) {
			read_back = read_back && in.Read<uint64_t>() == ExpectedValue<uint64_t>(offset);
		}
	}
	auto reads = fs.TakeReads();
	fs.Hold(false);
	REQUIRE(read_back);
	std::erase_if(reads, [&](const pair<idx_t, idx_t> &read) { return read.first < first * BLOCK; });
	std::sort(reads.begin(), reads.end());
	REQUIRE(reads.size() == blocks / 2);
	for (idx_t i = 0; i < reads.size(); i++) {
		REQUIRE(reads[i] == std::make_pair((first + 2 * i) * BLOCK, 2 * BLOCK));
	}
}

TEST_CASE("A cached file reader that steps back into the block before the one it left reads ahead as in order",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("input_file_reader_step_back.bin", 64 * BLOCK);
	auto cached = file.Open(cache, fs);

	// a reader that rereads the start of each group, which may lie in the block before
	InputFileReader in(*cached);
	in.ReadAheadUntil(64 * BLOCK, ReadAheadSteps::SCANNING);
	bool read_back = true;
	for (idx_t block = 1; block != 12; block++) {
		while (in.Position() < block * BLOCK + 64) {
			const auto at = in.Position();
			read_back = read_back && in.Read<uint64_t>() == ExpectedValue<uint64_t>(at);
		}
		in.Seek(block * BLOCK - 16);
	}
	REQUIRE(read_back);
	REQUIRE(cache.IsCached(*cached, 16 * BLOCK, 16 * BLOCK));
}

TEST_CASE("A cached file reader fetches the blocks of a long read at once, and reads bytes its user keeps a copy of "
          "from the source",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("input_file_reader_long.bin", 64 * BLOCK);
	auto cached = file.Open(cache, fs);

	InputFileReader in(*cached);
	vector<data_t> bytes(16 * BLOCK);
	in.Seek(BLOCK / 2);
	in.ReadData(bytes.data(), bytes.size());
	REQUIRE(HoldsExpectedBytesAt(bytes.data(), bytes.size(), BLOCK / 2));
	REQUIRE(in.Position() == 16 * BLOCK + BLOCK / 2);
	REQUIRE(fs.ReadCount() == 1);
	REQUIRE(cache.IsCached(*cached, 0, 17 * BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 17 * BLOCK, BLOCK));

	// at least a block: straight from the source, and no block holds the bytes afterwards
	in.Seek(32 * BLOCK + 100);
	in.ReadOnce(bytes.data(), 8 * BLOCK);
	REQUIRE(HoldsExpectedBytesAt(bytes.data(), 8 * BLOCK, 32 * BLOCK + 100));
	REQUIRE(in.Position() == 40 * BLOCK + 100);
	REQUIRE(fs.ReadCount() == 2);
	REQUIRE_FALSE(cache.IsCached(*cached, 32 * BLOCK, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 39 * BLOCK, BLOCK));
	// less than a block: through the blocks its neighbours share
	in.Seek(50 * BLOCK - 10);
	in.ReadOnce(bytes.data(), 100);
	REQUIRE(HoldsExpectedBytesAt(bytes.data(), 100, 50 * BLOCK - 10));
	REQUIRE(in.Position() == 50 * BLOCK + 90);
	REQUIRE(cache.IsCached(*cached, 49 * BLOCK, 2 * BLOCK));
	REQUIRE_THROWS_MATCHES(cached->ReadOnce(64 * BLOCK - 1, bytes.data(), 2), std::exception, PastEnd());
}

TEST_CASE("A cached file reader of bytes in memory reads them in place and stops at their end",
          "[external_file_cache]") {
	vector<data_t> data(1000);
	for (idx_t i = 0; i < data.size(); i++) {
		data[i] = ExpectedByte(i);
	}
	InputFileReader in {std::span<const data_t>(data)};
	REQUIRE(in);
	REQUIRE_FALSE(in.File());
	REQUIRE(in.Peek(1000) == data.data());
	REQUIRE_FALSE(in.Peek(1001));
	in.Seek(10);
	REQUIRE(in.Read<uint32_t>() == ExpectedValue<uint32_t>(10));
	in.ReadAheadUntil(1000);
	const auto pin = in.Pin(900, 100);
	REQUIRE_FALSE(pin.IsValid());
	REQUIRE(pin.Ptr() == data.data() + 900);
	REQUIRE(pin.Size() == 100);
	REQUIRE_THROWS_MATCHES(in.Pin(900, 101), std::exception, PastEnd());
	data_t copy[100];
	in.Seek(500);
	in.ReadOnce(copy, sizeof(copy));
	REQUIRE(HoldsExpectedBytesAt(copy, sizeof(copy), 500));
	REQUIRE(in.Position() == 600);
	in.Seek(998);
	REQUIRE_THROWS_MATCHES(in.Read<uint32_t>(), std::exception, PastEnd());
	in.Seek(2000);
	REQUIRE_THROWS_MATCHES(in.Read<uint8_t>(), std::exception, PastEnd());
}

TEST_CASE("A file system opens a local file mapped, and its readers read the mapping in place",
          "[external_file_cache]") {
	constexpr idx_t SIZE = 3 * BLOCK + 123;
	constexpr idx_t PAGE = PageResidency::PAGE_SIZE;
	auto &fs = TestLocalFileSystem();
	TestFile file("cached_file_mapped.bin", SIZE);
	auto mapped = fs.OpenInputFile(file.path, MappedFileAccess::RANDOM);
	REQUIRE(mapped->IsMapped());
	REQUIRE(mapped->IsPaged());
	REQUIRE(mapped->GetSize() == SIZE);
	REQUIRE(mapped->GetPath() == file.path);
	REQUIRE(mapped->Mapping());
	REQUIRE(HoldsExpectedBytesAt(mapped->Data(), SIZE, 0));

	const auto pin = mapped->Pin(BLOCK - 10, 20);
	REQUIRE_FALSE(pin.IsValid());
	REQUIRE(pin.Ptr() == mapped->Data() + BLOCK - 10);
	REQUIRE(pin.Size() == 20);
	REQUIRE_THROWS_MATCHES(mapped->Pin(SIZE - 1, 2), std::exception, PastEnd());

	InputFileReader in(*mapped);
	REQUIRE(in.File().get() == mapped.get());
	REQUIRE(in.Peek(SIZE) == mapped->Data());
	in.Seek(2 * BLOCK - 3);
	in.ReadAheadUntil(SIZE);
	REQUIRE(in.Read<uint64_t>() == ExpectedValue<uint64_t>(2 * BLOCK - 3));
	REQUIRE(in.Pin(BLOCK - 10, 20).Ptr() == pin.Ptr());
	in.Seek(SIZE - 1);
	REQUIRE_THROWS_MATCHES(in.Read<uint16_t>(), std::exception, PastEnd());

	MemoryReader unchecked(*mapped);
	REQUIRE(unchecked);
	REQUIRE(unchecked.File().get() == mapped.get());
	REQUIRE(unchecked.Data() == mapped->Data());
	unchecked.Seek(BLOCK + 5);
	REQUIRE(unchecked.Read<uint32_t>() == ExpectedValue<uint32_t>(BLOCK + 5));
	unchecked.Seek(SIZE - 1);
	data_t past[2];
	REQUIRE_THROWS_MATCHES(unchecked.ReadData(past, sizeof(past)), std::exception, PastEnd());

	// what the file remembers of its pages lasts until the process may have lost some
	REQUIRE(mapped->Warm(0, 3 * PAGE) == 0);
	mapped->MarkWarm(100, 2 * PAGE - 100);
	REQUIRE(mapped->Warm(0, 3 * PAGE) == 2 * PAGE);
	REQUIRE(mapped->Warm(PAGE + 7, 100) == 100);
	REQUIRE(mapped->Warm(2 * PAGE, PAGE) == 0);
	auto epoch = PageResidency::Epoch();
	PageResidency::Invalidate();
	REQUIRE(mapped->Warm(0, 2 * PAGE) == 0);
	REQUIRE(mapped->Evicted(0, 2 * PAGE, epoch));
	REQUIRE(epoch == PageResidency::Epoch());
	REQUIRE_FALSE(mapped->Evicted(0, 2 * PAGE, epoch));

	// the steps of a mapped file's readers have the pages ahead of them asked for once a page was read in order
	MemoryReader stepping(*mapped);
	stepping.ReadAheadUntil(SIZE, ReadAheadSteps::SKIPPING);
	InputFileReader stepping_checked(*mapped);
	stepping_checked.Seek(2 * BLOCK);
	stepping_checked.ReadAheadUntil(SIZE, ReadAheadSteps::SKIPPING);
	for (idx_t step = 0; step < 4; step++) {
		stepping.Advance();
		stepping.Skip(PAGE / 4);
		stepping_checked.Advance();
		stepping_checked.Skip(PAGE / 4);
	}
	REQUIRE(mapped->Warm(PAGE, PAGE) == 0);
	REQUIRE(mapped->Warm(2 * BLOCK + PAGE, PAGE) == 0);
	stepping.Advance();
	stepping_checked.Advance();
	REQUIRE(mapped->Warm(PAGE, InputFile::HINT_CHUNK) == InputFile::HINT_CHUNK);
	REQUIRE(mapped->Warm(2 * BLOCK + PAGE, BLOCK - PAGE) == BLOCK - PAGE);

	vector<data_t> copy(SIZE);
	in.Seek(0);
	in.ReadOnce(copy.data(), SIZE);
	REQUIRE(HoldsExpectedBytesAt(copy.data(), SIZE, 0));
	REQUIRE(in.Position() == SIZE);
	REQUIRE_THROWS_MATCHES(mapped->ReadOnce(1, copy.data(), SIZE), std::exception, PastEnd());

	// hints never fail and change no byte, whatever the kernel does with them
	FileRange ranges[] = {{BLOCK, 100}, {0, 10}, {SIZE - 1, 1}};
	mapped->Prefetch(ranges);
	mapped->Prefetch(BLOCK, SIZE);
	mapped->Hint(BLOCK, BLOCK);
	mapped->Evict(0, SIZE);
	REQUIRE(HoldsExpectedBytesAt(mapped->Data(), SIZE, 0));

	TestFile empty("cached_file_mapped_empty.bin", 0);
	auto none = fs.OpenInputFile(empty.path);
	REQUIRE(none->IsMapped());
	REQUIRE(none->GetSize() == 0);
	REQUIRE_FALSE(none->Data());
	REQUIRE_FALSE(none->Mapping());
	MemoryReader nothing(*none);
	REQUIRE(nothing);
	REQUIRE(nothing.Position() == 0);
	REQUIRE_THROWS_MATCHES(InputFileReader(*none).Read<uint8_t>(), std::exception, PastEnd());
}

TEST_CASE("A read-ahead window asks ahead of where its reader lands past what was asked", "[external_file_cache]") {
	constexpr idx_t SIZE = 64 * BLOCK;
	constexpr idx_t PAGE = PageResidency::PAGE_SIZE;
	auto &fs = TestLocalFileSystem();
	TestFile file("read_ahead_landing.bin", SIZE);
	auto mapped = fs.OpenInputFile(file.path, MappedFileAccess::RANDOM);
	REQUIRE(mapped->IsMapped());
	mapped->Evict(0, SIZE);
	// the kernel may keep pages a request to drop them leaves: a landing on a page in memory asks nothing
	const auto asked_at = [&](idx_t at) {
		return PageResidency::IsResident(mapped->Data() + at, PAGE) ? idx_t(0) : InputFile::HINT_CHUNK - PAGE;
	};

	// a reader armed where its list starts and sent to a block past what was asked asks a window from there at once
	MemoryReader reader(*mapped);
	reader.ReadAheadUntil(SIZE, ReadAheadSteps::SKIPPING);
	auto asked = asked_at(16 * BLOCK);
	reader.Seek(16 * BLOCK);
	reader.Advance();
	REQUIRE(mapped->Warm(16 * BLOCK + PAGE, InputFile::HINT_CHUNK - PAGE) == asked);

	// a step inside what was asked asks nothing more until the reader read a page
	reader.Seek(16 * BLOCK + 2 * PAGE);
	reader.Advance();
	REQUIRE(mapped->Warm(16 * BLOCK + InputFile::HINT_CHUNK, PAGE) == 0);

	// a landing past what was asked asks a window from there again
	asked = asked_at(40 * BLOCK);
	reader.Seek(40 * BLOCK);
	reader.Advance();
	REQUIRE(mapped->Warm(40 * BLOCK + PAGE, InputFile::HINT_CHUNK - PAGE) == asked);
	REQUIRE(mapped->Warm(40 * BLOCK + InputFile::HINT_CHUNK, PAGE) == 0);

	// a landing on a page the file knows to be in memory asks nothing
	mapped->MarkWarm(56 * BLOCK, PAGE);
	reader.Seek(56 * BLOCK);
	reader.Advance();
	REQUIRE(mapped->Warm(56 * BLOCK + PAGE, PAGE) == 0);

	// a landing where its reader stops asks nothing
	MemoryReader stopping(*mapped);
	stopping.ReadAheadUntil(4 * PAGE, ReadAheadSteps::SKIPPING);
	stopping.Seek(4 * PAGE);
	stopping.Advance();
	REQUIRE(mapped->Warm(4 * PAGE, PAGE) == 0);
}

TEST_CASE("A read-ahead window the bytes in flight leave out asks nothing more until its reader asks for blocks again",
          "[external_file_cache]") {
	constexpr idx_t in_flight = BlockCountOf(ExternalFileCache::MAX_FILE_IN_FLIGHT);
	constexpr idx_t first = in_flight + 8;
	constexpr idx_t PAGE = PageResidency::PAGE_SIZE;
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("read_ahead_window_rewind.bin", (first + 8) * BLOCK);
	auto cached = file.Open(cache, fs);

	fs.Hold(true);
	cache.Prefetch(*cached, 0, in_flight * BLOCK);
	InputFileReader reader(*cached);
	reader.Seek(first * BLOCK);
	reader.ReadAheadUntil((first + 8) * BLOCK, ReadAheadSteps::SKIPPING);
	for (idx_t at = first * BLOCK + PAGE / 4; at <= first * BLOCK + PAGE; at += PAGE / 4) {
		reader.Seek(at);
		reader.Advance();
	}
	const bool window_dropped = !cache.IsCached(*cached, first * BLOCK, BLOCK);
	fs.Hold(false);
	for (idx_t block = 0; block < in_flight; block++) {
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
	}
	REQUIRE(window_dropped);

	for (idx_t at = first * BLOCK + PAGE + PAGE / 4; at <= first * BLOCK + 4 * PAGE; at += PAGE / 4) {
		reader.Seek(at);
		reader.Advance();
	}
	REQUIRE_FALSE(cache.IsCached(*cached, (first + 2) * BLOCK, BLOCK));

	reader.Seek(first * BLOCK);
	bool read_back = true;
	for (idx_t offset = first * BLOCK; offset < (first + 1) * BLOCK + 8; offset += sizeof(uint64_t)) {
		read_back = read_back && reader.Read<uint64_t>() == ExpectedValue<uint64_t>(offset);
	}
	REQUIRE(read_back);
	REQUIRE(cache.IsCached(*cached, (first + 2) * BLOCK, 2 * BLOCK));
}

TEST_CASE("A read-ahead window asks nothing where its reader says it landed, and asks once the reader read a page on",
          "[external_file_cache]") {
	constexpr idx_t SIZE = 64 * BLOCK;
	constexpr idx_t PAGE = PageResidency::PAGE_SIZE;
	auto &fs = TestLocalFileSystem();
	TestFile file("read_ahead_landed.bin", SIZE);
	auto mapped = fs.OpenInputFile(file.path, MappedFileAccess::RANDOM);
	REQUIRE(mapped->IsMapped());
	mapped->Evict(0, SIZE);

	MemoryReader reader(*mapped);
	reader.ReadAheadUntil(SIZE, ReadAheadSteps::SKIPPING);
	reader.Seek(16 * BLOCK);
	reader.Landed();
	reader.Advance();
	REQUIRE(mapped->Warm(16 * BLOCK, InputFile::HINT_CHUNK) == 0);

	for (idx_t at = 16 * BLOCK + PAGE / 4; at <= 16 * BLOCK + PAGE; at += PAGE / 4) {
		reader.Seek(at);
		reader.Landed();
		reader.Advance();
	}
	REQUIRE(mapped->Warm(16 * BLOCK + PAGE, InputFile::HINT_CHUNK) == InputFile::HINT_CHUNK);

	reader.Seek(40 * BLOCK);
	reader.Landed();
	reader.Advance();
	REQUIRE(mapped->Warm(40 * BLOCK, InputFile::HINT_CHUNK) == 0);
}

TEST_CASE("A read-ahead window keeps what it asked when its reader lands inside it", "[external_file_cache]") {
	constexpr idx_t MAX = 16 * BLOCK;
	const auto asks = [](FileRange range, idx_t offset, idx_t size) {
		return range.offset == offset && range.size == size;
	};
	ReadAheadWindow window;
	window.Arm(0, 100 * BLOCK, BLOCK);
	REQUIRE(asks(window.Extend(0, MAX), 0, BLOCK));
	REQUIRE(asks(window.Extend(BLOCK / 2, MAX), BLOCK, 2 * BLOCK));
	window.Landed(2 * BLOCK);
	REQUIRE(asks(window.Extend(2 * BLOCK, MAX), 3 * BLOCK, 4 * BLOCK));
	window.Landed(40 * BLOCK);
	REQUIRE(asks(window.Extend(40 * BLOCK, MAX), 40 * BLOCK, BLOCK));
}

TEST_CASE("A mapped file is read once a window at a time when the read is longer than the kernel is asked to hold",
          "[external_file_cache]") {
	constexpr idx_t SIZE = 160ULL * 1024 * 1024;
	auto &fs = TestLocalFileSystem();
	const auto path = TestCreatePath("cached_file_mapped_large.bin");
	fs.TryRemoveFile(path);
	{
		// a file of zeros that takes no disk space, with one byte at its end
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		data_t last = 42;
		handle->Write(TestServicesContext(), &last, 1, SIZE - 1);
	}
	{
		auto mapped = fs.OpenInputFile(path, MappedFileAccess::SEQUENTIAL);
		vector<data_t> bytes(SIZE, 0xFF);
		mapped->ReadOnce(0, bytes.data(), SIZE);
		REQUIRE(bytes[0] == 0);
		REQUIRE(bytes[SIZE / 2] == 0);
		REQUIRE(bytes[SIZE - 2] == 0);
		REQUIRE(bytes[SIZE - 1] == 42);
	}
	fs.RemoveFile(path);
}

TEST_CASE("External file cache fetches a long run in concurrent pieces and hands out each piece's blocks as it lands",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(4));
	constexpr idx_t RUN = 4 * PIECE_BLOCKS;
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_pieces.bin", RUN * BLOCK);
	auto cached = file.Open(cache, fs);

	fs.Hold(true);
	cache.Prefetch(*cached, 0, RUN * BLOCK);
	const bool concurrent = fs.AwaitReadsFor(4, absl::Seconds(30));
	fs.ReleaseRead(0);
	atomic<bool> right {false};
	Signal pinned;
	TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
	executor.ScheduleTask(
	    [&]() {
		    absl::Cleanup done = [&]() {
			    pinned.Set();
		    };
		    right = HoldsExpectedBytes(cache.Pin(*cached, 0), 0);
	    },
	    "ExternalFileCacheTestTask");
	const bool first_landed = pinned.AwaitFor(absl::Seconds(30));
	fs.Hold(false);
	executor.WorkOnTasks();
	REQUIRE(concurrent);
	REQUIRE(first_landed);
	REQUIRE(right);

	auto pins = cache.PinRange(*cached, 0, RUN * BLOCK);
	REQUIRE(pins.size() == RUN);
	for (idx_t block = 0; block < RUN; block++) {
		REQUIRE(HoldsExpectedBytes(pins[block], block));
	}
	auto reads = fs.TakeReads();
	REQUIRE(reads.size() == 4);
	idx_t covered = 0;
	for (auto &read : reads) {
		REQUIRE(read.second <= PIECE_SIZE);
		covered += read.second;
	}
	REQUIRE(covered == RUN * BLOCK);
}

TEST_CASE("External file cache hands out each block of a request once its bytes are in", "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(4));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_arrival.bin", 6 * BLOCK);
	auto cached = file.Open(cache, fs);

	absl::Cleanup arrive = [&]() {
		fs.Arrive(NumericLimits<idx_t>::Maximum());
	};

	// the request waits for its second block while the first is read
	fs.Arrive(1);
	PrefetchNeeded(cache, *cached, 0, 4 * BLOCK);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 0), 0));
	REQUIRE(cache.TryPinRange(*cached, BLOCK, BLOCK).empty());
	fs.Arrive(3);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 2), 2));
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 1), 1));
	REQUIRE(cache.TryPinRange(*cached, 3 * BLOCK, BLOCK).empty());

	// a request that fails keeps the blocks it handed out; the rest is fetched again
	fs.Fail(1);
	fs.Arrive(4);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 3), 3));
	REQUIRE(cache.IsCached(*cached, 0, 4 * BLOCK));
	auto reads = fs.TakeReads();
	REQUIRE(reads == vector<pair<idx_t, idx_t>> {{0, 4 * BLOCK}, {3 * BLOCK, BLOCK}});

	// a response that forbids reuse hands its blocks to the pins of its request only
	fs.NoStore(true);
	auto pins = cache.PinRange(*cached, 4 * BLOCK, 2 * BLOCK);
	REQUIRE(pins.size() == 2);
	REQUIRE(HoldsExpectedBytes(pins[0], 4));
	REQUIRE(HoldsExpectedBytes(pins[1], 5));
	REQUIRE(!cache.IsCached(*cached, 4 * BLOCK, 2 * BLOCK));
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{4 * BLOCK, 2 * BLOCK}});
}

TEST_CASE("External file cache gives a file version the block size set when the cache starts holding it",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	Connection con(db);
	CountingSourceFileSystem large_fs;
	CountingSourceFileSystem small_fs;
	ExternalFileCache cache(*db.instance);
	constexpr idx_t SMALL = 32 * 1024;
	constexpr idx_t SIZE = 3 * BLOCK + 100;
	TestFile large_file("external_file_cache_large_blocks.bin", SIZE);
	TestFile small_file("external_file_cache_small_blocks.bin", SIZE);
	auto large = large_file.Open(cache, large_fs);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_remote_min_block_size = 32768"));
	auto small = small_file.Open(cache, small_fs);
	auto reopened = large_file.Open(cache, large_fs);
	REQUIRE(large->BlockSize() == BLOCK);
	REQUIRE(reopened->BlockSize() == BLOCK);
	REQUIRE(small->BlockSize() == SMALL);

	auto pin = cache.Pin(*small, 5);
	REQUIRE(pin.Size() == SMALL);
	REQUIRE(HoldsExpectedBytesAt(pin, 5 * SMALL));
	REQUIRE(cache.Pin(*large, 3).Size() == 100);
	REQUIRE(cache.Pin(*small, SIZE / SMALL).Size() == 100);
	for (auto &file : {large, small}) {
		const auto block_size = file->BlockSize();
		auto pins = cache.PinRange(*file, block_size - 10, block_size + 20);
		REQUIRE(pins.size() == 3);
		idx_t at = block_size - 10;
		for (auto &range_pin : pins) {
			REQUIRE(HoldsExpectedBytesAt(range_pin, at));
			at += range_pin.Size();
		}
		REQUIRE(at == 2 * block_size + 10);
		auto bytes = cache.PinBytes(*file, block_size - 10, 20);
		REQUIRE(bytes.Size() == 20);
		REQUIRE(HoldsExpectedBytesAt(bytes, block_size - 10));
	}
	for (auto &read : small_fs.TakeReads()) {
		REQUIRE(read.first % SMALL == 0);
	}
	for (auto &read : large_fs.TakeReads()) {
		REQUIRE(read.first % BLOCK == 0);
	}
}

TEST_CASE("External file cache fetches a long run in pieces of the remote or local max block size",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(4));
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_remote_max_block_size = 1048576"));
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = 524288"));
	ExternalFileCache cache(*db.instance);
	constexpr idx_t SIZE = 4ULL * 1024ULL * 1024ULL;
	for (const bool on_disk : {false, true}) {
		CountingSourceFileSystem fs;
		TestFile file(on_disk ? "external_file_cache_local_pieces.bin" : "external_file_cache_remote_pieces.bin", SIZE);
		auto cached = file.Open(cache, fs, "v1", on_disk);
		auto pins = cache.PinRange(*cached, 0, SIZE);
		REQUIRE(pins.size() == SIZE / BLOCK);
		const idx_t piece = on_disk ? 524288 : 1048576;
		auto reads = fs.TakeReads();
		REQUIRE(reads.size() == SIZE / piece);
		for (auto &read : reads) {
			REQUIRE(read.second == piece);
		}
	}
}

TEST_CASE("External file cache range pins fetch the runs and pieces of a range concurrently", "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(4));
	constexpr idx_t FULL = 3 * PIECE_BLOCKS;
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_concurrent_runs.bin", FULL * BLOCK + 100);
	auto cached = file.Open(cache, fs);
	for (idx_t block = PIECE_BLOCKS / 2; block < PIECE_BLOCKS; block++) {
		cache.Pin(*cached, block);
	}
	fs.TakeReads();

	fs.Hold(true);
	vector<FilePin> pins;
	TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
	executor.ScheduleTask([&]() { pins = cache.PinRange(*cached, 0, FULL * BLOCK + 100); },
	                      "ExternalFileCacheTestTask");
	const bool concurrent = fs.AwaitReadsFor(4, absl::Seconds(30));
	fs.Hold(false);
	executor.WorkOnTasks();
	REQUIRE(concurrent);
	REQUIRE(pins.size() == FULL + 1);
	for (idx_t block = 0; block <= FULL; block++) {
		REQUIRE(HoldsExpectedBytes(pins[block], block));
	}
	auto reads = fs.TakeReads();
	REQUIRE(reads.size() == 4);
	idx_t covered = 0;
	for (auto &read : reads) {
		REQUIRE(read.second <= PIECE_SIZE);
		covered += read.second;
	}
	REQUIRE(covered == (FULL - PIECE_BLOCKS / 2) * BLOCK + 100);
}

TEST_CASE("External file cache fetches the pieces of long runs when the scheduler has no workers",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	constexpr idx_t RUN = 2 * PIECE_BLOCKS + PIECE_BLOCKS / 2;
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_no_workers_pieces.bin", RUN * BLOCK);
	{
		auto cached = file.Open(cache, fs);
		cache.Prefetch(*cached, 0, RUN * BLOCK);
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, RUN - 1), RUN - 1));
		auto pins = cache.PinRange(*cached, 0, RUN * BLOCK);
		REQUIRE(pins.size() == RUN);
		for (idx_t block = 0; block < RUN; block++) {
			REQUIRE(HoldsExpectedBytes(pins[block], block));
		}
		REQUIRE(fs.TakeReads().size() == 3);
	}
	auto changed = file.Open(cache, fs, "v2");
	auto pins = cache.PinRange(*changed, 0, RUN * BLOCK);
	REQUIRE(pins.size() == RUN);
	for (idx_t block = 0; block < RUN; block++) {
		REQUIRE(HoldsExpectedBytes(pins[block], block));
	}
	REQUIRE(fs.TakeReads().size() == 3);
}

TEST_CASE("External file cache range pins fetch the missing blocks of a range in one request",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_range.bin", 20 * BLOCK + 10);
	auto cached = file.Open(cache, fs);
	cache.Pin(*cached, 5);
	fs.TakeReads();

	auto pins = cache.PinRange(*cached, 2 * BLOCK + 100, 10 * BLOCK);
	REQUIRE(pins.size() == 11);
	idx_t at = 2 * BLOCK + 100;
	for (auto &pin : pins) {
		REQUIRE(HoldsExpectedBytesAt(pin, at));
		at += pin.Size();
	}
	REQUIRE(at == 12 * BLOCK + 100);
	auto reads = fs.TakeReads();
	REQUIRE(reads.size() == 1);
	REQUIRE(reads[0] == make_pair(2 * BLOCK, 11 * BLOCK));

	REQUIRE(cache.TryPinRange(*cached, 2 * BLOCK, 11 * BLOCK).size() == 11);
	REQUIRE(cache.TryPinRange(*cached, 0, 3 * BLOCK).empty());
	REQUIRE(fs.ReadCount() == 0);
}

TEST_CASE("External file cache range read uses a response that forbids reuse once, without workers",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_no_store.bin", 8 * BLOCK);
	auto cached = file.Open(cache, fs);
	fs.NoStore(true);
	{
		auto pins = cache.PinRange(*cached, 0, 8 * BLOCK);
		REQUIRE(pins.size() == 8);
		for (idx_t i = 0; i < pins.size(); i++) {
			REQUIRE(HoldsExpectedBytes(pins[i], i));
		}
		REQUIRE(fs.ReadCount() == 1);
		REQUIRE_FALSE(cache.IsCached(*cached, 3 * BLOCK, BLOCK));
	}
	REQUIRE(cache.GetStatistics().used == 0);
	auto pin = cache.Pin(*cached, 3);
	REQUIRE(HoldsExpectedBytes(pin, 3));
	REQUIRE(fs.ReadCount() == 2);
}

TEST_CASE("External file cache readers of prefetched blocks run the fetches when the scheduler has no workers",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_no_workers.bin", 16 * BLOCK);
	auto cached = file.Open(cache, fs);

	cache.Prefetch(*cached, 0, 8 * BLOCK);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 3), 3));
	cache.Prefetch(*cached, 8 * BLOCK, 4 * BLOCK);
	cache.Prefetch(*cached, 12 * BLOCK, 4 * BLOCK);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 14), 14));
	auto pins = cache.PinRange(*cached, 0, 16 * BLOCK);
	REQUIRE(pins.size() == 16);
	for (idx_t block = 0; block < 16; block++) {
		REQUIRE(HoldsExpectedBytes(pins[block], block));
	}
	REQUIRE(fs.ReadCount() == 3);

	const weak_ptr<InputFile> opened(cached);
	cached.reset();
	REQUIRE(opened.expired());
}

TEST_CASE("External file cache drops pinned blocks of a forgotten file with their last pin", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_forget.bin", 4 * BLOCK);
	auto cached = file.Open(cache, fs);
	auto held = cache.Pin(*cached, 1);
	cache.Pin(*cached, 2);
	REQUIRE(cache.GetStatistics().used == 2 * BLOCK);

	cache.ForgetFile(file.path);
	REQUIRE(HoldsExpectedBytes(held, 1));
	REQUIRE_FALSE(cache.IsCached(*cached, BLOCK, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, 2 * BLOCK, BLOCK));
	REQUIRE(cache.GetStatistics().used == BLOCK);
	held.Reset();
	REQUIRE(cache.GetStatistics().used == 0);
	ExternalFileCacheFileInfo info;
	REQUIRE_FALSE(cache.TryGetFile(file.path, info));
}

TEST_CASE("External file cache gives up the queued fetches of a file it forgets", "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_forget_queued.bin", 8 * BLOCK);
	const auto cached = file.Open(cache, fs);
	cache.Prefetch(*cached, 0, 8 * BLOCK);
	REQUIRE(cache.IsCached(*cached, 0, 8 * BLOCK));
	cache.ForgetFile(file.path);
	REQUIRE(fs.ReadCount() == 0);
	REQUIRE_FALSE(cache.IsCached(*cached, 0, BLOCK));
	REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, 3), 3));
	REQUIRE(fs.TakeReads() == vector<pair<idx_t, idx_t>> {{3 * BLOCK, BLOCK}});

	// their bytes are no longer in flight
	const string path = "external_file_cache_forget_in_flight.bin";
	constexpr idx_t SIZE = ExternalFileCache::MAX_FILE_IN_FLIGHT;
	ExternalFileCacheFileInfo info;
	info.validation.file_size = SIZE;
	info.validation.version_tag = "v1";
	const auto large = cache.OpenFile(path, info, true, nullptr);
	cache.Prefetch(*large, 0, SIZE);
	REQUIRE(cache.IsCached(*large, 0, SIZE));
	cache.ForgetFile(path);
	REQUIRE_FALSE(cache.IsCached(*large, 0, BLOCK));
	cache.Prefetch(*large, 0, SIZE);
	REQUIRE(cache.IsCached(*large, 0, SIZE));
}

TEST_CASE("External file cache gives up the fetches of a file it forgets that wait for their turn",
          "[external_file_cache]") {
	constexpr idx_t PIECES = ExternalFileCache::MAX_BURST / PIECE_SIZE;
	DuckDB db(nullptr);
	TaskScheduler::GetScheduler(*db.instance).SetAsyncThreads(2 * PIECES);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile kept_file("external_file_cache_turn_kept.bin", PIECES * PIECE_SIZE);
	const TestFile forgotten_file("external_file_cache_turn_forgotten.bin", 4 * PIECE_SIZE);
	const auto kept = kept_file.Open(cache, fs);
	const auto forgotten = forgotten_file.Open(cache, fs);

	fs.Hold(true);
	PrefetchNeeded(cache, *kept, 0, PIECES * PIECE_SIZE);
	fs.AwaitReads(PIECES);
	PrefetchNeeded(cache, *forgotten, 0, 4 * PIECE_SIZE);
	const bool gated = !fs.AwaitReadsFor(PIECES + 1, absl::Milliseconds(200));
	auto forgetting = std::async(std::launch::async, [&] { cache.ForgetFile(forgotten_file.path); });
	const bool in_time = forgetting.wait_for(std::chrono::seconds(30)) == std::future_status::ready;
	fs.Hold(false);
	forgetting.get();
	REQUIRE(gated);
	REQUIRE(in_time);
	for (idx_t block = 0; block < PIECES * PIECE_BLOCKS; block += PIECE_BLOCKS) {
		REQUIRE(HoldsExpectedBytes(cache.Pin(*kept, block), block));
	}
	REQUIRE(fs.ReadCount() == PIECES);
}

TEST_CASE("External file cache gives up the fetches that wait for their turn when it stops", "[external_file_cache]") {
	constexpr idx_t PIECES = ExternalFileCache::MAX_BURST / PIECE_SIZE;
	constexpr idx_t WAITING = 4;
	DuckDB db(nullptr);
	TaskScheduler::GetScheduler(*db.instance).SetAsyncThreads(2 * PIECES);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_turn_stopped.bin", (PIECES + WAITING) * PIECE_SIZE);
	const auto cached = file.Open(cache, fs);

	fs.Hold(true);
	PrefetchNeeded(cache, *cached, 0, (PIECES + WAITING) * PIECE_SIZE);
	fs.AwaitReads(PIECES);
	const bool gated = !fs.AwaitReadsFor(PIECES + 1, absl::Milliseconds(200));
	auto stopping = std::async(std::launch::async, [&] { cache.StopFetching(); });
	const auto given_up = [&] {
		idx_t pieces = 0;
		for (idx_t piece = 0; piece < PIECES + WAITING; piece++) {
			pieces += !cache.IsCached(*cached, piece * PIECE_SIZE, PIECE_SIZE);
		}
		return pieces;
	};
	const bool in_time = EventuallyTrue([&] { return given_up() == WAITING; });
	fs.Hold(false);
	stopping.get();
	REQUIRE(gated);
	REQUIRE(in_time);
	REQUIRE(fs.ReadCount() == PIECES);
}

namespace {

void WriteBlocks(ExternalFileCacheAppender &appender, idx_t size) {
	vector<data_t> bytes(size);
	for (idx_t i = 0; i < size; i++) {
		bytes[i] = ExpectedByte(i);
	}
	appender.Append(bytes.data(), size);
}

shared_ptr<InputFile> OpenToRead(ExternalFileCache &cache, CountingSourceFileSystem &fs, const TestFile &file) {
	shared_ptr<FileHandle> handle = fs.OpenFile(TestServicesContext(), file.path,
	                                            FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);
	ExternalFileCacheFileInfo info;
	info.validation.file_size = handle->GetFileSize();
	return cache.OpenFile(file.path, info, false, std::move(handle));
}

} // namespace

TEST_CASE("External file cache shares the blocks a writer created once the file is published",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_written.bin", 2 * BLOCK + 100);
	{
		ExternalFileCacheAppender appender(cache.CreateWrittenFile(file.path));
		WriteBlocks(appender, 2 * BLOCK + 100);
		appender.Finish();
	}
	auto cached = OpenToRead(cache, fs, file);
	REQUIRE(cached->GetSize() == 2 * BLOCK + 100);
	for (idx_t block = 0; block < 3; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(pin.Size() == (block == 2 ? 100 : BLOCK));
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	REQUIRE(fs.ReadCount() == 0);
}

TEST_CASE("External file cache drops the blocks of a written file that is abandoned", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_abandoned.bin", 2 * BLOCK);
	{
		ExternalFileCacheAppender appender(cache.CreateWrittenFile(file.path));
		WriteBlocks(appender, 2 * BLOCK);
		REQUIRE(cache.GetStatistics().used == 2 * BLOCK);
		appender.Abandon();
	}
	REQUIRE(cache.GetStatistics().used == 0);
	auto cached = OpenToRead(cache, fs, file);
	auto pin = cache.Pin(*cached, 1);
	REQUIRE(HoldsExpectedBytes(pin, 1));
	REQUIRE(fs.ReadCount() == 1);
}

TEST_CASE("External file cache appender publishes a written file at the size appended, or drops it",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_appended.bin", 2 * BLOCK + 100);
	vector<uint8_t> data(2 * BLOCK + 100);
	for (idx_t i = 0; i < data.size(); i++) {
		data[i] = ExpectedByte(i);
	}
	{
		ExternalFileCacheAppender appender(cache.CreateWrittenFile(file.path));
		appender.Append(data.data(), 1000);
		appender.Append(data.data() + 1000, data.size() - 1000);
		REQUIRE(appender.Size() == data.size());
		appender.Finish();
	}
	auto cached = OpenToRead(cache, fs, file);
	REQUIRE(cached->GetSize() == data.size());
	for (idx_t block = 0; block < 3; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	REQUIRE(fs.ReadCount() == 0);
	cached.reset();
	cache.ForgetFile(file.path);

	ExternalFileCacheAppender abandoned(cache.CreateWrittenFile(file.path));
	abandoned.Append(data.data(), BLOCK + 1);
	REQUIRE(cache.GetStatistics().used == 2 * BLOCK);
	abandoned.Abandon();
	REQUIRE(cache.GetStatistics().used == 0);
}

TEST_CASE("External file cache knows a published written file as the version its writer names",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	ExternalFileCache cache(*db.instance);
	const string path = "external_file_cache_versioned.bin";
	const auto modified = Timestamp::FromEpochSeconds(1700000000);
	{
		ExternalFileCacheAppender appender(cache.CreateWrittenFile(path));
		vector<uint8_t> data(BLOCK + 10, 7);
		appender.Append(data.data(), data.size());
		appender.Finish("\"etag-1\"", modified);
	}
	ExternalFileCacheFileInfo found;
	REQUIRE(cache.TryGetFile(path, found));
	REQUIRE(found.validation.file_size == BLOCK + 10);
	REQUIRE(found.validation.version_tag == "\"etag-1\"");
	REQUIRE(found.validation.last_modified == modified);

	auto reopened = cache.OpenFile(path, found, false, nullptr);
	REQUIRE(reopened->Info().validation.version_tag == "\"etag-1\"");
	REQUIRE(cache.IsCached(*reopened, 0, BLOCK + 10));
}

TEST_CASE("External file cache opens a file that is being written as its source has it", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_being_written.bin", 2 * BLOCK);
	ExternalFileCacheFileInfo info;
	{
		ExternalFileCacheAppender appender(cache.CreateWrittenFile(file.path));
		WriteBlocks(appender, BLOCK + 100);
		REQUIRE_FALSE(cache.TryGetFile(file.path, info));
		REQUIRE(cache.GetCachedFileInformation().empty());
		for (const bool validate : {false, true}) {
			const auto opened = validate ? file.Open(cache, fs) : OpenToRead(cache, fs, file);
			REQUIRE(opened->GetSize() == 2 * BLOCK);
			REQUIRE(HoldsExpectedBytes(cache.Pin(*opened, 1), 1));
		}
		REQUIRE(fs.ReadCount() == 2);
		appender.Finish("v2");
	}
	REQUIRE(cache.TryGetFile(file.path, info));
	REQUIRE(info.validation.version_tag == "v2");
	REQUIRE(info.validation.file_size == BLOCK + 100);
	REQUIRE(cache.IsCached(*cache.OpenFile(file.path, info, true, nullptr), 0, BLOCK + 100));

	// a writer that went without an end leaves nothing behind
	cache.CreateWrittenFile(file.path);
	REQUIRE_FALSE(cache.TryGetFile(file.path, info));
	file.Open(cache, fs);
	REQUIRE(cache.TryGetFile(file.path, info));
	REQUIRE(info.validation.file_size == 2 * BLOCK);
}

namespace {

//! Serves remote://<path> from the local file at <path>, counting the opens that were handed a version to expect
class RemoteTestFileSystem : public LocalFileSystem {
public:
	static constexpr const char *PREFIX = "remote://";

	string GetName() const override {
		return "RemoteTestFileSystem";
	}
	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, PREFIX);
	}
	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		return LocalFileSystem::OpenFile(context, Local(path), flags);
	}
	void MoveFile(Context &context, const string &source, const string &target) override {
		LocalFileSystem::MoveFile(context, Local(source), Local(target));
	}
	void RemoveFile(Context &context, const string &filename) override {
		LocalFileSystem::RemoveFile(context, Local(filename));
	}
	bool TryRemoveFile(Context &context, const string &filename) override {
		if (filename == failing_removal) {
			throw IOException("cannot remove \"%s\"", filename);
		}
		return LocalFileSystem::TryRemoveFile(context, Local(filename));
	}
	bool RemoveDirectoryExtended(Context &context, const string &directory,
	                             const RemoveDirectoryOptions &options) override {
		return LocalFileSystem::RemoveDirectoryExtended(context, Local(directory), options);
	}

	//! The version an upload gets, as an object store's ETag
	static constexpr const char *UPLOAD_TAG = "\"upload\"";
	string GetVersionTag(FileHandle &handle) override {
		return UPLOAD_TAG;
	}
	timestamp_t GetLastModifiedTime(FileHandle &handle) override {
		return Timestamp::FromEpochSeconds(1700000100);
	}
	//! An aborted upload leaves no file, as an aborted multipart upload does
	void AbortFileWrite(FileHandle &handle) override {
		const auto path = handle.GetPath();
		handle.Close();
		LocalFileSystem::TryRemoveFile(TestServicesContext(), path);
		aborted_writes++;
	}

	atomic<idx_t> versioned_opens {0};
	atomic<idx_t> aborted_writes {0};
	//! A removal of this path fails
	string failing_removal;

protected:
	bool SupportsOpenFileExtended() const override {
		return true;
	}
	unique_ptr<FileHandle> OpenFileExtended(Context &context, const OpenFileInfo &file, FileOpenFlags flags) override {
		if (file.extended_info && file.extended_info->options.count("etag")) {
			versioned_opens++;
		}
		return OpenFile(context, file.path, flags);
	}

private:
	static string Local(const string &path) {
		return path.substr(strlen(PREFIX));
	}
};

//! Publishes [path] as a file the external file cache knows at version "v1"
void PublishVersion(ExternalFileCache &cache, const string &path, idx_t size) {
	ExternalFileCacheAppender appender(cache.CreateWrittenFile(path));
	WriteBlocks(appender, size);
	appender.Finish("v1", Timestamp::FromEpochSeconds(1700000000));
}

//! Writes the bytes [from, to) of the test pattern through the windows of [writer], committing a varying share of each
void WriteThrough(FileWriter &writer, idx_t from, idx_t to) {
	for (idx_t written = from; written < to;) {
		const auto window = writer.Window();
		const auto count = MinValue(window.size, MinValue(to - written, 1000 + written % 7000));
		for (idx_t i = 0; i < count; i++) {
			window.data[i] = ExpectedByte(written + i);
		}
		writer.Commit(count, 0);
		written += count;
	}
}

//! Whether the local file at [path] holds the first [size] bytes of the test pattern, and nothing else
bool HoldsUploadedBytes(const string &path, idx_t size) {
	auto &local = TestLocalFileSystem();
	auto handle = local.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	if (NumericCast<idx_t>(handle->GetFileSize()) != size) {
		return false;
	}
	vector<uint8_t> data(size);
	handle->Read(data.data(), size, 0);
	for (idx_t i = 0; i < size; i++) {
		if (data[i] != ExpectedByte(i)) {
			return false;
		}
	}
	return true;
}

} // namespace

TEST_CASE("External file cache reads remote files without copies when the configuration disables the local file system",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_local_disabled");
	auto &local = TestLocalFileSystem();
	if (local.DirectoryExists(directory)) {
		local.RemoveDirectory(directory);
	}
	DBConfig config;
	LimitMemory(config, 8, directory);
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_local_disabled.bin", 32 * BLOCK);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET disabled_filesystems = 'LocalFileSystem'"));

	auto cached = file.Open(cache, fs);
	for (idx_t round = 0; round < 2; round++) {
		for (idx_t block = 0; block < 32; block++) {
			REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
		}
	}
	REQUIRE(cache.GetStatistics().spilled == 0);
	REQUIRE(!local.DirectoryExists(directory));
}

TEST_CASE("External file cache fetches the blocks it keeps copies of again once the configuration disables the local "
          "file system",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_local_disabled_later");
	auto &local = TestLocalFileSystem();
	if (local.DirectoryExists(directory)) {
		local.RemoveDirectory(directory);
	}
	DBConfig config;
	LimitMemory(config, 8, directory);
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_local_disabled_later.bin", 32 * BLOCK);
	auto cached = file.Open(cache, fs);
	for (idx_t block = 0; block < 32; block++) {
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
	}
	const auto kept = cache.GetStatistics().spilled;
	REQUIRE(kept > 0);

	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET disabled_filesystems = 'LocalFileSystem'"));
	const auto reads = fs.ReadCount();
	for (idx_t block = 0; block < 32; block++) {
		REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
	}
	REQUIRE(fs.ReadCount() >= reads + kept);
	REQUIRE(cache.GetStatistics().spilled == kept);
	cached.reset();
	cache.ForgetFile(file.path);
	REQUIRE(local.DirectoryExists(local.JoinPath(directory, BlockCopyStore::DIRECTORY)));
}

TEST_CASE("The database filesystem reads remote files through the external file cache and forgets the ones it changes",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto owned = make_uniq<RemoteTestFileSystem>();
	auto &remote = *owned;
	fs.RegisterSubSystem(std::move(owned));
	auto &cache = ExternalFileCache::Get(*db.instance);
	TestFile file("database_fs_remote.bin", 2 * BLOCK + 10);
	const string path = RemoteTestFileSystem::PREFIX + file.path;
	ExternalFileCacheFileInfo info;

	auto fetched = fs.OpenBlockFile(path);
	REQUIRE(fetched->GetSize() == 2 * BLOCK + 10);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*fetched, 1), 1));
	REQUIRE(remote.versioned_opens == 0);

	PublishVersion(cache, path, 2 * BLOCK + 10);
	auto known = fs.OpenBlockFile(path);
	REQUIRE(remote.versioned_opens == 1);
	REQUIRE(cache.IsCached(*known, 0, 2 * BLOCK + 10));

	fs.OpenFile(path, FileFlags::FILE_FLAGS_READ)->Close();
	REQUIRE(cache.TryGetFile(path, info));
	fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE)->Close();
	REQUIRE_FALSE(cache.TryGetFile(path, info));

	const string moved = path + ".moved";
	PublishVersion(cache, path, BLOCK);
	PublishVersion(cache, moved, BLOCK);
	fs.MoveFile(path, moved);
	REQUIRE_FALSE(cache.TryGetFile(path, info));
	REQUIRE_FALSE(cache.TryGetFile(moved, info));

	PublishVersion(cache, moved, BLOCK);
	REQUIRE(fs.TryRemoveFile(moved));
	REQUIRE_FALSE(cache.TryGetFile(moved, info));
	PublishVersion(cache, moved, BLOCK);
	REQUIRE_FALSE(fs.TryRemoveFile(moved));
	REQUIRE(cache.TryGetFile(moved, info));

	TestFile removed("database_fs_removed.bin", BLOCK);
	TestFile batch("database_fs_batch.bin", BLOCK);
	const string removed_path = RemoteTestFileSystem::PREFIX + removed.path;
	const string batch_path = RemoteTestFileSystem::PREFIX + batch.path;
	PublishVersion(cache, removed_path, BLOCK);
	PublishVersion(cache, batch_path, BLOCK);
	fs.RemoveFile(removed_path);
	fs.RemoveFiles({batch_path});
	REQUIRE_FALSE(cache.TryGetFile(removed_path, info));
	REQUIRE_FALSE(cache.TryGetFile(batch_path, info));

	TestFile before_failure("database_fs_before_failure.bin", BLOCK);
	const string before_failure_path = RemoteTestFileSystem::PREFIX + before_failure.path;
	remote.failing_removal = before_failure_path + ".failing";
	PublishVersion(cache, before_failure_path, BLOCK);
	REQUIRE_THROWS(fs.RemoveFiles({before_failure_path, remote.failing_removal}));
	REQUIRE_FALSE(cache.TryGetFile(before_failure_path, info));
	remote.failing_removal.clear();

	REQUIRE_FALSE(fs.OpenBlockFile(file.path));
	const string memory = string(MemoryFileSystem::PREFIX) + "database_fs.bin";
	auto writer = fs.OpenFileWriter(memory);
	writer->Window().data[0] = 1;
	writer->Commit(1, 0);
	writer->Close();
	REQUIRE(fs.OpenBlockFile(memory));
}

TEST_CASE("The database filesystem forgets the cached files below a remote directory it removes",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	fs.RegisterSubSystem(make_uniq<RemoteTestFileSystem>());
	auto &cache = ExternalFileCache::Get(*db.instance);
	auto &local = TestLocalFileSystem();
	const auto directory = TestCreatePath("database_fs_directory");
	local.CreateDirectory(directory);
	const auto inside = local.JoinPath(directory, "inside.bin");
	local.OpenFile(inside, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW)->Close();
	const string remote_directory = RemoteTestFileSystem::PREFIX + directory;
	const string remote_inside = RemoteTestFileSystem::PREFIX + inside;
	const string remote_beside = remote_directory + "_beside.bin";
	PublishVersion(cache, remote_inside, BLOCK);
	PublishVersion(cache, remote_beside, BLOCK);

	fs.RemoveDirectory(remote_directory);
	REQUIRE_FALSE(local.DirectoryExists(directory));
	ExternalFileCacheFileInfo info;
	REQUIRE_FALSE(cache.TryGetFile(remote_inside, info));
	REQUIRE(cache.TryGetFile(remote_beside, info));
}

TEST_CASE("The database filesystem uploads a remote file from the cache blocks its writer fills",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto owned = make_uniq<RemoteTestFileSystem>();
	auto &remote = *owned;
	fs.RegisterSubSystem(std::move(owned));
	auto &cache = ExternalFileCache::Get(*db.instance);
	auto &local = TestLocalFileSystem();
	const auto local_path = TestCreatePath("database_fs_upload.bin");
	const string path = RemoteTestFileSystem::PREFIX + local_path;
	constexpr idx_t SIZE = 2 * BLOCK + 10;
	ExternalFileCacheFileInfo info;

	// the uploads the process has in flight count the file while it is written
	const auto idle = DatabaseFileSystem::GetPendingUploads();
	const auto pending_files = [&] {
		return DatabaseFileSystem::GetPendingUploads().files - idle.files;
	};
	const auto pending_bytes = [&] {
		return DatabaseFileSystem::GetPendingUploads().bytes - idle.bytes;
	};
	cache.SetEnabled(false);
	auto uncached = fs.OpenFileWriter(path);
	WriteThrough(*uncached, 0, SIZE);
	REQUIRE(pending_files() == 1);
	REQUIRE(pending_bytes() == SIZE);
	uncached->Close();
	REQUIRE(pending_files() == 0);
	REQUIRE(pending_bytes() == 0);
	REQUIRE(HoldsUploadedBytes(local_path, SIZE));
	REQUIRE_FALSE(cache.TryGetFile(path, info));
	cache.SetEnabled(true);
	auto writer = fs.OpenFileWriter(path);
	REQUIRE(writer);
	WriteThrough(*writer, 0, SIZE);
	REQUIRE(pending_files() == 1);
	REQUIRE(pending_bytes() == SIZE);
	writer->Close();
	REQUIRE(pending_files() == 0);
	REQUIRE(pending_bytes() == 0);
	REQUIRE(HoldsUploadedBytes(local_path, SIZE));
	REQUIRE(cache.TryGetFile(path, info));
	REQUIRE(info.validation.file_size == SIZE);
	REQUIRE(info.validation.version_tag == RemoteTestFileSystem::UPLOAD_TAG);
	auto written = fs.OpenBlockFile(path);
	REQUIRE(remote.versioned_opens == 1);
	REQUIRE(cache.IsCached(*written, 0, SIZE));
	REQUIRE(HoldsExpectedBytes(cache.Pin(*written, 2), 2));

	const string aborted = path + ".aborted";
	auto aborting = fs.OpenFileWriter(aborted);
	WriteThrough(*aborting, 0, BLOCK + 1);
	aborting->Abort();
	REQUIRE(remote.aborted_writes == 1);
	REQUIRE(pending_files() == 0);
	REQUIRE(pending_bytes() == 0);
	REQUIRE_FALSE(cache.TryGetFile(aborted, info));
	REQUIRE_FALSE(local.FileExists(local_path + ".aborted"));

	const string dropped = path + ".dropped";
	{
		auto dropping = fs.OpenFileWriter(dropped);
		WriteThrough(*dropping, 0, 10);
	}
	REQUIRE(remote.aborted_writes == 2);
	REQUIRE(pending_files() == 0);
	REQUIRE(pending_bytes() == 0);
	REQUIRE_FALSE(cache.TryGetFile(dropped, info));

	// a stream writes into the blocks of a kept file, and hands the large writes of any other to the upload
	vector<data_t> bytes(4 * BLOCK + 10);
	for (idx_t i = 0; i < bytes.size(); i++) {
		bytes[i] = ExpectedByte(i);
	}
	const auto crc = static_cast<uint32_t>(absl::ComputeCrc32c({const_char_ptr_cast(bytes.data()), bytes.size()}));
	for (const bool cached : {true, false}) {
		cache.SetEnabled(cached);
		BufferedFileWriter stream(fs, path, fs.OpenFileWriter(path));
		stream.WriteData(bytes.data(), 100);
		stream.WriteData(bytes.data() + 100, bytes.size() - 100);
		REQUIRE(stream.GetTotalWritten() == bytes.size());
		REQUIRE(stream.Checksum() == crc);
		REQUIRE(pending_bytes() == bytes.size());
		stream.Close();
		REQUIRE(HoldsUploadedBytes(local_path, bytes.size()));
		REQUIRE(cache.TryGetFile(path, info) == cached);
	}
	cache.SetEnabled(true);
	{
		BufferedFileWriter unclosed(fs, dropped, fs.OpenFileWriter(dropped));
		unclosed.WriteData(bytes.data(), bytes.size());
	}
	REQUIRE(remote.aborted_writes == 3);
	REQUIRE(pending_files() == 0);
	REQUIRE_FALSE(local.FileExists(local_path + ".dropped"));

	cache.SetEnabled(false);
	auto disabled = fs.OpenFileWriter(path);
	WriteThrough(*disabled, 0, BLOCK);
	disabled->Close();
	REQUIRE(HoldsUploadedBytes(local_path, BLOCK));
	REQUIRE_FALSE(cache.TryGetFile(path, info));
}

#ifdef SDB_FAULT_INJECTION
TEST_CASE("A remote file whose writer gets no cache block uploads every byte", "[external_file_cache]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	fs.RegisterSubSystem(make_uniq<RemoteTestFileSystem>());
	auto &cache = ExternalFileCache::Get(*db.instance);
	const auto local_path = TestCreatePath("database_fs_upload_uncached.bin");
	const string path = RemoteTestFileSystem::PREFIX + local_path;
	constexpr idx_t SIZE = 3 * BLOCK + 10;
	absl::Cleanup clear = [] {
		FaultPoints::Clear();
	};

	auto writer = fs.OpenFileWriter(path);
	WriteThrough(*writer, 0, BLOCK + 5);
	REQUIRE(FaultPoints::Arm("remote_write_cache_block"));
	WriteThrough(*writer, BLOCK + 5, SIZE);
	writer->Close();
	REQUIRE(HoldsUploadedBytes(local_path, SIZE));
	ExternalFileCacheFileInfo info;
	REQUIRE_FALSE(cache.TryGetFile(path, info));
}
#endif

TEST_CASE("External file cache forgets files no one opens and holds no block of", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile with_block("external_file_cache_sweep_cached.bin", 2 * BLOCK);
	TestFile kept_open("external_file_cache_sweep_open.bin", 2 * BLOCK);
	cache.Pin(*with_block.Open(cache, fs), 0);
	auto open = kept_open.Open(cache, fs);

	ExternalFileCacheFileInfo info;
	info.validation.file_size = 100;
	info.validation.version_tag = "v1";
	for (idx_t i = 0; i < 3000; i++) {
		cache.OpenFile("unused_" + to_string(i), info, true, nullptr);
	}
	ExternalFileCacheFileInfo found;
	REQUIRE_FALSE(cache.TryGetFile("unused_0", found));
	REQUIRE(cache.TryGetFile(with_block.path, found));
	REQUIRE(cache.TryGetFile(kept_open.path, found));
	REQUIRE(cache.GetCachedFileInformation().size() == 1);
}

TEST_CASE("External file cache forgets no file while the copy of its bytes that readers share is in memory",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_sweep_copy.bin", 3 * BLOCK);
	auto &buffers = BufferManager::GetBufferManager(*db.instance);
	const auto evict = [&, limit = buffers.GetMaxMemory()](idx_t bytes) {
		buffers.SetMemoryLimit(buffers.GetUsedMemory() - bytes);
		buffers.SetMemoryLimit(limit);
	};
	constexpr idx_t OFFSET = BLOCK - 100;
	constexpr idx_t SIZE = BLOCK + 200;
	{
		const auto cached = file.Open(cache, fs, "v1", true);
		const auto copy = cached->PinCopy(OFFSET, SIZE);
		evict(3 * BLOCK);
		for (idx_t block = 0; block < 3; block++) {
			REQUIRE_FALSE(cache.IsCached(*cached, block * BLOCK, BLOCK));
		}
		REQUIRE(cache.IsHeld(*cached, OFFSET, SIZE));
	}
	cache.SweepFiles();
	ExternalFileCacheFileInfo info;
	REQUIRE(cache.TryGetFile(file.path, info));
	{
		const auto cached = file.Open(cache, fs, "v1", true);
		REQUIRE(HoldsExpectedBytesAt(cached->PinCopy(OFFSET, SIZE), OFFSET));
	}
	REQUIRE(fs.ReadCount() == 1);

	evict(BLOCK);
	cache.SweepFiles();
	REQUIRE_FALSE(cache.TryGetFile(file.path, info));
}

TEST_CASE("Disabling the external file cache drops blocks of backed files and keeps in-memory ones",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_disable.bin", 4 * BLOCK);
	auto cached = file.Open(cache, fs);
	auto held = cache.Pin(*cached, 0);
	cache.Pin(*cached, 1);
	auto memory = cache.CreateUnbackedFile("memory://disable.bin");
	AppendBlocks(memory, 1, [](idx_t) { return 7; });

	cache.SetEnabled(false);
	REQUIRE_FALSE(cache.IsEnabled());
	REQUIRE(HoldsExpectedBytes(held, 0));
	REQUIRE_FALSE(cache.IsCached(*cached, 0, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*cached, BLOCK, BLOCK));
	REQUIRE(cache.TryPinRange(*memory, 0, BLOCK)[0].Ptr()[BLOCK - 1] == 7);
	held.Reset();
	REQUIRE(cache.GetStatistics().used == BLOCK);
	cache.SetEnabled(true);
	REQUIRE(cache.IsEnabled());
}

TEST_CASE("External file cache shares no blocks of a file opened while it was off", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_opened_off.bin", 2 * BLOCK);
	cache.SetEnabled(false);
	const auto opened_off = file.Open(cache, fs);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*opened_off, 0), 0));

	cache.SetEnabled(true);
	ExternalFileCacheFileInfo info;
	REQUIRE_FALSE(cache.TryGetFile(file.path, info));
	REQUIRE(cache.GetCachedFileInformation().empty());
	const auto opened_on = file.Open(cache, fs);
	REQUIRE_FALSE(cache.IsCached(*opened_on, 0, BLOCK));
	REQUIRE(HoldsExpectedBytes(cache.Pin(*opened_on, 0), 0));
	REQUIRE(fs.ReadCount() == 2);
	REQUIRE(cache.GetCachedFileInformation().size() == 1);
}

TEST_CASE("A file open through a disable of the external file cache shares its blocks, which the next disable drops",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_disabled_twice.bin", 2 * BLOCK);
	const auto opened = file.Open(cache, fs);
	cache.SetEnabled(false);
	cache.SetEnabled(true);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*opened, 0), 0));
	const auto reopened = file.Open(cache, fs);
	REQUIRE(cache.IsCached(*reopened, 0, BLOCK));
	REQUIRE(fs.ReadCount() == 1);
	cache.SetEnabled(false);
	REQUIRE_FALSE(cache.IsCached(*opened, 0, BLOCK));
	REQUIRE_FALSE(cache.IsCached(*reopened, 0, BLOCK));
	cache.SetEnabled(true);
}

TEST_CASE("A file open through a disable of the external file cache is checked again before an open without "
          "validation trusts it",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	const TestFile file("external_file_cache_unconfirmed.bin", 2 * BLOCK);
	const auto open_unvalidated = [&](const string &version) {
		shared_ptr<FileHandle> handle = fs.OpenFile(TestServicesContext(), file.path,
		                                            FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);
		ExternalFileCacheFileInfo info;
		info.validation.file_size = handle->GetFileSize();
		info.validation.version_tag = version;
		return cache.OpenFile(file.path, info, false, std::move(handle));
	};
	const auto opened = file.Open(cache, fs);
	cache.SetEnabled(false);
	cache.SetEnabled(true);
	REQUIRE(HoldsExpectedBytes(cache.Pin(*opened, 0), 0));
	ExternalFileCacheFileInfo known;
	REQUIRE_FALSE(cache.TryGetFile(file.path, known));

	const auto same = open_unvalidated("v1");
	REQUIRE(cache.IsCached(*same, 0, BLOCK));
	REQUIRE(fs.ReadCount() == 1);
	REQUIRE(cache.TryGetFile(file.path, known));

	cache.SetEnabled(false);
	cache.SetEnabled(true);
	const auto rewritten = open_unvalidated("v2");
	REQUIRE(cache.TryGetFile(file.path, known));
	REQUIRE(known.validation.version_tag == "v2");
	REQUIRE(HoldsExpectedBytes(cache.Pin(*rewritten, 0), 0));
	REQUIRE(fs.ReadCount() == 2);
}

TEST_CASE("External file cache never lets the buffer pool evict a pinned block", "[external_file_cache]") {
	DBConfig config;
	LimitMemory(config, 16, "");
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_pinned.bin", 64 * BLOCK);
	auto cached = file.Open(cache, fs);

	vector<FilePin> pins;
	for (idx_t block = 0; block < 4; block++) {
		pins.push_back(cache.Pin(*cached, block));
	}
	for (idx_t block = 4; block < 64; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
	for (idx_t block = 0; block < 4; block++) {
		REQUIRE(HoldsExpectedBytes(pins[block], block));
		REQUIRE(cache.IsCached(*cached, block * BLOCK, BLOCK));
	}
	REQUIRE(cache.GetStatistics().used <= 16 * BLOCK);
}

TEST_CASE("External file cache pins a fetched last block with only the bytes of its file", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile partial("external_file_cache_partial.bin", BLOCK + 1000);

	auto cached = partial.Open(cache, fs);
	auto single = cache.Pin(*cached, 1);
	REQUIRE(single.Size() == 1000);
	REQUIRE(HoldsExpectedBytes(single, 1));
	single.Reset();
	cached.reset();
	cache.ForgetFile(partial.path);

	cached = partial.Open(cache, fs);
	auto pins = cache.PinRange(*cached, 0, BLOCK + 1000);
	REQUIRE(pins.size() == 2);
	REQUIRE(pins[1].Size() == 1000);
	REQUIRE(HoldsExpectedBytes(pins[1], 1));
}

TEST_CASE("External file cache pins fail with the read error and later pins fetch again", "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_failure.bin", 4 * BLOCK);
	auto cached = file.Open(cache, fs);

	fs.Fail(1);
	REQUIRE_THROWS_WITH(cache.Pin(*cached, 1), Catch::Contains("injected read failure"));
	auto pin = cache.Pin(*cached, 1);
	REQUIRE(HoldsExpectedBytes(pin, 1));

	fs.Fail(1);
	cache.Prefetch(*cached, 2 * BLOCK, BLOCK);
	auto prefetched = cache.Pin(*cached, 2);
	REQUIRE(HoldsExpectedBytes(prefetched, 2));
}

TEST_CASE("External file cache gives back the blocks of a fetch piece that never ran after another piece failed",
          "[external_file_cache]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	constexpr idx_t PIECE_BLOCKS = PIECE_SIZE / BLOCK;
	TestFile file("external_file_cache_cancelled_piece.bin", 2 * PIECE_BLOCKS * BLOCK);
	auto cached = file.Open(cache, fs);

	fs.Fail(1);
	REQUIRE_THROWS_WITH(cache.PinRange(*cached, 0, 2 * PIECE_BLOCKS * BLOCK), Catch::Contains("injected read failure"));
	REQUIRE(!cache.IsCached(*cached, PIECE_BLOCKS * BLOCK, BLOCK));
	auto pin = cache.Pin(*cached, PIECE_BLOCKS);
	REQUIRE(HoldsExpectedBytes(pin, PIECE_BLOCKS));
}

TEST_CASE("External file cache keeps evicted blocks of remote files in temporary files and reads them back",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_remote_copies");
	DBConfig config;
	LimitMemory(config, 8, directory);
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_remote_copies.bin", 32 * BLOCK);
	auto cached = file.Open(cache, fs);

	for (idx_t block = 0; block < 32; block++) {
		cache.Pin(*cached, block);
	}
	REQUIRE(fs.ReadCount() == 32);
	REQUIRE(cache.GetStatistics().spilled > 0);
	REQUIRE(cache.GetStatistics().evictions > 0);
	REQUIRE(CountFiles(directory, ".block") == 0);
	for (idx_t round = 0; round < 3; round++) {
		for (idx_t block = 0; block < 32; block++) {
			auto pin = cache.Pin(*cached, block);
			REQUIRE(HoldsExpectedBytes(pin, block));
		}
	}
	REQUIRE(fs.ReadCount() == 32);
	REQUIRE(cache.GetStatistics().spill_reads > 0);
	REQUIRE(cache.GetStatistics().spilled <= 32);

	cached.reset();
	cache.ForgetFile(file.path);
	auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
	REQUIRE(cache.GetStatistics().used == 0);
	REQUIRE(buffer_manager.GetUsedSwap() == 0);
}

TEST_CASE("External file cache keeps the end of a fetched file in a buffer of its own size and a copy of it once it "
          "left memory",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_tail");
	DBConfig config;
	LimitMemory(config, 8, directory);
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_tail.bin", 32 * BLOCK + 1000);
	auto cached = file.Open(cache, fs);
	const auto tail_memory = BufferManager::GetAllocSize(1000);
	REQUIRE(tail_memory < BLOCK);

	{
		auto tail = cache.Pin(*cached, 32);
		REQUIRE(tail.Size() == 1000);
		REQUIRE(HoldsExpectedBytesAt(tail, 32 * BLOCK));
	}
	REQUIRE(cache.GetStatistics().used == tail_memory);
	REQUIRE(fs.ReadCount() == 1);

	cache.MarkUnused(*cached, 32 * BLOCK, 1000);
	for (idx_t round = 0; round < 2; round++) {
		for (idx_t block = 0; block < 32; block++) {
			auto pin = cache.Pin(*cached, block);
			REQUIRE(HoldsExpectedBytes(pin, block));
		}
	}
	REQUIRE(fs.ReadCount() == 33);
	REQUIRE(CountFiles(directory, ".block") == 0);
	auto tail = cache.Pin(*cached, 32);
	REQUIRE(tail.Size() == 1000);
	REQUIRE(HoldsExpectedBytesAt(tail, 32 * BLOCK));
	REQUIRE(fs.ReadCount() == 33);

	TestFile tiny("external_file_cache_tiny.bin", 47);
	auto tiny_cached = tiny.Open(cache, fs);
	const auto before = cache.GetStatistics().used;
	auto bytes = cache.Pin(*tiny_cached, 0);
	REQUIRE(bytes.Size() == 47);
	REQUIRE(HoldsExpectedBytesAt(bytes, 0));
	REQUIRE(cache.GetStatistics().used <= before + BufferManager::GetAllocSize(47));
}

TEST_CASE("External file cache drops evicted blocks of remote files when external_file_cache_spill_size is 0",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_no_copies");
	DBConfig config;
	LimitMemory(config, 8, directory);
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_spill_size = 0"));
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_no_copies.bin", 32 * BLOCK);
	auto cached = file.Open(cache, fs);
	for (idx_t round = 0; round < 2; round++) {
		for (idx_t block = 0; block < 32; block++) {
			REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
		}
	}
	REQUIRE(fs.ReadCount() > 32);
	REQUIRE(cache.GetStatistics().spilled == 0);
	REQUIRE(BufferManager::GetBufferManager(*db.instance).GetUsedSwap() == 0);
}

TEST_CASE("External file cache drops evicted blocks of remote files when external_file_cache_spill is off",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_spill_off");
	DBConfig config;
	LimitMemory(config, 8, directory);
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_spill = false"));
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_spill_off.bin", 32 * BLOCK);
	auto cached = file.Open(cache, fs);
	for (idx_t round = 0; round < 2; round++) {
		for (idx_t block = 0; block < 32; block++) {
			REQUIRE(HoldsExpectedBytes(cache.Pin(*cached, block), block));
		}
	}
	REQUIRE(fs.ReadCount() > 32);
	REQUIRE(cache.GetStatistics().spilled == 0);
	REQUIRE(BufferManager::GetBufferManager(*db.instance).GetUsedSwap() == 0);
}

namespace {

//! The temporary directory [name], empty
string EmptyTemporaryDirectory(const string &name) {
	const auto directory = TestCreatePath(name);
	auto &local = TestLocalFileSystem();
	if (local.DirectoryExists(directory)) {
		local.RemoveDirectory(directory);
	}
	return directory;
}

//! The files of the copies that have a name in the temporary directory [directory]
vector<string> NamedCopies(const string &directory) {
	auto &local = TestLocalFileSystem();
	const auto copies = local.JoinPath(directory, BlockCopyStore::DIRECTORY);
	vector<string> result;
	if (local.DirectoryExists(copies)) {
		local.ListFiles(copies, [&](const string &name, bool is_directory) {
			if (!is_directory) {
				result.push_back(local.JoinPath(copies, name));
			}
		});
	}
	return result;
}

//! The disk space a copy of a whole block takes
constexpr idx_t COPY_SIZE = 32 + BLOCK;

//! Pins the [blocks] blocks of [file] in the order [order] gives them, checking their bytes
template <class ORDER>
void PinBlocks(ExternalFileCache &cache, InputFile &file, idx_t blocks, ORDER &&order) {
	for (idx_t i = 0; i < blocks; i++) {
		const auto block = order(i);
		REQUIRE(HoldsExpectedBytes(cache.Pin(file, block), block));
	}
}

struct SmallDatabaseConfig {
	SmallDatabaseConfig(const string &directory, idx_t copy_limit) {
		LimitMemory(config, 8, directory);
		config.options.external_file_cache_spill_size = copy_limit;
	}
	DBConfig config;
};

//! A database whose buffer pool holds 8 blocks and evicts to [directory], with copies of at most [copy_limit] bytes
struct SmallDatabase : SmallDatabaseConfig {
	explicit SmallDatabase(const string &directory, idx_t copy_limit = DConstants::INVALID_INDEX)
	    : SmallDatabaseConfig(directory, copy_limit), db(nullptr, &config), cache(*db.instance) {
	}
	BufferManager &Buffers() {
		return BufferManager::GetBufferManager(*db.instance);
	}

	DuckDB db;
	CountingSourceFileSystem fs;
	ExternalFileCache cache;
};

//! Has [db] reach [directory], its temporary directory, which it has not used yet, through a file system whose faults
//! the test chooses
FaultyFileSystem &MakeFaulty(SmallDatabase &db, const string &directory) {
	auto owned = make_uniq<FaultyFileSystem>(directory);
	auto &faults = *owned;
	FileSystem::GetFileSystem(*db.db.instance).RegisterSubSystem(std::move(owned));
	return faults;
}

class HeldLookFileSystem : public FaultyFileSystem {
public:
	explicit HeldLookFileSystem(string root) : FaultyFileSystem(std::move(root)) {
	}

	FileExistence TryDirectoryExists(Context &context, const string &directory,
	                                 optional_ptr<ErrorData> error) override {
		if (hold) {
			looking.Hold();
		}
		return FaultyFileSystem::TryDirectoryExists(context, directory, error);
	}

	atomic<bool> hold {false};
	HeldStep looking;
};

class RemotePolicyFileSystem : public CachePolicyFileSystem {
public:
	bool OnDiskFile(FileHandle &handle) override {
		return false;
	}
};

} // namespace

TEST_CASE("External file cache finds the prefetch of a block that a reader or a drop met before it was scheduled",
          "[external_file_cache]") {
	using Reads = vector<pair<idx_t, idx_t>>;
	for (const bool drop : {false, true}) {
		const auto directory = EmptyTemporaryDirectory("external_file_cache_claimed");
		DBConfig config;
		config.SetOptionByName("threads", Value::BIGINT(1));
		LimitMemory(config, 64, directory);
		DuckDB db(nullptr, &config);
		auto owned = make_uniq<HeldLookFileSystem>(directory);
		auto &temporary = *owned;
		FileSystem::GetFileSystem(*db.instance).RegisterSubSystem(std::move(owned));
		CountingSourceFileSystem fs;
		ExternalFileCache cache(*db.instance);
		const TestFile file("external_file_cache_claimed.bin", 2 * BLOCK);
		const auto cached = file.Open(cache, fs);

		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET external_file_cache_spill = false"));
		fs.Fail(1);
		REQUIRE_THROWS_MATCHES(cache.Pin(*cached, 0), std::exception,
		                       ExceptionMatches(ExceptionType::IO, Catch::Contains("injected read failure")));
		REQUIRE(fs.TakeReads() == Reads {{0, BLOCK}});
		REQUIRE_NO_FAIL(con.Query("SET external_file_cache_spill = true"));

		const auto &memory = *cached->Blocks().Load(0);
		temporary.hold = true;
		auto prefetch = std::async(std::launch::async, [&] { cache.Prefetch(*cached, 0, 2 * BLOCK); });
		const bool claimed = EventuallyTrue([&] { return temporary.looking.reached && memory.IsLoading(); });
		auto waiter = std::async(std::launch::async, [&] {
			if (drop) {
				cache.ForgetFile(file.path);
				return true;
			}
			return HoldsExpectedBytes(cache.Pin(*cached, 0), 0);
		});
		const bool waits = EventuallyTrue([&] { return memory.IsAwaited(); });
		temporary.looking.released = true;
		prefetch.get();
		const bool in_time = waiter.wait_for(std::chrono::seconds(30)) == std::future_status::ready;
		const auto reads = fs.TakeReads();
		const bool correct = HoldsExpectedBytes(cache.Pin(*cached, 1), 1);
		const auto later_reads = fs.TakeReads();
		REQUIRE(waiter.get());
		REQUIRE(claimed);
		REQUIRE(waits);
		REQUIRE(in_time);
		REQUIRE(correct);
		REQUIRE(reads == (drop ? Reads {} : Reads {{0, 2 * BLOCK}}));
		REQUIRE(later_reads == (drop ? Reads {{BLOCK, BLOCK}} : Reads {}));
	}
}

TEST_CASE("External file cache reads the copies of evicted blocks of remote files that an earlier database left in "
          "its temporary directory",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_named_copies");
	TestFile file("external_file_cache_named_copies.bin", 32 * BLOCK);
	const auto forward = [](idx_t i) {
		return i;
	};
	const auto backward = [](idx_t i) {
		return 31 - i;
	};
	idx_t kept;
	{
		SmallDatabase first(directory);
		auto cached = file.Open(first.cache, first.fs);
		PinBlocks(first.cache, *cached, 32, forward);
		REQUIRE(first.fs.ReadCount() == 32);
		REQUIRE(first.cache.GetStatistics().spilled > 0);
		REQUIRE(CountFiles(directory, ".tmp") == 0);
	}
	// the blocks in memory at the close got no copy
	kept = NamedCopies(directory).size();
	REQUIRE(kept >= 16);
	REQUIRE(kept < 32);
	{
		SmallDatabase second(directory);
		auto cached = file.Open(second.cache, second.fs);
		PinBlocks(second.cache, *cached, 32, backward);
		REQUIRE(second.fs.ReadCount() == 32 - kept);
		REQUIRE(second.cache.GetStatistics().spill_reads >= kept);
	}
	REQUIRE(NamedCopies(directory).size() == 32);
	{
		SmallDatabase third(directory);
		auto cached = file.Open(third.cache, third.fs);
		PinBlocks(third.cache, *cached, 32, forward);
		REQUIRE(third.fs.ReadCount() == 0);
		REQUIRE(third.Buffers().GetUsedSwap() == 32 * COPY_SIZE);

		// bytes that are no longer the file's lose their copies
		cached.reset();
		third.cache.ForgetFile(file.path);
		REQUIRE(NamedCopies(directory).empty());
		REQUIRE(third.Buffers().GetUsedSwap() == 0);
	}
	{
		SmallDatabase fourth(directory);
		auto cached = file.Open(fourth.cache, fourth.fs);
		PinBlocks(fourth.cache, *cached, 32, forward);
	}
	// a copy of one version is never read for another
	SmallDatabase fifth(directory);
	auto cached = file.Open(fifth.cache, fifth.fs, "v2");
	PinBlocks(fifth.cache, *cached, 32, forward);
	REQUIRE(fifth.fs.ReadCount() == 32);
}

TEST_CASE("A file that changed after the cache learned its version is read and kept as the version it has now",
          "[external_file_cache]") {
	constexpr idx_t BLOCKS = 24;
	constexpr idx_t KNOWN = 2;
	const bool opened_early = GENERATE(false, true);
	const bool reads_ahead = GENERATE(false, true);
	const bool restarts = GENERATE(false, true);
	const auto directory = EmptyTemporaryDirectory("external_file_cache_changed");
	EFCTestFileGuard test_file("external_file_cache_changed.bin", string(BLOCKS * BLOCK, 'A'));
	const auto path = CACHING_TEST_REMOTE_PREFIX + test_file.GetPath();
	RemotePolicyFileSystem store;
	const auto replace = [&](char byte, const string &version_tag) {
		WriteTestContent(test_file.GetPath(), string(BLOCKS * BLOCK, byte));
		store.version_tag = version_tag;
	};
	const auto holds = [](CachingFileHandle &handle, idx_t block, char byte) {
		return ReadFull(handle, BLOCK, block * BLOCK) == string(BLOCK, byte);
	};
	const auto with_database = [&](auto &&callback) {
		DBConfig config;
		config.SetOptionByName("external_file_cache_remote_max_block_size", Value::UBIGINT(BLOCK));
		LimitMemory(config, 8, directory);
		DuckDB db(nullptr, &config);
		BoundFileSystem cfs_bound(store, db.instance->GetContext());
		CachingFileSystem cfs(cfs_bound, *db.instance);
		callback(db.instance->GetExternalFileCache(), [&](const OpenFileInfo &file) {
			return cfs.OpenFile(db.instance->GetContext(), file, FileFlags::FILE_FLAGS_READ);
		});
	};
	const auto restore = [&](auto &&open) {
		replace('A', "v1");
		const auto handle = open(MakeValidatingOpenFileInfo(path));
		for (idx_t block = 0; block < BLOCKS; block++) {
			REQUIRE(holds(*handle, block, 'A'));
		}
	};
	with_database([&](ExternalFileCache &cache, auto &&open) {
		{
			const auto handle = open(MakeTestOpenFileInfo(path));
			for (idx_t block = 0; block < KNOWN; block++) {
				REQUIRE(holds(*handle, block, 'A'));
			}
		}
		replace('B', "v2");
		const auto handle = open(MakeTestOpenFileInfo(path));
		if (opened_early) {
			handle->GetFileHandle();
		}
		REQUIRE(holds(*handle, 0, 'A'));
		REQUIRE(handle->GetVersionTag() == "v1");
		if (reads_ahead) {
			for (idx_t block = 0; block < KNOWN; block++) {
				REQUIRE(holds(*handle, block, 'A'));
			}
			handle->ReadAhead(BLOCK, KNOWN * BLOCK, 0);
			REQUIRE(handle->GetVersionTag() == "v2");
		}
		for (idx_t block = KNOWN; block < BLOCKS; block++) {
			REQUIRE(holds(*handle, block, 'B'));
		}
		REQUIRE(handle->GetVersionTag() == "v2");
		REQUIRE(holds(*handle, 0, 'B'));
		ExternalFileCacheFileInfo known;
		REQUIRE(cache.TryGetFile(path, known));
		REQUIRE(known.validation.version_tag == "v2");
		if (!restarts) {
			restore(open);
		}
	});
	if (restarts) {
		with_database([&](ExternalFileCache &, auto &&open) { restore(open); });
	}
}

TEST_CASE("A file that changed its size after the cache learned its version is read at the size it has now",
          "[external_file_cache]") {
	const bool grows = GENERATE(true, false);
	const bool download = GENERATE(false, true);
	const string shorter(2 * BLOCK + 100, grows ? 'A' : 'B');
	const string longer(4 * BLOCK, grows ? 'B' : 'A');
	const auto &before = grows ? shorter : longer;
	const auto &after = grows ? longer : shorter;
	DuckDB db = MakeCacheLocalFilesDB();
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(BLOCK)));
	EFCTrackingFileSystem tracking_fs;
	BoundFileSystem cfs_bound(tracking_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	EFCTestFileGuard test_file("external_file_cache_resized.bin", before);
	const auto open = [&](bool whole) {
		auto file = MakeTestOpenFileInfo(test_file.GetPath());
		file.extended_info->options["force_full_download"] = Value::BOOLEAN(whole);
		return cfs.OpenFile(db.instance->GetContext(), file, FileFlags::FILE_FLAGS_READ);
	};
	REQUIRE(ReadFull(*open(false), BLOCK) == before.substr(0, BLOCK));
	TestLocalFileSystem().RemoveFile(test_file.GetPath());
	WriteTestContent(test_file.GetPath(), after);
	if (!download) {
		const auto handle = open(false);
		REQUIRE(handle->GetFileSize() == before.size());
		REQUIRE(ReadFull(*handle, BLOCK) == before.substr(0, BLOCK));
		REQUIRE(ReadFull(*handle, BLOCK, BLOCK) == after.substr(BLOCK, BLOCK));
		REQUIRE(ReadFull(*handle, shorter.size()) == after.substr(0, shorter.size()));
		REQUIRE(handle->GetFileSize() == longer.size());
		if (grows) {
			REQUIRE(ReadSequential(*handle, 2 * after.size()) == after);
		} else {
			REQUIRE_THROWS_MATCHES(handle->Read(BLOCK, 2 * BLOCK), std::exception,
			                       ExceptionMatches(ExceptionType::IO, Catch::Contains("when it was opened")));
		}
	}
	const auto handle = open(download);
	REQUIRE(handle->GetFileSize() == after.size());
	REQUIRE(ReadFull(*handle, after.size()) == after);
}

TEST_CASE("A file that changed after the cache learned its version is described as the version read past the cache",
          "[external_file_cache]") {
	const bool sequential = GENERATE(false, true);
	const string before(BLOCK, 'A');
	const string after(2 * BLOCK, 'B');
	DuckDB db = MakeCacheLocalFilesDB();
	Connection con(db);
	CachePolicyFileSystem store;
	BoundFileSystem cfs_bound(store, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	EFCTestFileGuard test_file("external_file_cache_changed_uncached.bin", before);
	const auto open = [&] {
		return cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()),
		                    FileFlags::FILE_FLAGS_READ);
	};
	REQUIRE(ReadFull(*open(), before.size()) == before);
	const auto handle = open();
	WriteTestContent(test_file.GetPath(), after);
	store.version_tag = "v2";
	REQUIRE(handle->GetVersionTag() == "v1");
	REQUIRE(handle->GetFileSize() == before.size());
	REQUIRE_NO_FAIL(con.Query("SET enable_external_file_cache = false"));
	REQUIRE((sequential ? ReadSequential(*handle, after.size()) : ReadFull(*handle, after.size())) == after);
	REQUIRE(handle->GetVersionTag() == "v2");
	REQUIRE(handle->GetFileSize() == after.size());
}

TEST_CASE("External file cache fetches the blocks whose copies are damaged or gone again", "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_damaged_copies");
	TestFile file("external_file_cache_damaged_copies.bin", 32 * BLOCK);
	const auto forward = [](idx_t i) {
		return i;
	};
	{
		SmallDatabase first(directory);
		auto cached = file.Open(first.cache, first.fs);
		PinBlocks(first.cache, *cached, 32, forward);
	}
	auto copies = NamedCopies(directory);
	REQUIRE(copies.size() >= 16);
	const auto kept = copies.size();
	auto &local = TestLocalFileSystem();
	{
		auto truncated = local.OpenFile(copies[0], FileFlags::FILE_FLAGS_WRITE);
		truncated->Truncate(COPY_SIZE / 2);
		auto flipped = local.OpenFile(copies[1], FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
		data_t byte;
		flipped->Read(TestServicesContext(), &byte, 1, COPY_SIZE - 1);
		byte ^= 0xFF;
		flipped->Write(TestServicesContext(), &byte, 1, COPY_SIZE - 1);
		// the size of the buffer's header, which no cached block has, lies behind the magic bytes and the buffer's size
		auto shifted = local.OpenFile(copies[2], FileFlags::FILE_FLAGS_WRITE);
		uint64_t header_size = sizeof(uint64_t);
		shifted->Write(TestServicesContext(), &header_size, sizeof(header_size), 2 * sizeof(uint64_t));
	}
	const auto copy_directory = local.JoinPath(directory, BlockCopyStore::DIRECTORY);
	const auto stray = local.JoinPath(copy_directory, "stray");
	const auto empty = local.JoinPath(copy_directory, BlockCopyName {1, 2}.ToString());
	for (auto &path : {stray, empty}) {
		local.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE)->Close();
	}
	{
		SmallDatabase second(directory);
		auto cached = file.Open(second.cache, second.fs);
		PinBlocks(second.cache, *cached, 32, forward);
		REQUIRE(second.fs.ReadCount() == 32 - kept + 3);
		REQUIRE(!local.FileExists(stray));
		REQUIRE(!local.FileExists(empty));
	}
	// a copy removed after the database found it is fetched again too
	SmallDatabase third(directory);
	auto cached = file.Open(third.cache, third.fs);
	REQUIRE(HoldsExpectedBytes(third.cache.Pin(*cached, 0), 0));
	const auto reads = third.fs.ReadCount();
	for (auto &copy : NamedCopies(directory)) {
		local.RemoveFile(copy);
	}
	for (idx_t block = 1; block < 32; block++) {
		REQUIRE(HoldsExpectedBytes(third.cache.Pin(*cached, block), block));
	}
	REQUIRE(third.fs.ReadCount() == reads + 31);
}

TEST_CASE("External file cache copies that no block holds make room for new ones, the oldest first",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_copy_room");
	TestFile first_file("external_file_cache_copy_room_first.bin", 32 * BLOCK);
	TestFile second_file("external_file_cache_copy_room_second.bin", 32 * BLOCK);
	const auto forward = [](idx_t i) {
		return i;
	};
	{
		SmallDatabase first(directory);
		auto cached = first_file.Open(first.cache, first.fs);
		PinBlocks(first.cache, *cached, 32, forward);
	}
	REQUIRE(NamedCopies(directory).size() > 16);
	{
		// the copies an earlier database left beyond the limit go when the directory is first used
		SmallDatabase second(directory, 16 * COPY_SIZE);
		auto cached = second_file.Open(second.cache, second.fs);
		REQUIRE(HoldsExpectedBytes(second.cache.Pin(*cached, 0), 0));
		REQUIRE(second.Buffers().GetUsedSwap() <= 16 * COPY_SIZE);
		PinBlocks(second.cache, *cached, 32, forward);
		REQUIRE(second.Buffers().GetUsedSwap() <= 16 * COPY_SIZE);
	}
	// the copies of the second file, which its blocks held, pushed out those of the first
	REQUIRE(NamedCopies(directory).size() == 16);
	SmallDatabase third(directory);
	auto first_cached = first_file.Open(third.cache, third.fs);
	PinBlocks(third.cache, *first_cached, 32, forward);
	REQUIRE(third.fs.ReadCount() == 32);
	auto second_cached = second_file.Open(third.cache, third.fs);
	PinBlocks(third.cache, *second_cached, 32, forward);
	REQUIRE(third.fs.ReadCount() == 32 + 16);
}

TEST_CASE("External file cache copies make room for blocks that spill when the temporary directory is full",
          "[external_file_cache]") {
	for (const string version : {"v1", ""}) {
		const auto directory = EmptyTemporaryDirectory("external_file_cache_spill_room");
		TestFile first_file("external_file_cache_spill_room_first.bin", 16 * BLOCK);
		TestFile second_file("external_file_cache_spill_room_second.bin", 16 * BLOCK);
		const auto forward = [](idx_t i) {
			return i;
		};
		SmallDatabase db(directory);
		db.Buffers().SetSwapLimit(24 * COPY_SIZE);
		auto first_cached = first_file.Open(db.cache, db.fs, version);
		PinBlocks(db.cache, *first_cached, 16, forward);
		auto second_cached = second_file.Open(db.cache, db.fs, version);
		PinBlocks(db.cache, *second_cached, 16, forward);
		const auto copies = NamedCopies(directory).size();
		REQUIRE(copies > 16);

		auto memory = db.cache.CreateUnbackedFile("memory://external_file_cache_spill_room.bin");
		AppendBlocks(memory, 16, [](idx_t block) { return block + 1; });
		REQUIRE(db.cache.GetStatistics().spilled > 0);
		REQUIRE(db.Buffers().GetUsedSwap() <= 24 * COPY_SIZE);
		REQUIRE(NamedCopies(directory).size() < copies);
		for (idx_t block = 0; block < 16; block++) {
			auto pin = db.cache.Pin(*memory, block);
			REQUIRE(pin.Ptr()[0] == block + 1);
			REQUIRE(pin.Ptr()[BLOCK - 1] == block + 1);
		}
		const auto reads = db.fs.ReadCount();
		PinBlocks(db.cache, *first_cached, 16, forward);
		PinBlocks(db.cache, *second_cached, 16, forward);
		REQUIRE(db.fs.ReadCount() > reads);
	}
}

TEST_CASE("External file cache keeps the copies of blocks of a file without a version only while they live",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_unnamed_copies");
	TestFile file("external_file_cache_unnamed_copies.bin", 32 * BLOCK);
	{
		SmallDatabase db(directory);
		auto cached = file.Open(db.cache, db.fs, "");
		PinBlocks(db.cache, *cached, 32, [](idx_t i) { return i; });
		REQUIRE(db.cache.GetStatistics().spilled > 0);
		REQUIRE(!NamedCopies(directory).empty());
		REQUIRE(CountFiles(directory, ".tmp") == 0);
	}
	REQUIRE(NamedCopies(directory).empty());
	REQUIRE(CountFiles(directory, ".tmp") == 0);
}

TEST_CASE("External file cache removes the copies an earlier run left of blocks without a version",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_run_leftovers");
	auto &local = TestLocalFileSystem();
	const auto copies = local.JoinPath(directory, BlockCopyStore::DIRECTORY);
	local.CreateDirectory(directory);
	local.CreateDirectory(copies);
	const BlockCopyName name {BlockCopyName::OF_RUN | 1, 2};
	const auto leftover = local.JoinPath(copies, name.ToString());
	{
		const vector<data_t> bytes(COPY_SIZE, 1);
		auto handle = local.OpenFile(leftover, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		handle->Write(TestServicesContext(), const_cast<data_ptr_t>(bytes.data()), bytes.size(), 0);
	}
	TestFile file("external_file_cache_run_leftovers.bin", 32 * BLOCK);
	SmallDatabase db(directory);
	auto cached = file.Open(db.cache, db.fs);
	PinBlocks(db.cache, *cached, 32, [](idx_t i) { return i; });
	REQUIRE(!local.FileExists(leftover));
}

TEST_CASE("External file cache keeps the copies of blocks of a written file under the version it published",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_written_copies");
	TestFile written("external_file_cache_written_copies.bin", 4 * BLOCK);
	TestFile other("external_file_cache_written_copies_other.bin", 32 * BLOCK);
	{
		SmallDatabase db(directory);
		PublishVersion(db.cache, written.path, 4 * BLOCK);
		auto pushing = other.Open(db.cache, db.fs);
		PinBlocks(db.cache, *pushing, 32, [](idx_t i) { return i; });
	}
	SmallDatabase db(directory);
	auto cached = written.Open(db.cache, db.fs);
	PinBlocks(db.cache, *cached, 4, [](idx_t i) { return i; });
	REQUIRE(db.fs.ReadCount() == 0);
}

TEST_CASE("External file cache leaves no copies of the blocks read while it is off", "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_off_copies");
	TestFile file("external_file_cache_off_copies.bin", 32 * BLOCK);
	{
		SmallDatabase db(directory);
		db.cache.SetEnabled(false);
		auto cached = file.Open(db.cache, db.fs);
		PinBlocks(db.cache, *cached, 32, [](idx_t i) { return i; });
		REQUIRE(db.cache.GetStatistics().spilled > 0);
	}
	REQUIRE(NamedCopies(directory).empty());
}

TEST_CASE("External file cache evicts blocks of remote files when the temporary directory cannot be created",
          "[external_file_cache]") {
	const TestFile in_the_way("external_file_cache_no_directory", 10);
	const TestFile file("external_file_cache_no_directory.bin", 32 * BLOCK);
	for (const string version : {"v1", ""}) {
		SmallDatabase db(in_the_way.path + "/tmp");
		auto cached = file.Open(db.cache, db.fs, version);
		for (idx_t round = 0; round < 2; round++) {
			PinBlocks(db.cache, *cached, 32, [](idx_t i) { return i; });
		}
		REQUIRE(db.fs.ReadCount() > 32);
		REQUIRE(db.cache.GetStatistics().spilled == 0);
		REQUIRE(db.cache.GetStatistics().used <= 8 * BLOCK);
		REQUIRE(db.Buffers().GetUsedSwap() == 0);
	}
}

TEST_CASE("External file cache goes without the copies of blocks of remote files that it cannot write, read or remove",
          "[external_file_cache]") {
	const TestFile file("external_file_cache_faulty_copies.bin", 32 * BLOCK);
	const auto forward = [](idx_t i) {
		return i;
	};
	// encrypted temporary files keep the copies without names
	for (const bool encrypted : {false, true}) {
		const auto directory = EmptyTemporaryDirectory("external_file_cache_faulty_copies");
		SmallDatabase db(directory);
		if (encrypted) {
			Connection con(db.db);
			REQUIRE_NO_FAIL(con.Query("SET force_mbedtls_unsafe = true"));
			REQUIRE_NO_FAIL(con.Query("SET temp_file_encryption = true"));
		}
		auto &faults = MakeFaulty(db, directory);
		auto cached = file.Open(db.cache, db.fs);

		faults.failing_writes = NumericLimits<idx_t>::Maximum();
		PinBlocks(db.cache, *cached, 32, forward);
		REQUIRE(db.fs.ReadCount() == 32);
		REQUIRE(db.cache.GetStatistics().spilled == 0);
		REQUIRE(db.Buffers().GetUsedSwap() == 0);

		faults.failing_writes = 0;
		PinBlocks(db.cache, *cached, 32, forward);
		REQUIRE(db.cache.GetStatistics().spilled > 0);
		REQUIRE(NamedCopies(directory).empty() == encrypted);

		const auto reads = db.fs.ReadCount();
		faults.failing_reads = 3;
		PinBlocks(db.cache, *cached, 32, forward);
		REQUIRE(faults.failing_reads.load() == 0);
		REQUIRE(db.fs.ReadCount() == reads + 3);

		if (!encrypted) {
			faults.keeps_files = true;
			cached.reset();
			REQUIRE_NOTHROW(db.cache.ForgetFile(file.path));
			REQUIRE(db.Buffers().GetUsedSwap() == 0);
			faults.keeps_files = false;
		}
	}
}

TEST_CASE("External file cache finds the copies an earlier database left although its first look for them failed",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_retried_copies");
	const TestFile file("external_file_cache_retried_copies.bin", 32 * BLOCK);
	const auto forward = [](idx_t i) {
		return i;
	};
	{
		SmallDatabase first(directory);
		auto cached = file.Open(first.cache, first.fs);
		PinBlocks(first.cache, *cached, 32, forward);
	}
	REQUIRE(NamedCopies(directory).size() >= 16);
	SmallDatabase second(directory);
	auto &faults = MakeFaulty(second, directory);
	faults.failing_listings = 1;
	auto cached = file.Open(second.cache, second.fs);
	PinBlocks(second.cache, *cached, 32, forward);
	REQUIRE(faults.failing_listings.load() == 0);
	// the first eviction looks again
	REQUIRE(second.fs.ReadCount() < 32);
	REQUIRE(second.Buffers().GetUsedSwap() == NamedCopies(directory).size() * COPY_SIZE);
}

TEST_CASE("External file cache goes without the copies in a temporary directory it cannot write to",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_read_only_copies");
	const TestFile file("external_file_cache_read_only_copies.bin", 32 * BLOCK);
	const auto forward = [](idx_t i) {
		return i;
	};
	{
		SmallDatabase first(directory);
		auto cached = file.Open(first.cache, first.fs);
		PinBlocks(first.cache, *cached, 32, forward);
	}
	REQUIRE(NamedCopies(directory).size() >= 16);
	SmallDatabase second(directory);
	MakeFaulty(second, directory).read_only = true;
	auto cached = file.Open(second.cache, second.fs);
	PinBlocks(second.cache, *cached, 32, forward);
	REQUIRE(second.fs.ReadCount() == 32);
	REQUIRE(second.cache.GetStatistics().spilled == 0);
}

TEST_CASE("External file cache reads the copies in a temporary directory that is set after its first read",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_set_directory");
	const TestFile file("external_file_cache_set_directory.bin", 32 * BLOCK);
	vector<idx_t> copied;
	{
		SmallDatabase first(directory);
		auto cached = file.Open(first.cache, first.fs);
		PinBlocks(first.cache, *cached, 32, [](idx_t i) { return i; });
		for (idx_t block = 0; block < 32; block++) {
			if (first.cache.TryPinRange(*cached, block * BLOCK, BLOCK).empty()) {
				copied.push_back(block);
			}
		}
	}
	REQUIRE(copied.size() >= 16);
	REQUIRE(copied.back() != 31);
	SmallDatabase second(EmptyTemporaryDirectory("external_file_cache_set_directory_before"));
	auto cached = file.Open(second.cache, second.fs);
	PinBlocks(second.cache, *cached, 1, [](idx_t) { return idx_t(31); });
	REQUIRE(second.fs.ReadCount() == 1);
	Connection con(second.db);
	REQUIRE_NO_FAIL(con.Query("SET temp_directory = '" + directory + "'"));
	PinBlocks(second.cache, *cached, 4, [&](idx_t i) { return copied[i]; });
	REQUIRE(second.fs.ReadCount() == 1);
}

TEST_CASE("External file cache fetches evicted blocks again when the temporary files have no room or the file is local",
          "[external_file_cache]") {
	for (const bool local : {false, true}) {
		const auto directory = TestCreatePath("external_file_cache_dropped");
		DBConfig config;
		LimitMemory(config, 8, directory);
		DuckDB db(nullptr, &config);
		if (!local) {
			BufferManager::GetBufferManager(*db.instance).SetSwapLimit(2 * BLOCK);
		}
		CountingSourceFileSystem fs;
		ExternalFileCache cache(*db.instance);
		TestFile file("external_file_cache_dropped.bin", 32 * BLOCK);
		auto cached = file.Open(cache, fs, "v1", local);

		for (idx_t round = 0; round < 2; round++) {
			for (idx_t block = 0; block < 32; block++) {
				auto pin = cache.Pin(*cached, block);
				REQUIRE(HoldsExpectedBytes(pin, block));
			}
		}
		REQUIRE(fs.ReadCount() > 32);
		REQUIRE(BufferManager::GetBufferManager(*db.instance).GetUsedSwap() <= 2 * BLOCK);
		REQUIRE(cache.GetStatistics().used <= 8 * BLOCK);
	}
}

TEST_CASE("External file cache blocks of in-memory files spill to temporary files and are never dropped",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_unbacked_spill");
	DBConfig config;
	LimitMemory(config, 8, directory);
	DuckDB db(nullptr, &config);
	ExternalFileCache cache(*db.instance);
	auto file = cache.CreateUnbackedFile("memory://unbacked.bin");
	AppendBlocks(file, 32, [](idx_t block) { return block + 1; });
	REQUIRE(cache.GetStatistics().spilled > 0);
	REQUIRE(CountFiles(directory, ".block") == 0);
	const auto fetches = cache.GetStatistics().fetches;
	REQUIRE(file->ReadAhead(0, 32 * BLOCK, BLOCK) == 32 * BLOCK);
	REQUIRE(cache.GetStatistics().fetches == fetches);
	for (idx_t round = 0; round < 2; round++) {
		for (idx_t block = 0; block < 32; block++) {
			auto pin = cache.Pin(*file, block);
			REQUIRE(pin.Ptr()[0] == block + 1);
			REQUIRE(pin.Ptr()[BLOCK - 1] == block + 1);
		}
	}
	file.reset();
	REQUIRE(cache.GetStatistics().used == 0);
	REQUIRE(BufferManager::GetBufferManager(*db.instance).GetUsedSwap() == 0);
}

TEST_CASE("External file cache keeps external_file_cache_min_memory of remote blocks while operator blocks can spill",
          "[external_file_cache]") {
	DBConfig config;
	LimitMemory(config, 64, TestCreatePath("external_file_cache_min_memory"));
	config.SetOptionByName("threads", Value::BIGINT(1));
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_min_memory = '256KiB'"));
	auto setting = con.Query("SELECT current_setting('external_file_cache_min_memory')");
	REQUIRE(CHECK_COLUMN(setting, 0, {"256.0 KiB"}));
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile remote_file("external_file_cache_min_memory_remote.bin", 6 * BLOCK);
	TestFile local_file("external_file_cache_min_memory_local.bin", BLOCK);
	auto remote = remote_file.Open(cache, fs);
	auto local = local_file.Open(cache, fs, "v1", true);
	auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
	auto &pool = db.instance->GetBufferPool();
	const auto loaded = [&](const shared_ptr<InputFile> &file, idx_t blocks) {
		idx_t result = 0;
		for (idx_t block = 0; block < blocks; block++) {
			result += !cache.TryPinRange(*file, block * BLOCK, BLOCK).empty();
		}
		return result;
	};
	const auto allocate = [&] {
		return buffer_manager.Allocate(MemoryTag::HASH_TABLE, BLOCK - Storage::DEFAULT_BLOCK_HEADER_SIZE, false);
	};

	for (idx_t block = 0; block < 6; block++) {
		cache.Pin(*remote, block);
	}
	cache.Pin(*local, 0);
	buffer_manager.SetMemoryLimit(pool.GetUsedMemory() + BLOCK);
	const auto spillable = allocate().GetBlockHandle();
	vector<BufferHandle> pinned;
	pinned.push_back(allocate());
	REQUIRE(loaded(local, 1) == 0);
	REQUIRE(loaded(remote, 6) == 6);

	for (idx_t i = 0; i < 4; i++) {
		pinned.push_back(allocate());
	}
	REQUIRE(loaded(remote, 6) == 2);
	REQUIRE(!spillable->GetMemory().IsUnloaded());

	pinned.push_back(allocate());
	REQUIRE(spillable->GetMemory().IsUnloaded());
	REQUIRE(loaded(remote, 6) == 2);

	pinned.push_back(allocate());
	REQUIRE(loaded(remote, 6) == 1);

	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_min_memory = 0"));
	REQUIRE(pool.GetExternalFileCacheMinMemory() == 0);
	REQUIRE_NO_FAIL(con.Query("RESET external_file_cache_min_memory"));
	REQUIRE(pool.GetExternalFileCacheMinMemory() == pool.GetMaxMemory() / 20);
}

#ifdef SDB_FAULT_INJECTION
namespace {

void AwaitParked(const string &fault_point) {
	while (!FaultPoints::Armed(fault_point + ":parked")) {
		absl::SleepFor(absl::Milliseconds(1));
	}
}

struct ReadWhileParked {
	//! Whether the read waited for the parked thread instead of returning while it was parked
	bool waited;
	uint8_t first_byte;
};

//! Reads block [block] of [file] in a thread of its own while another thread is parked at [fault_point], then releases
//! the parked thread
ReadWhileParked ReadWhileParkedAt(ExternalFileCache &cache, const shared_ptr<InputFile> &file, idx_t block,
                                  const string &fault_point) {
	auto reader =
	    std::async(std::launch::async, [&] { return cache.PinRange(*file, block * BLOCK, BLOCK)[0].Ptr()[0]; });
	ReadWhileParked result;
	result.waited = reader.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout;
	REQUIRE(FaultPoints::Arm(fault_point + ":release"));
	result.first_byte = 0;
	REQUIRE_NOTHROW(result.first_byte = reader.get());
	return result;
}

} // namespace

TEST_CASE("External file cache reads an in-memory block while an eviction writes it to a temporary file",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_unload_window");
	DBConfig config;
	LimitMemory(config, 4, directory);
	DuckDB db(nullptr, &config);
	ExternalFileCache cache(*db.instance);
	auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
	auto file = cache.CreateUnbackedFile("memory://unload_window.bin");
	AppendBlocks(file, 2, [](idx_t block) { return block + 1; });
	absl::Cleanup clear = [] {
		FaultPoints::Clear();
	};
	REQUIRE(FaultPoints::Arm("block_unload_before_temporary_write"));
	auto evictor =
	    std::async(std::launch::async, [&] { return buffer_manager.Allocate(MemoryTag::IN_MEMORY_TABLE, 2 * BLOCK); });
	AwaitParked("block_unload_before_temporary_write");
	const idx_t victim = cache.TryPinRange(*file, 0, BLOCK).empty() ? 0 : 1;
	REQUIRE(cache.TryPinRange(*file, victim * BLOCK, BLOCK).empty());
	const auto read = ReadWhileParkedAt(cache, file, victim, "block_unload_before_temporary_write");
	BufferHandle allocated;
	REQUIRE_NOTHROW(allocated = evictor.get());
	REQUIRE(allocated.IsValid());
	REQUIRE(read.waited);
	REQUIRE(read.first_byte == victim + 1);
}

TEST_CASE("External file cache does not fetch a block again while an eviction writes the copy of it",
          "[external_file_cache]") {
	const auto directory = EmptyTemporaryDirectory("external_file_cache_copy_window");
	DBConfig config;
	LimitMemory(config, 4, directory);
	DuckDB db(nullptr, &config);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
	TestFile file("external_file_cache_copy_window.bin", 2 * BLOCK);
	auto cached = file.Open(cache, fs);
	PinBlocks(cache, *cached, 2, [](idx_t i) { return i; });
	REQUIRE(fs.ReadCount() == 2);
	absl::Cleanup clear = [] {
		FaultPoints::Clear();
	};
	REQUIRE(FaultPoints::Arm("block_unload_before_temporary_write"));
	auto evictor =
	    std::async(std::launch::async, [&] { return buffer_manager.Allocate(MemoryTag::IN_MEMORY_TABLE, 2 * BLOCK); });
	AwaitParked("block_unload_before_temporary_write");
	const idx_t victim = cache.TryPinRange(*cached, 0, BLOCK).empty() ? 0 : 1;
	REQUIRE(cache.TryPinRange(*cached, victim * BLOCK, BLOCK).empty());
	cache.Prefetch(*cached, victim * BLOCK, BLOCK);
	const auto read = ReadWhileParkedAt(cache, cached, victim, "block_unload_before_temporary_write");
	BufferHandle allocated;
	REQUIRE_NOTHROW(allocated = evictor.get());
	REQUIRE(allocated.IsValid());
	REQUIRE(read.waited);
	REQUIRE(read.first_byte == ExpectedByte(victim * BLOCK));
	REQUIRE(fs.ReadCount() == 2);
}

TEST_CASE("External file cache reads an in-memory block while another reader loads it back from its temporary file",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_load_window");
	DBConfig config;
	LimitMemory(config, 16, directory);
	DuckDB db(nullptr, &config);
	ExternalFileCache cache(*db.instance);
	auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
	auto file = cache.CreateUnbackedFile("memory://load_window.bin");
	AppendBlocks(file, 2, [](idx_t block) { return block + 1; });
	buffer_manager.SetMemoryLimit(buffer_manager.GetUsedMemory() - BLOCK);
	cache.Pin(*file, 1);
	REQUIRE(cache.TryPinRange(*file, 0, BLOCK).empty());
	absl::Cleanup clear = [] {
		FaultPoints::Clear();
	};
	REQUIRE(FaultPoints::Arm("block_load_before_loaded"));
	auto loader = std::async(std::launch::async, [&] { return cache.Pin(*file, 0).Ptr()[0]; });
	AwaitParked("block_load_before_loaded");
	const auto read = ReadWhileParkedAt(cache, file, 0, "block_load_before_loaded");
	uint8_t loaded = 0;
	REQUIRE_NOTHROW(loaded = loader.get());
	REQUIRE(loaded == 1);
	REQUIRE(read.waited);
	REQUIRE(read.first_byte == 1);
}
#endif

TEST_CASE("External file cache gives memory back to the buffer pool", "[external_file_cache]") {
	CountingSourceFileSystem fs;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='64MiB'"));
	auto &cache = ExternalFileCache::Get(*db.instance);
	constexpr idx_t FULL = BlockCountOf(16 * 1024 * 1024);
	TestFile file("external_file_cache_shrink.bin", FULL * BLOCK);
	auto cached = file.Open(cache, fs);
	for (idx_t block = 0; block < FULL; block++) {
		cache.Pin(*cached, block);
	}
	const auto filled = cache.GetStatistics().used;
	REQUIRE(filled == FULL * BLOCK);

	auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
	vector<BufferHandle> buffers;
	for (idx_t i = 0; i < 14; i++) {
		buffers.push_back(buffer_manager.Allocate(MemoryTag::IN_MEMORY_TABLE, 4ULL * 1024ULL * 1024ULL));
	}
	REQUIRE(cache.GetStatistics().used < filled);
	buffers.clear();
	for (idx_t block = 0; block < FULL; block++) {
		auto pin = cache.Pin(*cached, block);
		REQUIRE(HoldsExpectedBytes(pin, block));
	}
}

TEST_CASE("External file cache gives the memory of a dropped in-memory file back at once", "[external_file_cache]") {
	DuckDB db(nullptr);
	ExternalFileCache cache(*db.instance);
	for (idx_t round = 0; round < 2; round++) {
		auto file = cache.CreateUnbackedFile("memory://dropped.bin");
		AppendBlocks(file, 32, [](idx_t block) { return block + 1; });
		REQUIRE(cache.GetStatistics().used == 32 * BLOCK);
		file.reset();
		REQUIRE(cache.GetStatistics().used == 0);
	}
}

TEST_CASE("External file cache concurrent pins and evictions return the right bytes", "[external_file_cache]") {
	constexpr idx_t BLOCKS = 1024;
	for (const bool copies : {false, true}) {
		DBConfig config;
		LimitMemory(config, 256, copies ? TestCreatePath("external_file_cache_stress") : "");
		DuckDB db(nullptr, &config);
		CountingSourceFileSystem fs;
		ExternalFileCache cache(*db.instance);
		TestFile file("external_file_cache_stress.bin", BLOCKS * BLOCK);
		auto cached = file.Open(cache, fs);

		atomic<idx_t> wrong {0};
		TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
		for (idx_t t = 0; t < 16; t++) {
			executor.ScheduleTask(
			    [&, t]() {
				    uint64_t seed = t * 7919 + 1;
				    try {
					    for (idx_t i = 0; i < 400; i++) {
						    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
						    const auto block = (seed >> 33) % BLOCKS;
						    if (i % 3 == 0) {
							    auto pins = cache.TryPinRange(*cached, block * BLOCK, BLOCK);
							    if (!pins.empty() && !HoldsExpectedBytes(pins[0], block)) {
								    wrong++;
							    }
							    continue;
						    }
						    if (i % 7 == 0) {
							    cache.Prefetch(*cached, block * BLOCK, 4 * BLOCK);
						    }
						    if (i % 11 == 0) {
							    auto pins = cache.PinRange(*cached, block * BLOCK, 3 * BLOCK);
							    for (idx_t j = 0; j < pins.size(); j++) {
								    wrong += !HoldsExpectedBytes(pins[j], block + j);
							    }
							    continue;
						    }
						    auto pin = cache.Pin(*cached, block);
						    if (!HoldsExpectedBytes(pin, block)) {
							    wrong++;
						    }
					    }
				    } catch (std::exception &) {
					    wrong++;
				    }
			    },
			    "ExternalFileCacheTestTask");
		}
		executor.WorkOnTasks();
		REQUIRE(wrong == 0);
	}
}

TEST_CASE("External file cache serves concurrent pins of one block from memory and lets the block go after them",
          "[external_file_cache]") {
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile hot("external_file_cache_hot.bin", BLOCK);
	auto file = hot.Open(cache, fs);
	cache.Pin(*file, 0);
	const auto before = cache.GetStatistics();
	constexpr idx_t TASKS = 8;
	constexpr idx_t PINS = 10000;
	atomic<idx_t> wrong {0};
	TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
	for (idx_t task = 0; task < TASKS; task++) {
		executor.ScheduleTask(
		    [&]() {
			    for (idx_t i = 0; i < PINS; i++) {
				    auto pin = cache.Pin(*file, 0);
				    if (pin.Ptr()[0] != ExpectedByte(0) || pin.Ptr()[BLOCK - 1] != ExpectedByte(BLOCK - 1)) {
					    wrong++;
				    }
			    }
		    },
		    "ExternalFileCacheTestTask");
	}
	executor.WorkOnTasks();
	REQUIRE(wrong == 0);
	const auto after = cache.GetStatistics();
	REQUIRE(after.misses == before.misses);
	file.reset();
	cache.ForgetFile(hot.path);
	REQUIRE(cache.GetStatistics().used == 0);
}

TEST_CASE("External file cache pins of an in-memory file return the right bytes while it grows and spills",
          "[external_file_cache]") {
	DBConfig config;
	LimitMemory(config, 16, TestCreatePath("external_file_cache_growing_spill"));
	DuckDB db(nullptr, &config);
	ExternalFileCache cache(*db.instance);
	auto file = cache.CreateUnbackedFile("memory://growing.bin");
	constexpr idx_t BLOCKS = 256;
	constexpr idx_t RECENT = 6;
	const auto fill = [](idx_t block) {
		return static_cast<uint8_t>(block % 251 + 1);
	};
	atomic<idx_t> created {0};
	ExternalFileCacheAppender appender(file);
	vector<data_t> bytes(BLOCK);
	const auto create = [&](idx_t block) {
		memset(bytes.data(), fill(block), BLOCK);
		appender.Append(bytes.data(), BLOCK);
		created.store(block + 1, std::memory_order_release);
	};
	for (idx_t block = 0; block < RECENT; block++) {
		create(block);
	}
	atomic<bool> done {false};
	atomic<idx_t> wrong {0};
	TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
	for (idx_t task = 0; task < 3; task++) {
		executor.ScheduleTask(
		    [&, task]() {
			    uint64_t seed = task * 7919 + 1;
			    while (!done.load(std::memory_order_acquire)) {
				    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
				    const auto block = created.load(std::memory_order_acquire) - 1 - (seed >> 33) % RECENT;
				    auto pin = cache.Pin(*file, block);
				    if (pin.Ptr()[0] != fill(block) || pin.Ptr()[BLOCK - 1] != fill(block)) {
					    wrong++;
				    }
			    }
		    },
		    "ExternalFileCacheTestTask");
	}
	for (idx_t block = RECENT; block < BLOCKS; block++) {
		create(block);
	}
	done.store(true, std::memory_order_release);
	executor.WorkOnTasks();
	REQUIRE(wrong == 0);
	for (idx_t block = 0; block < BLOCKS; block++) {
		auto pin = cache.Pin(*file, block);
		REQUIRE(pin.Ptr()[0] == fill(block));
		REQUIRE(pin.Ptr()[BLOCK - 1] == fill(block));
	}
}

TEST_CASE("Instances sharing a temporary directory spill in-memory blocks to files of their own",
          "[external_file_cache]") {
	const auto directory = TestCreatePath("external_file_cache_shared_spill");
	constexpr idx_t FIT = 8;
	{
		DBConfig first_config;
		LimitMemory(first_config, FIT, directory);
		DBConfig second_config;
		LimitMemory(second_config, FIT, directory);
		DuckDB first(nullptr, &first_config);
		DuckDB second(nullptr, &second_config);
		vector<shared_ptr<InputFile>> files;
		for (auto db : {&first, &second}) {
			auto &cache = ExternalFileCache::Get(*db->instance);
			auto file = cache.CreateUnbackedFile("memory://shared_spill.bin");
			const auto fill = files.size() * 100 + 1;
			AppendBlocks(file, 4 * FIT, [&](idx_t block) { return fill + block; });
			REQUIRE(BufferManager::GetBufferManager(*db->instance).GetUsedSwap() > 0);
			files.push_back(std::move(file));
		}
		REQUIRE(CountFiles(directory, ".tmp") >= 2);
		for (idx_t i = 0; i < files.size(); i++) {
			auto &cache = ExternalFileCache::Get(*(i == 0 ? first : second).instance);
			for (idx_t block = 0; block < 4 * FIT; block++) {
				auto pin = cache.Pin(*files[i], block);
				REQUIRE(pin.Ptr()[0] == uint8_t(i * 100 + 1 + block));
				REQUIRE(pin.Ptr()[BLOCK - 1] == uint8_t(i * 100 + 1 + block));
			}
		}
	}
	REQUIRE(CountFiles(directory, ".tmp") == 0);
}

namespace {

double MillisecondsSince(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

uint8_t BenchByte(idx_t block) {
	return static_cast<uint8_t>(block % 251 + 1);
}

} // namespace

TEST_CASE("External file cache benchmark: concurrent reads of blocks evicted to temporary files",
          "[.][external_file_cache_bench]") {
	constexpr idx_t MEMORY_BLOCKS = 64;
	constexpr idx_t BLOCKS = 1024;
	constexpr idx_t READS = 256;
	vector<pair<string, string>> directories {
	    {"the test directory", TestCreatePath("external_file_cache_bench_spill")}};
	auto &local = TestLocalFileSystem();
	if (local.DirectoryExists("/dev/shm")) {
		directories.emplace_back("tmpfs", "/dev/shm/duckdb_external_file_cache_bench_spill_" + to_string(getpid()));
	}
	for (auto &directory : directories) {
		DBConfig config;
		LimitMemory(config, MEMORY_BLOCKS, directory.second);
		DuckDB db(nullptr, &config);
		ExternalFileCache cache(*db.instance);
		auto file = cache.CreateUnbackedFile("memory://bench_spill.bin");
		AppendBlocks(file, BLOCKS, BenchByte);
		for (idx_t block = 0; block < BLOCKS; block++) {
			cache.Pin(*file, block);
		}
		for (const idx_t readers : {idx_t(1), idx_t(8)}) {
			for (idx_t round = 0; round < 3; round++) {
				atomic<idx_t> wrong {0};
				const auto spill_reads = cache.GetStatistics().spill_reads;
				const auto start = std::chrono::steady_clock::now();
				TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
				for (idx_t reader = 0; reader < readers; reader++) {
					executor.ScheduleTask(
					    [&, reader]() {
						    uint64_t seed = (round * 8 + reader) * 7919 + 1;
						    for (idx_t i = 0; i < READS; i++) {
							    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
							    const auto block = (seed >> 33) % BLOCKS;
							    if (cache.Pin(*file, block).Ptr()[BLOCK - 1] != BenchByte(block)) {
								    wrong++;
							    }
						    }
					    },
					    "ExternalFileCacheBenchTask");
				}
				executor.WorkOnTasks();
				const auto elapsed = MillisecondsSince(start);
				REQUIRE(wrong == 0);
				const idx_t read = cache.GetStatistics().spill_reads - spill_reads;
				Printer::PrintF("temporary file reads (%s), %llu concurrent readers, round %llu: %llu blocks in %.1f "
				                "ms, %.0f MiB/s",
				                directory.first, readers, round, read, elapsed,
				                double(read * BLOCK) / (1024.0 * 1024.0) / (elapsed / 1000.0));
			}
		}
	}
}

TEST_CASE("External file cache benchmark: releasing the blocks of a 512 MiB in-memory file",
          "[.][external_file_cache_bench]") {
	constexpr idx_t BLOCKS = 4096;
	DuckDB db(nullptr);
	ExternalFileCache cache(*db.instance);
	for (idx_t round = 0; round < 5; round++) {
		auto file = cache.CreateUnbackedFile("memory://bench_release.bin");
		AppendBlocks(file, BLOCKS, BenchByte);
		REQUIRE(cache.GetStatistics().used == BLOCKS * BLOCK);
		const auto start = std::chrono::steady_clock::now();
		file.reset();
		const auto elapsed = MillisecondsSince(start);
		REQUIRE(cache.GetStatistics().used == 0);
		Printer::PrintF("releasing the blocks of a 512 MiB in-memory file, round %llu: %.2f ms", round, elapsed);
	}
}

TEST_CASE("External file cache benchmark: pins that evict while the buffer pool is full",
          "[.][external_file_cache_bench]") {
	constexpr idx_t BLOCKS = 1024;
	constexpr idx_t RESIDENT = 64;
	constexpr idx_t HEADROOM = 2ULL * 1024ULL * 1024ULL;
	CountingSourceFileSystem fs;
	DBConfig config;
	config.options.maximum_memory = 256ULL * 1024ULL * 1024ULL;
	DuckDB db(nullptr, &config);
	auto &cache = ExternalFileCache::Get(*db.instance);
	auto &buffer_manager = BufferManager::GetBufferManager(*db.instance);
	TestFile file("external_file_cache_bench_source.bin", BLOCKS * BLOCK);
	for (idx_t round = 0; round < 3; round++) {
		auto cached = file.Open(cache, fs, "v" + to_string(round));
		for (idx_t block = 0; block < RESIDENT; block++) {
			cache.Pin(*cached, block);
		}
		const auto used = buffer_manager.GetUsedMemory();
		const auto limit = buffer_manager.GetMaxMemory();
		const idx_t reserved = limit > used + HEADROOM ? limit - used - HEADROOM : 0;
		buffer_manager.ReserveMemory(reserved);
		const auto misses = cache.GetStatistics().misses;
		idx_t wrong = 0;
		const auto start = std::chrono::steady_clock::now();
		for (idx_t block = RESIDENT; block < BLOCKS; block++) {
			if (cache.Pin(*cached, block).Ptr()[0] != ExpectedByte(block * BLOCK)) {
				wrong++;
			}
		}
		const auto elapsed = MillisecondsSince(start);
		const idx_t missed = cache.GetStatistics().misses - misses;
		buffer_manager.FreeReservedMemory(reserved);
		REQUIRE(wrong == 0);
		Printer::PrintF("pins that evict with the buffer pool full, round %llu: %.1f us per block, %llu misses", round,
		                elapsed * 1000.0 / double(BLOCKS - RESIDENT), missed);
	}
}

TEST_CASE("External file cache benchmark: concurrent pins of one block and of distinct blocks",
          "[.][external_file_cache_bench]") {
	constexpr idx_t PINS = 500000;
	constexpr idx_t BLOCKS = 64;
	TestFile remote_file("external_file_cache_bench_pins.bin", BLOCKS * BLOCK);
	CountingSourceFileSystem fs;
	for (const idx_t threads : {idx_t(1), idx_t(8), idx_t(16), idx_t(32), idx_t(64)}) {
		DBConfig config;
		config.SetOptionByName("threads", Value::BIGINT(threads));
		DuckDB db(nullptr, &config);
		ExternalFileCache cache(*db.instance);
		auto memory_file = cache.CreateUnbackedFile("memory://bench_pins.bin");
		AppendBlocks(memory_file, BLOCKS, BenchByte);
		auto remote = remote_file.Open(cache, fs);
		cache.PinRange(*remote, 0, BLOCKS * BLOCK);
		for (const bool one_block : {true, false}) {
			for (const bool in_memory : {true, false}) {
				const auto &file = in_memory ? memory_file : remote;
				atomic<idx_t> wrong {0};
				const auto start = std::chrono::steady_clock::now();
				TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
				for (idx_t thread = 0; thread < threads; thread++) {
					executor.ScheduleTask(
					    [&, thread]() {
						    const auto block = one_block ? 0 : thread % BLOCKS;
						    const auto expected = in_memory ? BenchByte(block) : ExpectedByte(block * BLOCK);
						    idx_t mismatches = 0;
						    for (idx_t i = 0; i < PINS; i++) {
							    mismatches += cache.Pin(*file, block).Ptr()[0] != expected;
						    }
						    wrong += mismatches;
					    },
					    "ExternalFileCacheBenchTask");
				}
				executor.WorkOnTasks();
				const auto elapsed = MillisecondsSince(start);
				REQUIRE(wrong == 0);
				Printer::PrintF("pins of %s of %s file, %llu threads: %.1f M pins/s, %.1f ns per pin and unpin in a "
				                "thread",
				                one_block ? "one block" : "distinct blocks", in_memory ? "an in-memory" : "a remote",
				                threads, double(threads * PINS) / elapsed / 1000.0, elapsed * 1000000.0 / double(PINS));
			}
		}
	}
}

TEST_CASE("External file cache benchmark: concurrent buffer manager pins of one buffer and of distinct buffers",
          "[.][external_file_cache_bench]") {
	constexpr idx_t PINS = 500000;
	constexpr idx_t BLOCKS = 64;
	for (const idx_t threads : {idx_t(1), idx_t(8), idx_t(16), idx_t(32), idx_t(64)}) {
		DBConfig config;
		config.SetOptionByName("threads", Value::BIGINT(threads));
		DuckDB db(nullptr, &config);
		auto &buffers = BufferManager::GetBufferManager(*db.instance);
		vector<shared_ptr<BlockHandle>> handles;
		for (idx_t block = 0; block < BLOCKS; block++) {
			auto buffer = buffers.Allocate(MemoryTag::IN_MEMORY_TABLE, BLOCK, false);
			memset(buffer.GetDataMutable(), BenchByte(block), BLOCK);
			handles.push_back(buffer.GetBlockHandle());
		}
		for (const bool one_block : {true, false}) {
			atomic<idx_t> wrong {0};
			const auto start = std::chrono::steady_clock::now();
			TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
			for (idx_t thread = 0; thread < threads; thread++) {
				executor.ScheduleTask(
				    [&, thread]() {
					    const auto block = one_block ? 0 : thread % BLOCKS;
					    auto handle = handles[block];
					    idx_t mismatches = 0;
					    for (idx_t i = 0; i < PINS; i++) {
						    mismatches += buffers.Pin(handle).Ptr()[0] != BenchByte(block);
					    }
					    wrong += mismatches;
				    },
				    "BufferManagerBenchTask");
			}
			executor.WorkOnTasks();
			const auto elapsed = MillisecondsSince(start);
			REQUIRE(wrong == 0);
			Printer::PrintF("buffer manager pins of %s, %llu threads: %.1f M pins/s, %.1f ns per pin and unpin in a "
			                "thread",
			                one_block ? "one buffer" : "distinct buffers", threads,
			                double(threads * PINS) / elapsed / 1000.0, elapsed * 1000000.0 / double(PINS));
		}
	}
}

TEST_CASE("External file cache benchmark: concurrent buffer manager allocations and frees",
          "[.][external_file_cache_bench]") {
	constexpr idx_t ALLOCATIONS = 20000;
	for (const idx_t threads : {idx_t(1), idx_t(8), idx_t(32), idx_t(64)}) {
		DBConfig config;
		config.SetOptionByName("threads", Value::BIGINT(threads));
		DuckDB db(nullptr, &config);
		auto &buffers = BufferManager::GetBufferManager(*db.instance);
		const auto start = std::chrono::steady_clock::now();
		TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
		for (idx_t thread = 0; thread < threads; thread++) {
			executor.ScheduleTask(
			    [&]() {
				    for (idx_t i = 0; i < ALLOCATIONS; i++) {
					    auto buffer = buffers.Allocate(MemoryTag::HASH_TABLE, BLOCK, true);
					    buffer.GetDataMutable()[0] = 1;
				    }
			    },
			    "BufferManagerAllocateBenchTask");
		}
		executor.WorkOnTasks();
		const auto elapsed = MillisecondsSince(start);
		Printer::PrintF("buffer manager allocations, %llu threads: %.2f M allocations/s, %.1f ns per allocation in a "
		                "thread",
		                threads, double(threads * ALLOCATIONS) / elapsed / 1000.0,
		                elapsed * 1000000.0 / double(ALLOCATIONS));
	}
}

TEST_CASE("A remote row source has the cache fetch its next batch while its reader is still in the batch before",
          "[external_file_cache]") {
	DuckDB db = MakeCacheLocalFilesDB();
	auto &context = db.instance->GetContext();
	CountingSourceFileSystem fs;
	TestFile file("remote_row_source_ahead.bin", 40 * BLOCK);
	BoundFileSystem bound_fs(fs, context);
	auto wrapper = make_shared_ptr<CachingFileSystemWrapper>(bound_fs, *db.instance, CachingMode::ALWAYS_CACHE);
	auto handle = wrapper->OpenFile(context, MakeTestOpenFileInfo(file.path), FileFlags::FILE_FLAGS_READ);
	RemoteRowSource source(context, *handle, 40 * BLOCK, BufferAllocator::Get(*db.instance));
	REQUIRE(source.cached);
	auto cursor = source.Cursor();
	fs.Hold(true);
	fs.ReleaseRead(0);
	fs.ReleaseRead(8 * BLOCK);
	vector<uint8_t> bytes(40 * BLOCK);
	REQUIRE(cursor->Read(char_ptr_cast(bytes.data()), 8 * BLOCK, 0) == 8 * BLOCK);
	REQUIRE(cursor->Read(char_ptr_cast(bytes.data() + 8 * BLOCK), 1, 8 * BLOCK) == 1);
	fs.AwaitReads(3);
	auto reads = fs.TakeReads();
	std::sort(reads.begin(), reads.end());
	REQUIRE(reads == vector<pair<idx_t, idx_t>> {{0, 8 * BLOCK}, {8 * BLOCK, 16 * BLOCK}, {24 * BLOCK, 16 * BLOCK}});
	fs.Hold(false);
	const idx_t rest = 40 * BLOCK - (8 * BLOCK + 1);
	REQUIRE(cursor->Read(char_ptr_cast(bytes.data() + 8 * BLOCK + 1), rest, 8 * BLOCK + 1) == rest);
	REQUIRE(HoldsExpectedBytesAt(bytes.data(), bytes.size(), 0));
	REQUIRE(fs.TakeReads().empty());
}

TEST_CASE("A remote row source asks again for what the cache left of a batch above its bytes in flight",
          "[external_file_cache]") {
	constexpr idx_t MEGABYTE = idx_t(1) << 20;
	constexpr idx_t STEP = MEGABYTE / 4;
	const idx_t file_size = 127 * MEGABYTE + ExternalFileCache::MAX_FILE_IN_FLIGHT + 32 * MEGABYTE;
	const auto path = TestCreatePath("remote_row_source_budget.bin");
	{
		auto handle =
		    TestLocalFileSystem().OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		data_t last = 0;
		handle->Write(TestServicesContext(), &last, 1, file_size - 1);
	}
	{
		DuckDB db = MakeCacheLocalFilesDB();
		auto &context = db.instance->GetContext();
		CountingSourceFileSystem fs;
		BoundFileSystem bound_fs(fs, context);
		auto wrapper = make_shared_ptr<CachingFileSystemWrapper>(bound_fs, *db.instance, CachingMode::ALWAYS_CACHE);
		auto handle = wrapper->OpenFile(context, MakeTestOpenFileInfo(path), FileFlags::FILE_FLAGS_READ);
		RemoteRowSource source(context, *handle, file_size, BufferAllocator::Get(*db.instance));
		auto cursor = source.Cursor();
		fs.Throttle(absl::Milliseconds(20), 0);
		const vector<uint8_t> zeros(STEP);
		idx_t equal_steps = 0;
		for (idx_t offset = 0; offset < file_size; offset += STEP) {
			vector<uint8_t> bytes(STEP, 1);
			equal_steps += cursor->Read(char_ptr_cast(bytes.data()), STEP, offset) == STEP && bytes == zeros;
		}
		REQUIRE(equal_steps == file_size / STEP);
		auto reads = fs.TakeReads();
		REQUIRE(reads.size() <= file_size / (2 * MEGABYTE));
		std::sort(reads.begin(), reads.end());
		idx_t next = 0;
		for (const auto &read : reads) {
			REQUIRE(read.first == next);
			next += read.second;
		}
		REQUIRE(next == file_size);
	}
	TestLocalFileSystem().RemoveFile(path);
}

TEST_CASE("External file cache benchmark: cold reads of a 16 MiB range from a slow source",
          "[.][external_file_cache_bench]") {
	constexpr idx_t BLOCKS = 64;
	DuckDB db(nullptr);
	CountingSourceFileSystem fs;
	ExternalFileCache cache(*db.instance);
	TestFile file("external_file_cache_bench_slow.bin", BLOCKS * BLOCK);
	fs.Throttle(absl::Milliseconds(20), 50.0 * 1024.0 * 1024.0);
	const auto holds_range = [](const vector<FilePin> &pins) {
		for (idx_t block = 0; block < pins.size(); block++) {
			if (pins[block].Ptr()[0] != ExpectedByte(block * BLOCK)) {
				return false;
			}
		}
		return pins.size() == BLOCKS;
	};
	for (idx_t round = 0; round < 3; round++) {
		{
			auto cached = file.Open(cache, fs, "prefetched" + to_string(round));
			const auto start = std::chrono::steady_clock::now();
			cache.Prefetch(*cached, 0, BLOCKS * BLOCK);
			auto first = cache.Pin(*cached, 0);
			const auto first_ms = MillisecondsSince(start);
			auto pins = cache.PinRange(*cached, 0, BLOCKS * BLOCK);
			const auto all_ms = MillisecondsSince(start);
			REQUIRE(HoldsExpectedBytes(first, 0));
			REQUIRE(holds_range(pins));
			Printer::PrintF(
			    "16 MiB prefetched from a source of 20 ms and 50 MiB/s per request, round %llu: first block "
			    "in %.1f ms, every block in %.1f ms, %llu requests",
			    round, first_ms, all_ms, idx_t(fs.TakeReads().size()));
		}
		{
			auto cached = file.Open(cache, fs, "pinned" + to_string(round));
			const auto start = std::chrono::steady_clock::now();
			auto pins = cache.PinRange(*cached, 0, BLOCKS * BLOCK);
			const auto all_ms = MillisecondsSince(start);
			REQUIRE(holds_range(pins));
			Printer::PrintF("16 MiB range pinned from a source of 20 ms and 50 MiB/s per request, round %llu: every "
			                "block in %.1f ms, %llu requests",
			                round, all_ms, idx_t(fs.TakeReads().size()));
		}
	}
}

TEST_CASE("Memory pressure makes the external file cache forget the files it holds nothing of",
          "[external_file_cache]") {
	DuckDB db = MakeCacheLocalFilesDB();
	auto &cache = db.instance->GetExternalFileCache();
	auto &buffer_pool = db.instance->GetBufferPool();
	const auto initial_memory = buffer_pool.GetUsedMemory();
	constexpr idx_t FILE_COUNT = 3;

	// A file this long takes memory before the cache holds any block of it
	ExternalFileCacheFileInfo info;
	info.validation.version_tag = "v1";
	info.validation.file_size = 1ULL << 40;
	const auto path = [](idx_t i) {
		return StringUtil::Format("retained-metadata-%llu", i);
	};
	auto retained_file = cache.OpenFile(path(0), info, true, nullptr);
	for (idx_t i = 1; i < FILE_COUNT; i++) {
		cache.OpenFile(path(i), info, true, nullptr);
	}
	const auto file_memory = (buffer_pool.GetUsedMemory() - initial_memory) / FILE_COUNT;
	REQUIRE(file_memory > 64ULL * 1024);

	// The file a reader has open stays
	ExternalFileCacheFileInfo found;
	buffer_pool.SetLimit(db.instance->GetContext(), initial_memory + file_memory + file_memory / 2, "");
	REQUIRE(buffer_pool.GetUsedMemory() <= initial_memory + file_memory);
	REQUIRE(cache.TryGetFile(path(0), found));
	for (idx_t i = 1; i < FILE_COUNT; i++) {
		REQUIRE_FALSE(cache.TryGetFile(path(i), found));
	}

	retained_file.reset();
	REQUIRE(cache.TryGetFile(path(0), found));
	buffer_pool.SetLimit(db.instance->GetContext(), initial_memory + file_memory / 2, "");
	REQUIRE(buffer_pool.GetUsedMemory() <= initial_memory);
	REQUIRE_FALSE(cache.TryGetFile(path(0), found));
}

TEST_CASE("Request sizing can make every read cover the aligned blocks around it", "[external_file_cache]") {
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(2 * BLOCK_SIZE)));
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_request_sizing = 'GRID'"));

	const idx_t FILE_SIZE = 5 * BLOCK_SIZE;
	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_request_sizing_grid.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	recording_fs->TakeReads();

	REQUIRE(ReadFull(*handle, 100, BLOCK_SIZE + 10) == content.substr(BLOCK_SIZE + 10, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{0, 2 * BLOCK_SIZE}});
	REQUIRE(ReadFull(*handle, 100, 3 * BLOCK_SIZE) == content.substr(3 * BLOCK_SIZE, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{2 * BLOCK_SIZE, 2 * BLOCK_SIZE}});
	REQUIRE(ReadFull(*handle, 100, 4 * BLOCK_SIZE) == content.substr(4 * BLOCK_SIZE, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{4 * BLOCK_SIZE, BLOCK_SIZE}});
}

TEST_CASE("Request sizing can make every read cover only the blocks that hold it", "[external_file_cache]") {
	auto recording_fs = make_uniq<EFCTrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_local_max_block_size = " + to_string(BLOCK_SIZE)));
	REQUIRE_NO_FAIL(con.Query("SET external_file_cache_request_sizing = 'EXACT'"));

	const idx_t FILE_SIZE = 5 * BLOCK_SIZE;
	auto content = MakeTestContent(FILE_SIZE);
	EFCTestFileGuard test_file("test_efc_request_sizing_exact.bin", content);

	BoundFileSystem cfs_bound(*recording_fs, db.instance->GetContext());
	CachingFileSystem cfs(cfs_bound, db_instance);
	auto handle =
	    cfs.OpenFile(db.instance->GetContext(), MakeTestOpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	recording_fs->TakeReads();

	REQUIRE(ReadFull(*handle, 100, BLOCK_SIZE + 10) == content.substr(BLOCK_SIZE + 10, 100));
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{BLOCK_SIZE, BLOCK_SIZE}});

	// Nothing is read ahead of a reader that reads in order
	handle->Seek(2 * BLOCK_SIZE);
	for (idx_t i = 0; i < 3; i++) {
		REQUIRE(ReadSequential(*handle, 100) == content.substr(2 * BLOCK_SIZE + i * 100, 100));
	}
	REQUIRE(recording_fs->TakeReads() == vector<FileRange> {{2 * BLOCK_SIZE, BLOCK_SIZE}});
	REQUIRE(db_instance.GetExternalFileCache().GetStatistics().misses == 2);
}

} // namespace duckdb
