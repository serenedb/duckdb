//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/storage/external_file_cache_util.cpp
//
//
//===----------------------------------------------------------------------===//

#include "duckdb/storage/external_file_cache/external_file_cache_util.hpp"

#include "duckdb/common/enums/cache_validation_mode.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

namespace duckdb {

CacheValidationInfo ExternalFileCacheUtil::GetValidationInfo(FileHandle &handle) {
	auto stats = handle.Stats();
	CacheValidationInfo result;
	result.file_size = NumericCast<idx_t>(stats.file_size);
	result.last_modified = stats.last_modification_time;
	result.cache_valid_until = stats.cache_valid_until;
	result.version_tag = std::move(stats.version_tag);
	return result;
}

void ExternalFileCacheUtil::PrefaultLocalRead(const FileHandle &handle, data_ptr_t buffer, idx_t size) {
	if (!handle.file_system.IsLocalFileSystem()) {
		return;
	}
	for (idx_t offset = 0; offset < size; offset += 4096) {
		buffer[offset] = 0;
	}
}

unique_lock<mutex> ExternalFileCacheUtil::LockForIO(mutex &lock) {
	unique_lock<mutex> guard(lock, std::try_to_lock);
	if (!guard.owns_lock()) {
		const TaskScheduler::BlockingScope blocking;
		guard.lock();
	}
	return guard;
}

CacheValidationMode ExternalFileCacheUtil::GetCacheValidationMode(const OpenFileInfo &info,
                                                                  optional_ptr<Context> context, DatabaseInstance &db) {
	// First check if explicitly set in OpenFileInfo options (per-file override).
	bool validate_cache;
	if (info.extended_info != nullptr &&
	    info.extended_info->TryGetOption("validate_external_file_cache", validate_cache)) {
		return validate_cache ? CacheValidationMode::VALIDATE_ALL : CacheValidationMode::NO_VALIDATION;
	}

	// If context are available, check client-local settings first, then fall back to database config.
	if (context) {
		return Settings::Get<ValidateExternalFileCacheSetting>(*context);
	}

	// No context, fall back to database config.
	return Settings::Get<ValidateExternalFileCacheSetting>(db);
}

} // namespace duckdb
