//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/external_file_cache/external_file_cache_util.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/cache_validation_mode.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/storage/external_file_cache/cache_validation.hpp"

namespace duckdb {

struct ExternalFileCacheFileInfo;
struct OpenFileInfo;
struct FileHandle;
class DatabaseInstance;
class Context;

struct ExternalFileCacheUtil {
	//! The metadata of an open file, from one stat of its handle: every way into the cache records it, so that a later
	//! open of the same version asks the store nothing
	DUCKDB_API static ExternalFileCacheFileInfo GetFileInfo(FileHandle &handle);

	//! Pre-faults the buffer of a read of [handle] before the kernel fills it, when [handle] is a local file
	DUCKDB_API static void PrefaultLocalRead(const FileHandle &handle, data_ptr_t buffer, idx_t size);

	//! Takes [lock], which its holders keep while they open or read a file: a worker that waits for one of them gives
	//! its CPU slot away meanwhile
	DUCKDB_API static unique_lock<mutex> LockForIO(mutex &lock);

	//! Get the cache validation mode in order of file open info, execution context (for client-local settings), or
	//! database config.
	DUCKDB_API static CacheValidationMode GetCacheValidationMode(const OpenFileInfo &info,
	                                                             optional_ptr<Context> context, DatabaseInstance &db);
};

} // namespace duckdb
