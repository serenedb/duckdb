#include "test_helpers.hpp"
#include "catch.hpp"
#include "bound_file_system.hpp"
#include "caching_test_utils.hpp"
#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/mutex.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/thread_annotation.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/formats/row_remote.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system_wrapper.hpp"

#include <thread>
#include "duckdb/main/settings.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Test Utilities
//===----------------------------------------------------------------------===//

using TestFileGuard = CachingTestFileGuard;

//! The database-wide Context used for the file system calls of the tests
static Context &CfsTestContext() {
	static DuckDB db(nullptr);
	return db.instance->GetContext();
}

constexpr idx_t TEST_BUFFER_SIZE = 200;

class FailingFileSystem : public LocalFileSystem {
public:
	mutable annotated_mutex mu;
	bool should_fail DUCKDB_GUARDED_BY(mu) = false;

	string GetName() const override {
		return "FailingFileSystem";
	}

	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, duckdb::idx_t location) override {
		const annotated_lock_guard<duckdb::annotated_mutex> lock(mu);
		if (should_fail) {
			throw IOException("Injected read failure");
		}
		LocalFileSystem::Read(handle, buffer, nr_bytes, location);
	}
	void ReadScattered(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location) override {
		BaseFileSystem::ReadScattered(handle, targets, location);
	}

	void SetShouldFail(bool value) DUCKDB_EXCLUDES(mu) {
		const annotated_lock_guard<duckdb::annotated_mutex> lock(mu);
		should_fail = value;
	}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, TestDirectoryPath());
	}

	bool CanSeek() override {
		return true;
	}
};

// A test filesystem that tracks read operations in the order of invocation.
class TrackingFileSystem : public LocalFileSystem {
public:
	struct ReadCall {
		string path;
		idx_t location;
		idx_t size;
	};

	mutable annotated_mutex read_calls_mutex;
	vector<ReadCall> read_calls;

	string GetName() const override {
		return "TrackingFileSystem";
	}
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		const annotated_lock_guard<annotated_mutex> lock(read_calls_mutex);
		read_calls.push_back({handle.GetPath(), location, UnsafeNumericCast<idx_t>(nr_bytes)});
		LocalFileSystem::Read(handle, buffer, nr_bytes, location);
	}
	void ReadScattered(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location) override {
		BaseFileSystem::ReadScattered(handle, targets, location);
	}

	void Clear() {
		const annotated_lock_guard<annotated_mutex> lock(read_calls_mutex);
		read_calls.clear();
	}

	//! The reads made so far as (location, size), sorted by location; clears them
	vector<pair<idx_t, idx_t>> TakeReads() {
		const annotated_lock_guard<annotated_mutex> lock(read_calls_mutex);
		vector<pair<idx_t, idx_t>> result;
		for (const auto &call : read_calls) {
			result.emplace_back(call.location, call.size);
		}
		read_calls.clear();
		std::sort(result.begin(), result.end());
		return result;
	}

	size_t GetReadCount(const string &path, idx_t location, idx_t size) const {
		const annotated_lock_guard<annotated_mutex> lock(read_calls_mutex);
		size_t count = 0;
		for (const auto &call : read_calls) {
			if (call.path == path && call.location == location && call.size == size) {
				++count;
			}
		}
		return count;
	}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, TestDirectoryPath());
	}

	bool CanSeek() override {
		return true;
	}

	FileMetadata Stats(FileHandle &handle) override {
		auto metadata = LocalFileSystem::Stats(handle);
		metadata.version_tag =
		    StringUtil::Format("%lld:%lld", metadata.file_size, metadata.last_modification_time.value);
		return metadata;
	}
};

// A file system that counts OpenFile calls to verify when the underlying file is (not) opened.
class CountingFileSystem : public LocalFileSystem {
public:
	mutable annotated_mutex mu;
	size_t open_count DUCKDB_GUARDED_BY(mu) = 0;
	bool fail_next_stats = false;

	string GetName() const override {
		return "CountingFileSystem";
	}

	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		const annotated_lock_guard<annotated_mutex> lock(mu);
		open_count++;
		return LocalFileSystem::OpenFile(context, path, flags);
	}

	size_t GetOpenCount() const {
		const annotated_lock_guard<annotated_mutex> lock(mu);
		return open_count;
	}

	FileMetadata Stats(FileHandle &handle) override {
		if (fail_next_stats) {
			fail_next_stats = false;
			throw IOException("Injected metadata failure");
		}
		return LocalFileSystem::Stats(handle);
	}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, TestDirectoryPath());
	}

	bool CanSeek() override {
		return true;
	}
};

// A filesystem that simulates an HTTP endpoint with no Last-Modified header and no ETag.
class NoMetadataFileSystem : public LocalFileSystem {
public:
	string GetName() const override {
		return "NoMetadataFileSystem";
	}

	FileMetadata Stats(FileHandle &handle) override {
		auto metadata = LocalFileSystem::Stats(handle);
		metadata.last_modification_time = FileMetadata {}.last_modification_time;
		metadata.version_tag.clear();
		return metadata;
	}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, TestDirectoryPath());
	}

	bool CanSeek() override {
		return true;
	}
};

//===----------------------------------------------------------------------===//
// CachingFileSystemWrapper Tests
//===----------------------------------------------------------------------===//

TEST_CASE("CachingFileSystemWrapper write operations not allowed", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "This is test content for write testing.";
	TestFileGuard test_file("test_caching_write.txt", test_content);

	// Open file for reading through caching wrapper
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);
	auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);

	// Test that write operations are not allowed - CachingFileSystemWrapper is read-only
	const string write_data = "Attempted write data";
	string write_buffer(100, '\0');
	memcpy(const_cast<char *>(write_buffer.data()), write_data.c_str(), write_data.size());

	// Try to write at a location, which should throw NotImplementedException
	REQUIRE_THROWS_WITH(caching_wrapper->Write(*handle, &write_buffer[0], write_data.size(), /*location=*/0),
	                    Catch::Contains("Write operations are not supported"));

	// Try truncate, which should also throw NotImplementedException
	REQUIRE_THROWS_WITH(caching_wrapper->Truncate(*handle, 0),
	                    Catch::Contains("Truncate operations are not supported"));

	// Try FileSync, which should also throw NotImplementedException
	REQUIRE_THROWS_WITH(caching_wrapper->FileSync(*handle), Catch::Contains("FileSync operations are not supported"));

	// Try Trim, which should also throw NotImplementedException
	REQUIRE_THROWS_WITH(caching_wrapper->Trim(*handle, 0, 10), Catch::Contains("Trim operations are not supported"));

	handle.reset();

	// Test that opening file with write flags is rejected
	REQUIRE_THROWS_WITH(caching_wrapper->OpenFile(CfsTestContext(), test_file.GetPath(), FileFlags::FILE_FLAGS_WRITE),
	                    Catch::Contains("Cannot open file for writing"));
	REQUIRE_THROWS_WITH(caching_wrapper->OpenFile(CfsTestContext(), test_file.GetPath(),
	                                              FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE),
	                    Catch::Contains("Cannot open file for writing"));
}

TEST_CASE("CachingFileSystemWrapper caches reads", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto tracking_fs_ptr = tracking_fs.get();
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "This is test content for caching verification. It should only be read once.";
	TestFileGuard test_file("test_caching_file.txt", test_content);

	// Test 1: Read the same content multiple times, which should only hit underlying FS once
	{
		tracking_fs_ptr->Clear();

		// Create OpenFileInfo with validation disabled to allow caching to work
		OpenFileInfo file_info(test_file.GetPath());
		file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
		file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

		// First read
		auto handle1 = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer1(TEST_BUFFER_SIZE, '\0');
		handle1->Read(CfsTestContext(), &buffer1[0], test_content.size(), /*location=*/0);
		handle1.reset();

		// Second read of the same location
		auto handle2 = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer2(TEST_BUFFER_SIZE, '\0');
		handle2->Read(CfsTestContext(), &buffer2[0], test_content.size(), /*location=*/0);
		handle2.reset();

		// Third read of the same location
		auto handle3 = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer3(TEST_BUFFER_SIZE, '\0');
		handle3->Read(CfsTestContext(), &buffer3[0], test_content.size(), /*location=*/0);
		handle3.reset();

		// Verify content is correct
		REQUIRE(buffer1.substr(0, test_content.size()) == test_content);
		REQUIRE(buffer2.substr(0, test_content.size()) == test_content);
		REQUIRE(buffer3.substr(0, test_content.size()) == test_content);

		// Verify the underlying filesystem was only called once for this read
		auto read_count = tracking_fs_ptr->GetReadCount(test_file.GetPath(), /*location=*/0, test_content.size());
		REQUIRE(read_count == 1);
	}

	// Test 2: Read different locations, with each request hitting underlying FS once
	{
		// Use a different file for this test to avoid interference from Test 1's cache
		const string test_content2 = "This is test content for chunked read testing. It has enough content.";
		TestFileGuard test_file2("test_caching_file2.txt", test_content2);

		tracking_fs_ptr->Clear();

		// Create OpenFileInfo with validation disabled
		OpenFileInfo file_info(test_file2.GetPath());
		file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
		file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

		const idx_t chunk_size = 20;
		auto handle1 = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer1(TEST_BUFFER_SIZE, '\0');
		handle1->Read(CfsTestContext(), &buffer1[0], chunk_size, /*location=*/0);
		handle1.reset();

		auto handle2 = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer2(TEST_BUFFER_SIZE, '\0');
		handle2->Read(CfsTestContext(), &buffer2[0], chunk_size, chunk_size);
		handle2.reset();

		// Read first chunk again - should use cache
		auto handle3 = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer3(TEST_BUFFER_SIZE, '\0');
		handle3->Read(CfsTestContext(), &buffer3[0], chunk_size, /*location=*/0);
		handle3.reset();

		// With block-aligned caching, both 20-byte reads fall within block 0.
		// Only one underlying read of the full file at offset 0.
		REQUIRE(tracking_fs_ptr->GetReadCount(test_file2.GetPath(), 0, test_content2.size()) == 1);
	}
}

TEST_CASE("CachingFileSystemWrapper sequential reads", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto tracking_fs_ptr = tracking_fs.get();
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "This is test content for sequential read testing.";
	TestFileGuard test_file("test_caching_sequential.txt", test_content);

	// Test sequential reads using location-based reads
	{
		tracking_fs_ptr->Clear();

		auto handle = caching_wrapper->OpenFile(CfsTestContext(), test_file.GetPath(), FileFlags::FILE_FLAGS_READ);
		string buffer(TEST_BUFFER_SIZE, '\0');

		// First read from position 0
		handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/10, /*location=*/0);

		// Second read from position 10
		handle->Read(CfsTestContext(), &buffer[10], /*nr_bytes=*/10, /*location=*/10);

		// Verify content
		REQUIRE(buffer.substr(0, 20) == test_content.substr(0, 20));

		handle.reset();
	}
}

TEST_CASE("CachingFileSystemWrapper reads in order read ahead in the batches of the remote row source",
          "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, *db.instance, CachingMode::ALWAYS_CACHE);

	const idx_t BLOCK = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t FILE_SIZE = 64 * BLOCK + 50;
	string content(FILE_SIZE, '\0');
	for (idx_t i = 0; i < FILE_SIZE; i++) {
		content[i] = static_cast<char>('A' + (i * 7) % 26);
	}
	TestFileGuard test_file("test_caching_in_order.bin", content);
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
	string read(FILE_SIZE, '\0');
	for (idx_t offset = 0; offset < FILE_SIZE;) {
		offset += NumericCast<idx_t>(handle->Read(&read[offset], 32 * 1024));
	}
	REQUIRE(read == content);
	REQUIRE(tracking_fs->TakeReads() ==
	        vector<pair<idx_t, idx_t>> {
	            {0, 8 * BLOCK}, {8 * BLOCK, 16 * BLOCK}, {24 * BLOCK, 32 * BLOCK}, {56 * BLOCK, 8 * BLOCK + 50}});

	auto again = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
	string reread(FILE_SIZE, '\0');
	for (idx_t offset = 0; offset < FILE_SIZE;) {
		offset += NumericCast<idx_t>(again->Read(&reread[offset], 32 * 1024));
	}
	REQUIRE(reread == content);
	REQUIRE(tracking_fs->TakeReads().empty());
}

TEST_CASE("A remote row source reads its batches through the external file cache, which a later scan reads from",
          "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, *db.instance, CachingMode::ALWAYS_CACHE);

	const idx_t BLOCK = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t FILE_SIZE = 40 * BLOCK + 7;
	string content(FILE_SIZE, '\0');
	for (idx_t i = 0; i < FILE_SIZE; i++) {
		content[i] = static_cast<char>('a' + (i * 11) % 26);
	}
	TestFileGuard test_file("test_remote_row_source_cached.bin", content);
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	const auto scan = [&]() {
		auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		RemoteRowSource source(CfsTestContext(), *handle, FILE_SIZE, BufferAllocator::Get(*db.instance));
		REQUIRE(source.cached);
		auto cursor = source.Cursor();
		string read(FILE_SIZE, '\0');
		for (idx_t offset = 0; offset < FILE_SIZE;) {
			const auto step = MinValue<idx_t>(100 * 1024, FILE_SIZE - offset);
			REQUIRE(cursor->Read(&read[offset], step, offset) == step);
			offset += step;
		}
		REQUIRE(read == content);
		string middle(1000, '\0');
		REQUIRE(cursor->Read(&middle[0], 1000, 20 * BLOCK - 500) == 1000);
		REQUIRE(middle == content.substr(20 * BLOCK - 500, 1000));
	};
	scan();
	REQUIRE(tracking_fs->TakeReads() ==
	        vector<pair<idx_t, idx_t>> {{0, 8 * BLOCK}, {8 * BLOCK, 16 * BLOCK}, {24 * BLOCK, 16 * BLOCK + 7}});
	scan();
	REQUIRE(tracking_fs->TakeReads().empty());
}

TEST_CASE("CachingFileSystemWrapper asks for nothing ahead at the first read after a seek", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, *db.instance, CachingMode::ALWAYS_CACHE);

	const idx_t BLOCK = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	TestFileGuard test_file("test_caching_seek_reads.bin", string(64 * BLOCK, 'x'));
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
	string buffer(BLOCK, '\0');
	for (idx_t block : {32, 16, 48}) {
		CAPTURE(block);
		handle->Seek(block * BLOCK);
		REQUIRE(handle->Read(&buffer[0], BLOCK) == NumericCast<int64_t>(BLOCK));
		REQUIRE(buffer == string(BLOCK, 'x'));
		REQUIRE(tracking_fs->TakeReads() == vector<pair<idx_t, idx_t>> {{block * BLOCK, BLOCK}});
	}
	REQUIRE(handle->Read(&buffer[0], BLOCK) == NumericCast<int64_t>(BLOCK));
	REQUIRE(tracking_fs->TakeReads() == vector<pair<idx_t, idx_t>> {{49 * BLOCK, 8 * BLOCK}});
}

TEST_CASE("CachingFileSystemWrapper reads at an offset fetch only the blocks they lack", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, *db.instance, CachingMode::ALWAYS_CACHE);

	const idx_t BLOCK = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t STEP = 32 * 1024;
	TestFileGuard test_file("test_caching_in_order_restart.bin", string(64 * BLOCK, 'x'));
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
	string buffer(STEP, '\0');
	handle->Read(CfsTestContext(), &buffer[0], STEP, 0);
	handle->Read(CfsTestContext(), &buffer[0], STEP, STEP);
	handle->Read(CfsTestContext(), &buffer[0], STEP, BLOCK);
	handle->Read(CfsTestContext(), &buffer[0], STEP, 32 * BLOCK);
	handle->Read(CfsTestContext(), &buffer[0], STEP, 32 * BLOCK + STEP);
	handle->Read(CfsTestContext(), &buffer[0], STEP, 33 * BLOCK);
	REQUIRE(buffer == string(STEP, 'x'));
	REQUIRE(tracking_fs->TakeReads() ==
	        vector<pair<idx_t, idx_t>> {{0, BLOCK}, {BLOCK, BLOCK}, {32 * BLOCK, BLOCK}, {33 * BLOCK, BLOCK}});
}

TEST_CASE("CachingFileSystemWrapper seek operations", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
	TestFileGuard test_file("test_caching_seek.txt", test_content);

	// Open file for reading through caching wrapper
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);
	auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);

	string buffer(100, '\0');

	// Test 1: Basic seek and read
	handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/5, /*location=*/0);
	REQUIRE(buffer.substr(0, 5) == "01234");

	// Seek to position 10
	caching_wrapper->Seek(*handle, /*location=*/10);
	REQUIRE(caching_wrapper->SeekPosition(*handle) == 10);

	// Read from position 10
	handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/5, /*location=*/10);
	REQUIRE(buffer.substr(0, 5) == "ABCDE");

	// Seek to position 5
	caching_wrapper->Seek(*handle, /*location=*/5);
	REQUIRE(caching_wrapper->SeekPosition(*handle) == 5);

	// Read from position 5
	handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/5, /*location=*/5);
	REQUIRE(buffer.substr(0, 5) == "56789");

	// Test 2: Reset.
	caching_wrapper->Reset(*handle);
	REQUIRE(caching_wrapper->SeekPosition(*handle) == 0);

	// Read from beginning again
	handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/5, /*location=*/0);
	REQUIRE(buffer.substr(0, 5) == "01234");

	// Test 3: Multiple seek + get offset + read operations
	struct SeekReadTest {
		idx_t seek_pos;
		idx_t read_size;
		string expected;
	};

	vector<SeekReadTest> tests = {
	    {0, 3, "012"}, {5, 4, "5678"}, {10, 5, "ABCDE"}, {15, 4, "FGHI"}, {20, 3, "KLM"}, {25, 4, "PQRS"},
	};

	for (const auto &test : tests) {
		caching_wrapper->Seek(*handle, test.seek_pos);
		REQUIRE(caching_wrapper->SeekPosition(*handle) == test.seek_pos);
		handle->Read(CfsTestContext(), &buffer[0], test.read_size, test.seek_pos);
		REQUIRE(buffer.substr(0, test.read_size) == test.expected);
	}

	// Test 4: Read after seek
	caching_wrapper->Seek(*handle, 30);
	REQUIRE(caching_wrapper->SeekPosition(*handle) == 30);
	handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/6, /*location=*/30);
	REQUIRE(buffer.substr(0, 6) == "UVWXYZ");

	// Test 5: Seek back and verify position
	caching_wrapper->Seek(*handle, 12);
	REQUIRE(caching_wrapper->SeekPosition(*handle) == 12);
	handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/3, /*location=*/12);
	REQUIRE(buffer.substr(0, 3) == "CDE");

	handle.reset();
}

TEST_CASE("CachingFileSystemWrapper list operations", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	// Create a test directory
	auto test_dir = TestCreatePath("test_list_dir");
	auto &local_fs = TestLocalFileSystem();
	local_fs.CreateDirectory(test_dir);

	// Create several test files in the directory.
	vector<string> expected_files = {"file1.txt", "file2.txt", "file3.txt", "file4.txt"};
	vector<string> file_paths;
	for (const auto &filename : expected_files) {
		auto file_path = local_fs.JoinPath(test_dir, filename);
		file_paths.push_back(file_path);
		auto handle = local_fs.OpenFile(file_path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		const string content = "Test content for " + filename;
		handle->Write(CfsTestContext(), const_cast<char *>(content.data()), content.size(), /*location=*/0);
		handle->Sync();
		handle.reset();
	}

	// List files using the caching wrapper
	vector<string> actual_files;
	caching_wrapper->ListFiles(CfsTestContext(), test_dir, [&actual_files](const string &path, bool is_dir) {
		if (!is_dir) {
			actual_files.emplace_back(path);
		}
	});

	std::sort(expected_files.begin(), expected_files.end());
	std::sort(actual_files.begin(), actual_files.end());
	REQUIRE(actual_files.size() == expected_files.size());
	for (size_t idx = 0; idx < expected_files.size(); ++idx) {
		REQUIRE(actual_files[idx] == expected_files[idx]);
	}

	vector<string> listed;
	ListFilesOptions strict;
	strict.strict = true;
	BaseFileSystem &wrapper = *caching_wrapper;
	REQUIRE(wrapper.ListFiles(
	    CfsTestContext(), test_dir, [&listed](OpenFileInfo &info) { listed.push_back(info.path); }, strict));
	std::sort(listed.begin(), listed.end());
	REQUIRE(listed == expected_files);
	caching_wrapper->SyncFiles(CfsTestContext(), {file_paths[0]});
	caching_wrapper->SyncDirectory(CfsTestContext(), test_dir);

	for (const auto &file_path : file_paths) {
		local_fs.TryRemoveFile(file_path);
	}
	local_fs.RemoveDirectory(test_dir);
}

TEST_CASE("CachingFileSystemWrapper read with parallel accesses", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content =
	    "Test content for parallel read access. This is a longer string to allow multiple reads."
	    " Adding more content so that eight threads can each read twenty bytes without going past the end of the file.";
	TestFileGuard test_file("test_caching_parallel.txt", test_content);
	constexpr idx_t THREAD_COUNT = 8;

	// Open file with parallel access flag - single handle shared by all threads
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);
	auto shared_handle = caching_wrapper->OpenFile(CfsTestContext(), file_info,
	                                               FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);

	// Use multiple threads to read from the same file handle in parallel using pread semantics
	vector<std::thread> threads;
	mutex results_mutex;
	vector<bool> results(THREAD_COUNT, false);

	const idx_t chunk_size = 20;
	for (size_t idx = 0; idx < THREAD_COUNT; ++idx) {
		threads.emplace_back([&, idx]() {
			const idx_t read_location = idx * chunk_size;
			string buffer(TEST_BUFFER_SIZE, '\0');
			shared_handle->Read(CfsTestContext(), &buffer[0], chunk_size, read_location);
			const bool ok = (buffer.substr(0, chunk_size) == test_content.substr(read_location, chunk_size));
			// Cannot check inside of the thread because "REQUIRE" is not thread-safe.
			{
				const lock_guard<mutex> lock(results_mutex);
				results[idx] = ok;
			}
		});
	}
	for (auto &thd : threads) {
		thd.join();
	}

	for (size_t idx = 0; idx < THREAD_COUNT; ++idx) {
		REQUIRE(results[idx]);
	}
}

// Testing scenario: mimic open file with duckdb instance, which open a file goes through opener filesystem, meanwhile
// with caching enabled.
//
// Example usage in production:
// auto &fs = FileSystem::GetFileSystem(context);
// auto file_handle = fs.OpenFile(path, flag);
TEST_CASE("Open file in opener filesystem cache modes", "[file_system][caching]") {
	const string test_content = "File used for caching enabled testing";
	TestFileGuard test_file("test_caching_parallel.txt", test_content);

	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &opener_filesystem = db_instance.GetFileSystem().Cast<FileSystem>();
	opener_filesystem.RegisterSubSystem(make_uniq<TrackingFileSystem>());

	// Shared variable both all caching modes.
	string buffer(TEST_BUFFER_SIZE, '\0');
	auto &external_file_cache = db_instance.GetExternalFileCache();

	auto run_case = [&](CachingMode mode) {
		FileOpenFlags flags {FileFlags::FILE_FLAGS_READ};
		flags.SetCachingMode(mode);

		// Perform read operation and check correctness.
		auto handle = opener_filesystem.OpenFile(test_file.GetPath(), flags);
		handle->Read(CfsTestContext(), &buffer[0], test_content.length(), /*location=*/0);
		REQUIRE(buffer.substr(0, test_content.length()) == test_content);

		// Check seeability.
		REQUIRE(handle->CanSeek());
	};

	SECTION("cache enabled") {
		run_case(CachingMode::ALWAYS_CACHE);
		// Check external cache file has something cached.
		REQUIRE(!external_file_cache.GetCachedFileInformation().empty());
	}

	SECTION("cache disabled") {
		run_case(CachingMode::NO_CACHING);
		// Check external cache file has nothing cached.
		REQUIRE(external_file_cache.GetCachedFileInformation().empty());
	}
}

TEST_CASE("The caching_mode option of a file decides over the mode of its reader", "[file_system][caching]") {
	const string test_content = "File with a caching mode of its own";
	TestFileGuard test_file("test_caching_mode_option.txt", test_content);

	DuckDB db = MakeCacheLocalFilesDB();
	auto &fs = db.instance->GetFileSystem();
	const auto is_cached = [&](CachingMode reader_mode, const string &option) {
		OpenFileInfo file(test_file.GetPath());
		file.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
		file.extended_info->options[ExtendedOpenFileInfo::CACHING_MODE_OPTION] = Value(option);
		FileOpenFlags flags {FileFlags::FILE_FLAGS_READ};
		flags.SetCachingMode(reader_mode);
		auto handle = fs.OpenFile(file, flags);
		string buffer(test_content.size(), '\0');
		handle->Read(CfsTestContext(), &buffer[0], buffer.size(), 0);
		REQUIRE(buffer == test_content);
		return CachingFileSystemWrapper::CachingHandle(*handle) != nullptr;
	};
	REQUIRE_FALSE(is_cached(CachingMode::ALWAYS_CACHE, "NO_CACHING"));
	REQUIRE_FALSE(is_cached(CachingMode::ALWAYS_CACHE, "no_caching"));
	REQUIRE_FALSE(is_cached(CachingMode::CACHE_REMOTE_ONLY, "CACHE_REMOTE_ONLY"));
	REQUIRE(db.instance->GetExternalFileCache().GetCachedFileInformation().empty());
	REQUIRE(is_cached(CachingMode::CACHE_REMOTE_ONLY, "ALWAYS_CACHE"));
	REQUIRE(db.instance->GetExternalFileCache().GetCachedFileInformation().size() == 1);
	REQUIRE_THROWS_WITH(is_cached(CachingMode::ALWAYS_CACHE, "sometimes"), Catch::Contains("unrecognized value"));
}

// Testing scenario: a compressed file is cached as stored, and the decompression is applied on top of the cache.
TEST_CASE("Open compressed file with caching", "[file_system][caching]") {
	const string test_content = "File used for compressed caching testing";
	TestFileGuard test_file("test_caching_compressed.txt.gz", "");

	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &opener_filesystem = db_instance.GetFileSystem().Cast<FileSystem>();

	{
		FileOpenFlags write_flags {FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE};
		write_flags.SetCompression(FileCompressionType::GZIP);
		auto handle = opener_filesystem.OpenFile(test_file.GetPath(), write_flags);
		handle->Write(TestServicesContext(), const_cast<char *>(test_content.data()), test_content.size());
		handle->Close();
	}

	for (auto compression : {FileCompressionType::GZIP, FileCompressionType::AUTO_DETECT}) {
		FileOpenFlags flags {FileFlags::FILE_FLAGS_READ};
		flags.SetCompression(compression);
		flags.SetCachingMode(CachingMode::ALWAYS_CACHE);

		auto handle = opener_filesystem.OpenFile(test_file.GetPath(), flags);
		string buffer(test_content.size(), '\0');
		REQUIRE(handle->Read(TestServicesContext(), &buffer[0], buffer.size()) == static_cast<int64_t>(buffer.size()));
		REQUIRE(buffer == test_content);
	}
	// the cache holds the compressed file
	const auto cached = db_instance.GetExternalFileCache().GetCachedFileInformation();
	REQUIRE(cached.size() == 1);
	REQUIRE(cached[0].nr_bytes != test_content.size());
}

// Testing scenario: read end offset exceeds file size, caching filesystem is expected to truncate.
TEST_CASE("Request over-sized range read", "[file_system][caching]") {
	const string test_content = "File used for over-sized read testing";
	TestFileGuard test_file("test_oversized_read.txt", test_content);

	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &opener_filesystem = db_instance.GetFileSystem().Cast<FileSystem>();
	opener_filesystem.RegisterSubSystem(make_uniq<TrackingFileSystem>());

	FileOpenFlags flags {FileFlags::FILE_FLAGS_READ};
	flags.SetCachingMode(CachingMode::ALWAYS_CACHE);

	// Perform read operation and check correctness.
	auto handle = opener_filesystem.OpenFile(test_file.GetPath(), flags);
	string buffer(TEST_BUFFER_SIZE, '\0');
	const idx_t actual_read = handle->Read(CfsTestContext(), &buffer[0], test_content.length() + 1);
	REQUIRE(actual_read == test_content.length());
	REQUIRE(buffer.substr(0, test_content.length()) == test_content);
}

TEST_CASE("CachingFileSystemWrapper concurrent reads same block", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto tracking_fs_ptr = tracking_fs.get();
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content =
	    "Test content for concurrent same-block access. All threads read the same region of this file.";
	TestFileGuard test_file("test_caching_concurrent_block.txt", test_content);
	constexpr idx_t THREAD_COUNT = 8;

	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	tracking_fs_ptr->Clear();

	mutex results_mutex;
	vector<bool> results(THREAD_COUNT, false);
	vector<std::thread> threads;

	for (size_t idx = 0; idx < THREAD_COUNT; ++idx) {
		threads.emplace_back([&, idx]() {
			auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
			string buffer(TEST_BUFFER_SIZE, '\0');
			handle->Read(CfsTestContext(), &buffer[0], test_content.size(), /*location=*/0);
			const bool ok = (buffer.substr(0, test_content.size()) == test_content);
			// Cannot check inside of the thread because "REQUIRE" is not thread-safe.
			{
				const lock_guard<mutex> lock(results_mutex);
				results[idx] = ok;
			}
		});
	}
	for (auto &thd : threads) {
		thd.join();
	}

	for (size_t idx = 0; idx < THREAD_COUNT; ++idx) {
		REQUIRE(results[idx]);
	}
	REQUIRE(tracking_fs_ptr->GetReadCount(test_file.GetPath(), 0, test_content.size()) == 1);
}

TEST_CASE("CachingFileSystemWrapper IO error propagates to waiters", "[file_system][caching]") {
	auto failing_fs = make_uniq<FailingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto failing_fs_ptr = failing_fs.get();
	BoundFileSystem caching_wrapper_bound(*failing_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "Test content for IO error propagation testing across multiple threads.";
	TestFileGuard test_file("test_caching_io_error.txt", test_content);

	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	failing_fs_ptr->SetShouldFail(true);

	constexpr idx_t THREAD_COUNT = 4;
	mutex results_mutex;
	vector<bool> got_error(THREAD_COUNT, false);
	vector<std::thread> threads;

	for (size_t idx = 0; idx < THREAD_COUNT; ++idx) {
		threads.emplace_back([&, idx]() {
			try {
				auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
				string buffer(TEST_BUFFER_SIZE, '\0');
				handle->Read(CfsTestContext(), &buffer[0], test_content.size(), /*location=*/0);
			} catch (...) {
				// Cannot check inside of the thread because "REQUIRE" is not thread-safe.
				const lock_guard<mutex> lock(results_mutex);
				got_error[idx] = true;
			}
		});
	}
	for (auto &thd : threads) {
		thd.join();
	}

	for (size_t idx = 0; idx < THREAD_COUNT; ++idx) {
		REQUIRE(got_error[idx]);
	}
}

TEST_CASE("CachingFileSystemWrapper transient IO error recovery", "[file_system][caching]") {
	auto failing_fs = make_uniq<FailingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto failing_fs_ptr = failing_fs.get();
	BoundFileSystem caching_wrapper_bound(*failing_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "Transient error recovery test content for caching file system.";
	TestFileGuard test_file("test_caching_transient.txt", test_content);

	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	// First attempt: fail
	failing_fs_ptr->SetShouldFail(true);
	{
		auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer(TEST_BUFFER_SIZE, '\0');
		REQUIRE_THROWS(handle->Read(CfsTestContext(), &buffer[0], test_content.size(), /*location=*/0));
	}

	// Second attempt: succeed after clearing the failure
	failing_fs_ptr->SetShouldFail(false);
	{
		auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
		string buffer(TEST_BUFFER_SIZE, '\0');
		REQUIRE_NOTHROW(handle->Read(CfsTestContext(), &buffer[0], test_content.size(), /*location=*/0));
		REQUIRE(buffer.substr(0, test_content.size()) == test_content);
	}
}

TEST_CASE("CachingFileSystemWrapper zero-byte read", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem caching_wrapper_bound(*tracking_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "Some content for zero-byte read testing.";
	TestFileGuard test_file("test_caching_zero_read.txt", test_content);

	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	auto handle = caching_wrapper->OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
	string buffer(TEST_BUFFER_SIZE, '\0');

	REQUIRE_NOTHROW(handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/0, /*location=*/0));
	REQUIRE_NOTHROW(handle->Read(CfsTestContext(), &buffer[0], /*nr_bytes=*/0, /*location=*/10));
}

TEST_CASE("CachingFileSystemWrapper does not overflow on ninfinity last_modified", "[file_system][caching]") {
	auto no_meta_fs = make_uniq<NoMetadataFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	BoundFileSystem caching_wrapper_bound(*no_meta_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);

	const string test_content = "Test content for ninfinity last_modified overflow reproducer.";
	TestFileGuard test_file("test_ninfinity_last_modified.txt", test_content);

	auto handle = caching_wrapper->OpenFile(CfsTestContext(), test_file.GetPath(), FileFlags::FILE_FLAGS_READ);
	string buffer(200, '\0');
	REQUIRE_NOTHROW(handle->Read(CfsTestContext(), &buffer[0], test_content.size(), /*location=*/0));
	REQUIRE(buffer.substr(0, test_content.size()) == test_content);
}

//===----------------------------------------------------------------------===//
// CachingFileSystem Tests
//===----------------------------------------------------------------------===//

TEST_CASE("Uncached read buffer reuse preserves pins and exact read ranges",
          "[file_system][caching][read_buffer_reuse]") {
	DuckDB db;
	auto con = make_uniq<Connection>(db);
	auto &manager = BufferManager::GetBufferManager(*con->context);
	TrackingFileSystem file_system;
	BoundFileSystem cfs_bound(file_system, CfsTestContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	const idx_t size = 270 * 1024;
	string content(size, 'a');
	content += string(size, 'b');
	TestFileGuard test_file("uncached_read_reuse.bin", content);
	auto handle = cfs.OpenFile(*con->context, OpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);

	const auto initial_memory = manager.GetUsedMemory();
	auto first = handle->Read(size, 0);
	auto second = handle->Read(size, size);
	REQUIRE(second.GetHandles()[0].Ptr() != first.GetHandles()[0].Ptr());
	REQUIRE(memcmp(first.GetHandles()[0].Ptr(), content.data(), size) == 0);
	REQUIRE(memcmp(second.GetHandles()[0].Ptr(), content.data() + size, size) == 0);
	first = FileBufferHandleGroup();
	auto third = handle->Read(size - 1, size);
	REQUIRE(third.GetHandles()[0].Size() == size - 1);
	REQUIRE(third.GetHandles()[0].Ptr() != second.GetHandles()[0].Ptr());
	REQUIRE(memcmp(second.GetHandles()[0].Ptr(), content.data() + size, size) == 0);
	REQUIRE(memcmp(third.GetHandles()[0].Ptr(), content.data() + size, size - 1) == 0);
	REQUIRE(file_system.GetReadCount(test_file.GetPath(), 0, size) == 1);
	REQUIRE(file_system.GetReadCount(test_file.GetPath(), size, size) == 1);
	REQUIRE(file_system.GetReadCount(test_file.GetPath(), size, size - 1) == 1);

	// a buffer goes with its last pin
	third = FileBufferHandleGroup();
	second = FileBufferHandleGroup();
	REQUIRE(manager.GetUsedMemory() == initial_memory);
	manager.SetMemoryLimit(64 * 1024 * 1024);
	auto fourth = handle->Read(size, 0);
	REQUIRE(memcmp(fourth.GetHandles()[0].Ptr(), content.data(), size) == 0);
	REQUIRE(manager.GetUsedMemory() > initial_memory);
	fourth = FileBufferHandleGroup();
	REQUIRE(manager.GetUsedMemory() == initial_memory);
}

#ifndef DUCKDB_NO_THREADS
TEST_CASE("Concurrent uncached reads keep their buffers until the last consumer", "[caching][read_buffer_reuse]") {
	DuckDB db;
	Connection con(db);
	LocalFileSystem file_system;
	BoundFileSystem cfs_bound(file_system, CfsTestContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	const idx_t size = 270 * 1024;
	string content;
	for (idx_t i = 0; i < 8; i++) {
		content += string(size, static_cast<char>('a' + i));
	}
	TestFileGuard test_file("concurrent_uncached_read_reuse.bin", content);
	auto handle = cfs.OpenFile(*con.context, OpenFileInfo(test_file.GetPath()),
	                           FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);
	atomic<bool> correct {true};
	vector<std::thread> threads;
	for (idx_t i = 0; i < 8; i++) {
		threads.emplace_back([&, i] {
			try {
				for (idx_t iteration = 0; iteration < 32; iteration++) {
					const auto offset = (i + iteration) % 8 * size;
					auto group = handle->Read(size, offset);
					std::this_thread::yield();
					if (memcmp(group.GetHandles()[0].Ptr(), content.data() + offset, size) != 0) {
						correct = false;
					}
				}
			} catch (...) {
				correct = false;
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	REQUIRE(correct.load());
}
#endif

TEST_CASE("Uncached reads fit alongside other pinned buffers", "[caching][read_buffer_reuse]") {
	DBConfig config;
	Settings::Set<ThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(1));
	Settings::Set<AsyncThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto &manager = BufferManager::GetBufferManager(*con.context);
	BufferHandle pinned;
	idx_t read_count = 1;
	SECTION("Only the requested read size fits") {
		manager.SetMemoryLimit(64 * 1024 * 1024);
		pinned = manager.Allocate(MemoryTag::BASE_TABLE, 61 * 1024 * 1024 + 768 * 1024);
	}
	SECTION("Two reads must fit at the same time") {
		manager.SetMemoryLimit(8 * 1024 * 1024);
		pinned = manager.Allocate(MemoryTag::BASE_TABLE, 3 * 1024 * 1024);
		read_count = 2;
	}
	LocalFileSystem file_system;
	BoundFileSystem cfs_bound(file_system, CfsTestContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	const idx_t size = 2 * 1024 * 1024 + 1;
	string content(size, 'x');
	TestFileGuard test_file("uncached_read_pressure.bin", content);
	auto handle = cfs.OpenFile(*con.context, OpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	vector<FileBufferHandleGroup> groups;
	for (idx_t i = 0; i < read_count; i++) {
		groups.push_back(handle->Read(size, 0));
	}
	for (auto &group : groups) {
		REQUIRE(group.GetHandles().size() == 1);
		REQUIRE(group.GetHandles()[0].Size() == size);
		REQUIRE(memcmp(group.GetHandles()[0].Ptr(), content.data(), size) == 0);
	}
}

TEST_CASE("Uncached read rounding leaves headroom for concurrent readers", "[caching][read_buffer_reuse]") {
	DBConfig config;
	Settings::Set<ThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(1));
	Settings::Set<AsyncThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(0));
	const idx_t size = 2 * 1024 * 1024 + 1;
	idx_t memory_limit = 16 * 1024 * 1024;
	idx_t expected_capacity = 4 * 1024 * 1024;
	SECTION("Round when memory is plentiful") {
	}
#ifndef DUCKDB_NO_THREADS
	SECTION("Keep exact sizes when each worker has little memory") {
		Settings::Set<ThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(4));
		expected_capacity = BufferManager::GetAllocSize(size + Storage::DEFAULT_BLOCK_HEADER_SIZE);
	}
#endif
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto &manager = BufferManager::GetBufferManager(*con.context);
	manager.SetMemoryLimit(memory_limit);
	LocalFileSystem file_system;
	BoundFileSystem cfs_bound(file_system, CfsTestContext());
	CachingFileSystem cfs(cfs_bound, *db.instance);
	string content(size, 'x');
	TestFileGuard test_file("uncached_read_rounding.bin", content);
	auto handle = cfs.OpenFile(*con.context, OpenFileInfo(test_file.GetPath()), FileFlags::FILE_FLAGS_READ);
	const auto initial_memory = manager.GetUsedMemory();
	auto group = handle->Read(size, 0);
	REQUIRE(group.GetHandles().size() == 1);
	REQUIRE(group.GetHandles()[0].GetFileBuffer()->AllocSize() == expected_capacity);
	REQUIRE(manager.GetUsedMemory() == initial_memory + expected_capacity);
	REQUIRE(group.GetHandles()[0].Size() == size);
	REQUIRE(memcmp(group.GetHandles()[0].Ptr(), content.data(), size) == 0);
}

TEST_CASE("CachingFileHandle Read returns correct FileBufferHandleGroup", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t EXTRA = 100;
	const idx_t FILE_SIZE = BLOCK_SIZE + EXTRA;

	string content(FILE_SIZE, '\0');
	for (idx_t i = 0; i < FILE_SIZE; i++) {
		content[i] = static_cast<char>('A' + (i % 26));
	}
	TestFileGuard test_file("test_multi_block.bin", content);

	BoundFileSystem cfs_bound(*tracking_fs, CfsTestContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	auto handle = cfs.OpenFile(CfsTestContext(), file_info, FileFlags::FILE_FLAGS_READ);
	auto &cache = db_instance.GetExternalFileCache();

	// Full file read: should produce 2 handles
	{
		auto group = handle->Read(FILE_SIZE, 0);
		auto &handles = group.GetHandles();
		REQUIRE(handles.size() == 2);
		REQUIRE(memcmp(handles[0].Ptr(), content.data(), BLOCK_SIZE) == 0);
		REQUIRE(handles[0].Size() == BLOCK_SIZE);
		REQUIRE(memcmp(handles[1].Ptr(), content.data() + BLOCK_SIZE, EXTRA) == 0);
		REQUIRE(handles[1].Size() == EXTRA);

		string result(FILE_SIZE, '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), FILE_SIZE);
		REQUIRE(result == content);

		// Both blocks should be cached
		auto cached = cache.GetCachedFileInformation();
		REQUIRE(cached.size() == 2);
		std::sort(cached.begin(), cached.end(), [](const CachedFileInformation &a, const CachedFileInformation &b) {
			return a.location < b.location;
		});
		REQUIRE(cached[0].location == 0);
		REQUIRE(cached[0].nr_bytes == BLOCK_SIZE);
		REQUIRE(cached[0].loaded);
		REQUIRE(cached[1].location == BLOCK_SIZE);
		REQUIRE(cached[1].nr_bytes == EXTRA);
		REQUIRE(cached[1].loaded);
	}

	// Cross-boundary read: last 200 bytes of block 0 + first 50 bytes of block 1
	{
		const idx_t read_offset = BLOCK_SIZE - 200;
		const idx_t read_size = 250;
		auto group = handle->Read(read_size, read_offset);
		auto &handles = group.GetHandles();
		REQUIRE(handles.size() == 2);
		REQUIRE(memcmp(handles[0].Ptr(), content.data() + read_offset, 200) == 0);
		REQUIRE(handles[0].Size() == 200);
		REQUIRE(memcmp(handles[1].Ptr(), content.data() + BLOCK_SIZE, 50) == 0);
		REQUIRE(handles[1].Size() == 50);

		string result(read_size, '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), read_size);
		REQUIRE(result == content.substr(read_offset, read_size));
	}

	{
		const idx_t read_offset = BLOCK_SIZE + 10;
		const idx_t read_size = 50;
		auto group = handle->Read(read_size, read_offset);
		auto &handles = group.GetHandles();
		REQUIRE(handles.size() == 1);
		REQUIRE(memcmp(handles[0].Ptr(), content.data() + read_offset, 50) == 0);
		REQUIRE(handles[0].Size() == 50);

		string result(read_size, '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), read_size);
		REQUIRE(result == content.substr(read_offset, read_size));
	}

	{
		auto group = handle->Read(100, 0);
		auto &handles = group.GetHandles();
		REQUIRE(handles.size() == 1);
		REQUIRE(memcmp(handles[0].Ptr(), content.data(), 100) == 0);
		REQUIRE(handles[0].Size() == 100);
	}
}

TEST_CASE("CachingFileHandle EOF read behavior", "[file_system][caching]") {
	auto tracking_fs = make_uniq<TrackingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;

	const string content = "Hello, this is test content for EOF behavior.";
	TestFileGuard test_file("test_eof_behavior.bin", content);

	BoundFileSystem cfs_bound(*tracking_fs, CfsTestContext());

	CachingFileSystem cfs(cfs_bound, db_instance);
	OpenFileInfo file_info(test_file.GetPath());
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(false);

	FileOpenFlags flags {FileFlags::FILE_FLAGS_READ};
	flags.SetCachingMode(CachingMode::ALWAYS_CACHE);

	// Seeking Read past EOF returns partial data.
	{
		auto handle = cfs.OpenFile(CfsTestContext(), file_info, flags);
		auto group = handle->Read(100, content.size() - 10);
		auto &handles = group.GetHandles();
		REQUIRE(handles.size() == 1);
		REQUIRE(handles[0].Size() == 10);

		string result(10, '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), 10);
		REQUIRE(result == content.substr(content.size() - 10, 10));
	}

	// Non-seeking Read past EOF truncates nr_bytes to remaining file size.
	{
		auto handle = cfs.OpenFile(CfsTestContext(), file_info, flags);
		idx_t requested = content.size() + 100;
		auto group = handle->Read(requested);
		REQUIRE(requested == content.size());

		string result(requested, '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), requested);
		REQUIRE(result == content);
	}
}

TEST_CASE("Fully cached reads reuse metadata without opening the file", "[file_system][caching]") {
	auto counting_fs = make_uniq<CountingFileSystem>();
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto *counting_fs_ptr = counting_fs.get();

	const idx_t BLOCK_SIZE = ExternalFileCache::DEFAULT_BLOCK_SIZE;
	const idx_t FILE_SIZE = BLOCK_SIZE;

	string content(FILE_SIZE, 'X');
	TestFileGuard test_file("test_skip_open.bin", content);

	BoundFileSystem cfs_bound(*counting_fs, CfsTestContext());

	CachingFileSystem cfs(cfs_bound, db_instance);

	auto make_file_info = [&](bool validate = false) {
		OpenFileInfo info(test_file.GetPath());
		info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
		info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(validate);
		return info;
	};

	// First read: populates the cache
	{
		auto handle = cfs.OpenFile(CfsTestContext(), make_file_info(), FileFlags::FILE_FLAGS_READ);
		auto group = handle->Read(FILE_SIZE, 0);
		string result(FILE_SIZE, '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), FILE_SIZE);
		REQUIRE(result == content);
		REQUIRE(counting_fs_ptr->GetOpenCount() >= 1);
	}

	// Second read: all blocks are cached, validation is off, so we should not open the underlying file
	{
		auto handle = cfs.OpenFile(CfsTestContext(), make_file_info(), FileFlags::FILE_FLAGS_READ);
		REQUIRE(counting_fs_ptr->GetOpenCount() == 1);
		idx_t opens = 1;
		SECTION("the version of the file that the cache holds") {
		}
		SECTION("a file the cache forgot is opened by the first read of it") {
			auto &cache = db_instance.GetExternalFileCache();
			cache.SetEnabled(false);
			cache.SetEnabled(true);
			opens = 2;
		}
		SECTION("a failed metadata fetch fails only its own open") {
			counting_fs_ptr->fail_next_stats = true;
			REQUIRE_THROWS(cfs.OpenFile(CfsTestContext(), make_file_info(true), FileFlags::FILE_FLAGS_READ));
			auto validated = cfs.OpenFile(CfsTestContext(), make_file_info(true), FileFlags::FILE_FLAGS_READ);
			REQUIRE(validated->GetFileSize() == FILE_SIZE);
			opens = 3;
			REQUIRE(counting_fs_ptr->GetOpenCount() == opens);
		}
		REQUIRE(handle->GetFileSize() == FILE_SIZE);
		auto group = handle->Read(FILE_SIZE, 0);
		string result(FILE_SIZE, '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), FILE_SIZE);
		REQUIRE(result == content);
		REQUIRE(counting_fs_ptr->GetOpenCount() == opens);
	}
}

// A tracking file system whose files count as remote: their evicted cache blocks keep a copy in temporary files.
class RemoteTrackingFileSystem : public TrackingFileSystem {
public:
	bool OnDiskFile(FileHandle &handle) override {
		return false;
	}
};

TEST_CASE("Resident pins distinguish cached memory from spilled blocks", "[file_system][caching]") {
	RemoteTrackingFileSystem fs;
	DuckDB db = MakeCacheLocalFilesDB();
	auto &context = db.instance->GetContext();
	auto &cache = db.instance->GetExternalFileCache();
	BufferManager::GetBufferManager(*db.instance).SetTemporaryDirectory(TestCreatePath("resident_pin_spill"));
	BoundFileSystem bound(fs, context);
	CachingFileSystem cfs(bound, *db.instance);
	const string content(ExternalFileCache::DEFAULT_BLOCK_SIZE, 'x');
	TestFileGuard file("resident_pin.bin", content);
	auto handle = cfs.OpenFile(context, file.GetPath(), FileFlags::FILE_FLAGS_READ);
	const auto holds_content = [&](const FileBufferHandleGroup &group) {
		string result(content.size(), '\0');
		group.CopyTo(data_ptr_cast(&result[0]), result.size());
		return result == content;
	};
	REQUIRE_FALSE(handle->TryReadResident(content.size(), 0));
	{
		auto group = handle->Read(content.size(), 0);
		auto resident = handle->TryReadResident(content.size(), 0);
		REQUIRE(resident);
		REQUIRE(resident->GetHandles()[0].Ptr() == group.GetHandles()[0].Ptr());
	}

	SECTION("a resident unpinned block can acquire its first reader") {
		auto resident = handle->TryReadResident(content.size(), 0);
		REQUIRE(resident);
		cache.ForgetFile(file.GetPath());
		REQUIRE(holds_content(*resident));
		REQUIRE_FALSE(handle->TryReadResident(content.size(), 0));
	}
	SECTION("a spilled block is not loaded") {
		auto &buffer_pool = db.instance->GetBufferPool();
		const auto limit = buffer_pool.GetMaxMemory();
		buffer_pool.SetLimit(context, buffer_pool.GetUsedMemory() - content.size() / 2, "");
		const auto is_spilled = [&]() {
			const auto blocks = cache.GetCachedFileInformation();
			return blocks.size() == 1 && blocks[0].spilled && !blocks[0].loaded;
		};
		REQUIRE(is_spilled());
		REQUIRE_FALSE(handle->TryReadResident(content.size(), 0));
		REQUIRE(is_spilled());

		buffer_pool.SetLimit(context, limit, "");
		REQUIRE(holds_content(handle->Read(content.size(), 0)));
		REQUIRE(handle->TryReadResident(content.size(), 0));
		cache.ForgetFile(file.GetPath());
	}
	REQUIRE(fs.GetReadCount(file.GetPath(), 0, content.size()) == 1);
}

TEST_CASE("Resident reads of a mapped file come from the page cache", "[file_system][caching]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = con.context->GetContext();
	CachingFileSystem cfs(FileSystem::GetFileSystem(*con.context), *db.instance);
	string content(idx_t(3) << 20, '\0');
	for (idx_t i = 0; i < content.size(); i++) {
		content[i] = static_cast<char>(i % 251);
	}
	TestFileGuard file("resident_mapped.bin", content);
	auto handle = cfs.OpenFile(context, file.GetPath(), FileFlags::FILE_FLAGS_READ);
	handle->MapLocalFile();
	const auto offset = idx_t(1) << 20;
	const auto size = content.size() - offset;
	const auto holds_content = [&](const FileBufferHandleGroup &group) {
		string result(size, '\0');
		group.CopyTo(data_ptr_cast(&result[0]), result.size());
		return result == content.substr(offset);
	};
	REQUIRE_FALSE(handle->TryReadResident(4096, 0));
	auto group = handle->Read(size, offset);
	REQUIRE(holds_content(group));
	auto resident = handle->TryReadResident(size, offset);
	if (resident) {
		REQUIRE(resident->GetHandles()[0].Ptr() == group.GetHandles()[0].Ptr());
		REQUIRE(holds_content(*resident));
	}
	REQUIRE(handle->TryReadResident(0, offset));
}

TEST_CASE("Caching modes return null for missing file with FILE_FLAGS_NULL_IF_NOT_EXISTS", "[file_system][caching]") {
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	auto &opener_filesystem = db_instance.GetFileSystem();

	auto missing_path = TestCreatePath("test_caching_missing_file.bin");
	TestLocalFileSystem().TryRemoveFile(missing_path);

	auto validate = GENERATE(true, false);
	OpenFileInfo file_info(missing_path);
	file_info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	file_info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(validate);

	for (auto mode : {CachingMode::NO_CACHING, CachingMode::CACHE_REMOTE_ONLY, CachingMode::ALWAYS_CACHE}) {
		FileOpenFlags flags {FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS};
		flags.SetCachingMode(mode);
		REQUIRE(opener_filesystem.OpenFile(file_info, flags) == nullptr);

		FileOpenFlags throwing_flags {FileFlags::FILE_FLAGS_READ};
		throwing_flags.SetCachingMode(mode);
		REQUIRE_THROWS_WITH(opener_filesystem.OpenFile(file_info, throwing_flags), Catch::Contains("Cannot open file"));
	}

	LocalFileSystem local_fs;
	BoundFileSystem caching_wrapper_bound(local_fs, CfsTestContext());
	auto caching_wrapper =
	    make_shared_ptr<CachingFileSystemWrapper>(caching_wrapper_bound, db_instance, CachingMode::ALWAYS_CACHE);
	REQUIRE(caching_wrapper->OpenFile(CfsTestContext(), file_info,
	                                  FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS) ==
	        nullptr);

	BoundFileSystem cfs_bound(local_fs, CfsTestContext());
	CachingFileSystem cfs(cfs_bound, db_instance);
	REQUIRE(cfs.OpenFile(CfsTestContext(), file_info,
	                     FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS) == nullptr);
}

TEST_CASE("Cached file removed after caching with FILE_FLAGS_NULL_IF_NOT_EXISTS", "[file_system][caching]") {
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	LocalFileSystem local_fs;
	BoundFileSystem cfs_bound(local_fs, CfsTestContext());
	CachingFileSystem cfs(cfs_bound, db_instance);

	const string content = "Content that gets cached and then removed from disk.";
	TestFileGuard test_file("test_caching_removed_file.bin", content);

	auto make_file_info = [&](bool validate) {
		OpenFileInfo info(test_file.GetPath());
		info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
		info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(validate);
		return info;
	};
	const FileOpenFlags flags {FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS};

	{
		auto handle = cfs.OpenFile(CfsTestContext(), make_file_info(false), flags);
		REQUIRE(handle);
		auto group = handle->Read(content.size(), 0);
		string result(content.size(), '\0');
		group.CopyTo(reinterpret_cast<data_ptr_t>(&result[0]), content.size());
		REQUIRE(result == content);
	}
	local_fs.RemoveFile(CfsTestContext(), test_file.GetPath());

	// Validation must open the file, so the missing file is reported as a null handle
	REQUIRE(cfs.OpenFile(CfsTestContext(), make_file_info(true), flags) == nullptr);

	// Without validation the cached blocks defer opening the file; opening it later throws a regular IO error
	auto handle = cfs.OpenFile(CfsTestContext(), make_file_info(false), flags);
	REQUIRE(handle);
	REQUIRE_THROWS_WITH(handle->GetFileHandle(), Catch::Contains("file does not exist"));
}

namespace {
class NonSeekableFileSystem : public LocalFileSystem {
public:
	bool CanSeek() override {
		return false;
	}
};
} // namespace

TEST_CASE("CachingFileSystemWrapper handles report the seekability of the wrapped file system",
          "[file_system][caching]") {
	DuckDB db = MakeCacheLocalFilesDB();
	auto &db_instance = *db.instance;
	TestFileGuard test_file("test_caching_seekable.txt", "content");

	auto run_case = [&](BaseFileSystem &fs, bool expect_seekable) {
		BoundFileSystem bound_fs(fs, db_instance.GetContext());
		auto wrapper = make_shared_ptr<CachingFileSystemWrapper>(bound_fs, db_instance, CachingMode::ALWAYS_CACHE);
		auto handle = wrapper->OpenFile(db_instance.GetContext(), test_file.GetPath(), FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->CanSeek() == expect_seekable);
	};

	TrackingFileSystem seekable_fs;
	NonSeekableFileSystem non_seekable_fs;
	run_case(seekable_fs, true);
	run_case(non_seekable_fs, false);
}

TEST_CASE("A caching file handle outlives the caching file system that opened it", "[file_system][caching]") {
	TestFileGuard test_file("handle_outlives_file_system.txt", "payload");
	LocalFileSystem fs;
	DuckDB opened_in(nullptr);
	DuckDB other(nullptr);
	BoundFileSystem opened_in_fs(fs, opened_in.instance->GetContext());
	BoundFileSystem other_fs(fs, other.instance->GetContext());
	optional<CachingFileSystem> caching;
	caching.emplace(opened_in_fs, *opened_in.instance);
	auto handle = caching->OpenFile(opened_in.instance->GetContext(), test_file.GetPath(), FileFlags::FILE_FLAGS_READ);
	caching.reset();
	caching.emplace(other_fs, *other.instance);
	auto &opened_in_buffers = BufferManager::GetBufferManager(*opened_in.instance);
	auto &other_buffers = BufferManager::GetBufferManager(*other.instance);
	const auto used_by_opened_in = opened_in_buffers.GetUsedMemory();
	const auto used_by_other = other_buffers.GetUsedMemory();
	auto group = handle->Read(7, 0);
	string result(7, '\0');
	group.CopyTo(data_ptr_cast(&result[0]), 7);
	REQUIRE(result == "payload");
	REQUIRE(opened_in_buffers.GetUsedMemory() > used_by_opened_in);
	REQUIRE(other_buffers.GetUsedMemory() == used_by_other);
}

} // namespace duckdb
