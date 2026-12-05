//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/external_file_cache/caching_file_system.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/atomic.hpp"
#include "duckdb/common/enums/cache_validation_mode.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/winapi.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/storage/caching_mode.hpp"
#include "duckdb/storage/external_file_cache/cache_validation.hpp"
#include "duckdb/storage/external_file_cache/external_file_cache.hpp"
#include "duckdb/storage/external_file_cache/file_buffer_handle_group.hpp"

#include <span>

namespace duckdb {

class ClientContext;
class DatabaseInstance;
class CachingFileSystem;
class MappedRowSource;

struct CachingFileHandle {
	friend class CachingFileSystem;

private:
	CachingFileHandle(Context &context, CachingFileSystem &caching_file_system, const OpenFileInfo &path,
	                  FileOpenFlags flags);

public:
	DUCKDB_API ~CachingFileHandle();

public:
	//! Get shared ownership of the underlying FileHandle
	DUCKDB_API shared_ptr<FileHandle> GetFileHandle();
	DUCKDB_API void MapLocalFile();
	//! Read [nr_bytes] bytes at the requested [location].
	//! Returns a buffer handle group that keeps the data pinned in memory.
	//! Within [absorb_ranges], cached blocks are re-fetched with the gaps around them when that saves a request (see
	//! ExternalFileCacheRead)
	DUCKDB_API FileBufferHandleGroup Read(idx_t nr_bytes, idx_t location,
	                                      std::span<const FileRange> absorb_ranges = {});
	//! Try to pin the entire range from resident cache buffers (or from the page cache, if the file is mapped)
	//! without file I/O or waiting for a fetch.
	//! On a miss, releases any acquired pins and returns nullopt.
	DUCKDB_API optional<FileBufferHandleGroup> TryReadResident(idx_t nr_bytes, idx_t location);
	DUCKDB_API optional_idx ReadAhead(idx_t nr_bytes, idx_t location, idx_t needed);
	//! Whether the settings let this file's reads go through the external file cache
	DUCKDB_API bool CacheAllowed() const;
	Context &GetContext() const {
		return context;
	}
	//! Read [nr_bytes] bytes and sets [nr_bytes] to the actually read bytes.
	DUCKDB_API FileBufferHandleGroup Read(idx_t &nr_bytes);
	//! Tell the file system of a read of [nr_bytes] bytes at [location] that its caller makes itself
	DUCKDB_API void ReadInPlace(idx_t nr_bytes, idx_t location);
	//! Get some properties of the file
	DUCKDB_API string GetPath() const;
	DUCKDB_API idx_t GetFileSize();
	DUCKDB_API timestamp_t GetLastModifiedTime();
	DUCKDB_API string GetVersionTag();
	DUCKDB_API CacheValidationInfo GetValidationInfo() const;
	DUCKDB_API bool Validate() const;
	DUCKDB_API bool CanSeek();
	DUCKDB_API bool IsRemoteFile() const;
	DUCKDB_API bool OnDiskFile();
	DUCKDB_API bool TryGetNetworkThroughput(NetworkThroughputEstimate &result);
	//! How many separate parts of [location, location + nr_bytes) shorter than one request are cached, in memory or in
	//! a temporary file (see ExternalFileCache::CountCachedParts); 0 without a cache
	DUCKDB_API idx_t CountCachedBlocks(idx_t location, idx_t nr_bytes);
	//! Whether the cache can serve all of [location, location + nr_bytes) without a read; false without a cache
	DUCKDB_API bool IsCached(idx_t location, idx_t nr_bytes);
	//! The memory that a read of [nr_bytes] bytes at [location] keeps while its result lives: the blocks they lie in
	//! when the file is cached, otherwise a buffer. It leaves out the blocks before the offset [counted], which an
	//! earlier read of the caller keeps, and moves [counted] to the end of its own
	DUCKDB_API idx_t GetPinnedMemory(idx_t location, idx_t nr_bytes, idx_t &counted);
	//! The memory limit of the buffer manager that holds the cached blocks
	DUCKDB_API idx_t GetMaxMemory() const;
	DUCKDB_API idx_t SeekPosition();
	DUCKDB_API void Seek(idx_t location);

private:
	//! Open the file unless cached blocks allow deferring it; returns false if the file system returned no handle
	bool Initialize();
	//! Open the underlying FileHandle if not yet open; returns nullptr if the file system returned no handle
	shared_ptr<FileHandle> TryGetFileHandle();
	//! Remove the 'force_full_download' option from the file handle if present, and return whether it was present
	bool StripForceFullDownloadIfPresent();
	//! The external file cache's view of the file, registered on first use; null when reads must not use the cache
	shared_ptr<InputFile> GetInputFile();
	shared_ptr<FileHandle> GetSource();
	bool OpenSource(InputFile &file);
	void SetOpenedInfo(ExternalFileCacheFileInfo opened) DUCKDB_REQUIRES(file_handle_mutex);
	const ExternalFileCacheFileInfo &Info() const {
		return *info.load(std::memory_order_acquire);
	}
	//! Read without caching, splitting large reads of cacheable files into parallel reads of at most a piece.
	FileBufferHandleGroup ReadUncached(idx_t nr_bytes, idx_t location);
	//! Read into [buffer] without caching, and record the time and the freshness deadline of the response
	void ReadAndRecord(data_ptr_t buffer, idx_t nr_bytes, idx_t location);
	FileBufferHandleGroup PinMapped(idx_t nr_bytes, idx_t location);
	//! Record a timed read of a local file into the throughput estimate
	void RecordReadThroughput(double total_seconds, idx_t bytes);

private:
	Context &context;
	//! The file system, held directly because the caching file system can be destroyed before this handle
	FileSystem &file_system;
	//! The DatabaseInstance
	DatabaseInstance &db;
	//! For opening the file (possibly with extra info)
	OpenFileInfo path;
	//! Flags used to open the file
	FileOpenFlags flags;
	//! Cache validation mode for this file
	CacheValidationMode validate;
	const CachingMode caching_mode;

	ExternalFileCacheFileInfo known_info;
	//! The metadata of the file: from the cache when it knew the file at the open, until a read needs the file itself,
	//! otherwise from opening it
	atomic<const ExternalFileCacheFileInfo *> info {&known_info};
	idx_t size_at_open = 0;
	//! Held while the file opens, so that readers of cached bytes do not wait for it
	mutex open_mutex;
	annotated_mutex file_handle_mutex;
	//! File handle for the internal filesystem.
	shared_ptr<FileHandle> file_handle DUCKDB_GUARDED_BY(file_handle_mutex);
	optional<ExternalFileCacheFileInfo> opened_info DUCKDB_GUARDED_BY(file_handle_mutex);
	//! The freshness deadline of the metadata, which the responses to this handle's reads tighten
	optional<timestamp_t> cache_valid_until DUCKDB_GUARDED_BY(file_handle_mutex);
	shared_ptr<InputFile> cached_file DUCKDB_GUARDED_BY(file_handle_mutex);

	//! Current position (if non-seeking reads)
	idx_t position;
	shared_ptr<MappedRowSource> rows;

	//! Throughput fitted from this handle's own uncached reads, used for local files (remote files measure their
	//! own).
	ReadThroughputEstimator throughput_estimator;
};

class CachingFileSystem {
private:
	friend struct CachingFileHandle;

public:
	// Notice, the provided [file_system] should be a raw, non-caching filesystem.
	DUCKDB_API CachingFileSystem(FileSystem &file_system, DatabaseInstance &db);
	DUCKDB_API ~CachingFileSystem();

public:
	DUCKDB_API static CachingFileSystem Get(ClientContext &context);

	DUCKDB_API unique_ptr<CachingFileHandle> OpenFile(Context &context, const OpenFileInfo &path,
	                                                  const FileOpenFlags &flags);

private:
	//! Whether reads of [path] go through the external file cache: remote files, and local ones when
	//! cache_local_files is set
	static bool ShouldCacheFile(DatabaseInstance &db, const string &path);

	//! The Client FileSystem (needs to be client-specific so we can do, e.g., HTTPFS profiling)
	FileSystem &file_system;
	//! The DatabaseInstance.
	DatabaseInstance &db;
};

} // namespace duckdb
