//===----------------------------------------------------------------------===//
//                         DuckDB
//
// Shared test utilities for external file cache tests.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/atomic.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/file_range.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"
#include "test_helpers.hpp"

#include <functional>

namespace duckdb {

class CachingTestFileGuard {
public:
	CachingTestFileGuard(const string &filename, const string &content);
	~CachingTestFileGuard();

	const string &GetPath() const;

private:
	string file_path;
};

const string CACHING_TEST_REMOTE_PREFIX = "s3://efc-test/";

class SimpleTrackingFileSystem : public LocalFileSystem {
public:
	string GetName() const override;
	bool CanHandleFile(const string &path) override;
	bool CanSeek() override;
	FileMetadata Stats(FileHandle &handle) override;
	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override;
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override;
	void ReadScattered(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location) override;
	vector<FileRange> TakeReads();

private:
	annotated_mutex reads_lock;
	vector<FileRange> reads DUCKDB_GUARDED_BY(reads_lock);
};

//! A file system that returns no ETag and timestamp_t(0) for Last-Modified, simulating servers that do not
//! provide cache-validation headers.
class NoValidationMetadataFileSystem : public LocalFileSystem {
public:
	string GetName() const override;
	bool CanHandleFile(const string &path) override;
	bool CanSeek() override;
	FileMetadata Stats(FileHandle &handle) override;
};

//! A file system without validators that grants a freshness deadline, simulating servers that send
//! no ETag/Last-Modified but do send Cache-Control max-age.
class FreshnessOnlyFileSystem : public NoValidationMetadataFileSystem {
public:
	string GetName() const override;
	FileMetadata Stats(FileHandle &handle) override;

	//! Freshness lifetime granted on each stat; negative values produce an already-expired deadline.
	int64_t max_age_micros = 600 * 1000000LL;
};

//! A local file system for the paths below [root] that fails what the test asks it to
class FaultyFileSystem : public LocalFileSystem {
public:
	explicit FaultyFileSystem(string root);

	string GetName() const override;
	bool CanHandleFile(const string &path) override;
	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override;
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override;
	void Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override;
	bool TryRemoveFile(Context &context, const string &filename) override;

	//! How many of the next reads and writes of the bytes of a block fail, not those of the metadata next to them
	atomic<idx_t> failing_reads {0};
	atomic<idx_t> failing_writes {0};
	//! How many of the next listings of the named copies of blocks fail
	atomic<idx_t> failing_listings {0};
	//! Whether no file can be opened to write
	atomic<bool> read_only {false};
	//! Whether no file can be removed
	atomic<bool> keeps_files {false};

protected:
	bool ListFilesExtended(Context &context, const string &directory,
	                       const std::function<void(OpenFileInfo &info)> &callback,
	                       const ListFilesOptions &options) override;

private:
	const string root;
};

//! In-memory DuckDB with the external file cache forced to also cache local files (off by default), so the external
//! file cache tests can exercise the cache machinery on local temp files.
DuckDB MakeCacheLocalFilesDB();

bool EventuallyTrue(const std::function<bool()> &condition);

//! A step in which a thread stays, without a CPU slot, until the test releases it
struct HeldStep {
	void Hold();

	atomic<bool> reached {false};
	atomic<bool> released {false};
};

//! Runs [first], which stays in [step], in a task of one session, and [second], which waits for [first], in a task of
//! another. Returns whether the one worker of [db] meanwhile runs the task of a third session, which releases [step]
bool GivesSlotWhileWaiting(DatabaseInstance &db, HeldStep &step, const std::function<void()> &first,
                           const std::function<void()> &second);

} // namespace duckdb
