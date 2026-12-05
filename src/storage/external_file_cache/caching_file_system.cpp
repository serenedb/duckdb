#include "duckdb/storage/external_file_cache/caching_file_system.hpp"

#include "duckdb/common/chrono.hpp"
#include "duckdb/common/enums/cache_validation_mode.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/memory_mapped_file.hpp"
#include "duckdb/formats/row_input.hpp"
#include "duckdb/logging/log_type.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/external_file_cache/external_file_cache_util.hpp"

namespace duckdb {

namespace {

constexpr idx_t MAPPED_READ_MIN_BYTES = idx_t(1) << 20;

FileBufferHandleGroup OnePin(FilePin pin) {
	vector<FilePin> pins;
	pins.push_back(std::move(pin));
	return FileBufferHandleGroup(std::move(pins));
}

} // namespace

//===----------------------------------------------------------------------===//
// CachingFileSystem
//===----------------------------------------------------------------------===//

CachingFileSystem::CachingFileSystem(FileSystem &file_system_p, DatabaseInstance &db_p)
    : file_system(file_system_p), db(db_p) {
}

CachingFileSystem::~CachingFileSystem() {
}

CachingFileSystem CachingFileSystem::Get(ClientContext &context) {
	return CachingFileSystem(FileSystem::GetFileSystem(context), *context.db);
}

unique_ptr<CachingFileHandle> CachingFileSystem::OpenFile(Context &context, const OpenFileInfo &path,
                                                          const FileOpenFlags &flags) {
	auto handle = unique_ptr<CachingFileHandle>(new CachingFileHandle(context, *this, path, flags));
	if (!handle->Initialize()) {
		return nullptr;
	}
	return handle;
}

bool CachingFileSystem::ShouldCacheFile(DatabaseInstance &db, const string &path) {
	if (FileSystem::IsRemoteFile(path)) {
		return true;
	}
	// Local files are not cached: the OS page cache already serves repeated reads
	return Settings::Get<CacheLocalFilesSetting>(db);
}

//===----------------------------------------------------------------------===//
// CachingFileHandle
//===----------------------------------------------------------------------===//

CachingFileHandle::CachingFileHandle(Context &context, CachingFileSystem &caching_file_system_p,
                                     const OpenFileInfo &path_p, FileOpenFlags flags_p)
    : context(context), file_system(caching_file_system_p.file_system), db(caching_file_system_p.db), path(path_p),
      flags(std::move(flags_p)),
      validate(ExternalFileCacheUtil::GetCacheValidationMode(path_p, context, caching_file_system_p.db)),
      caching_mode(path_p.GetCachingMode(CachingMode::ALWAYS_CACHE)), position(0) {
}

bool CachingFileHandle::Initialize() {
	// If caching is disabled, or if we must validate cache entries, we always have to open the file
	if (!CacheAllowed() || Validate() || !ExternalFileCache::Get(db).TryGetFile(path.path, known_info)) {
		auto handle = TryGetFileHandle();
		if (!handle) {
			return false;
		}
		// Snapshot the metadata with a single Stats call, avoiding repeated metadata lookups (e.g., fstat)
		auto opened = ExternalFileCacheUtil::GetFileInfo(*handle);
		annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		SetOpenedInfo(std::move(opened));
	} else {
		annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		cache_valid_until = known_info.validation.cache_valid_until;
	}
	if (StripForceFullDownloadIfPresent() && CacheAllowed()) {
		Read(GetFileSize(), 0);
	}
	size_at_open = GetFileSize();
	return true;
}

CachingFileHandle::~CachingFileHandle() {
}

bool CachingFileHandle::StripForceFullDownloadIfPresent() {
	auto &extended_info_p = path.extended_info;
	if (!extended_info_p) {
		return false;
	}

	auto &extended_info = *extended_info_p;
	bool force_full_download;
	if (!extended_info.TryGetOption("force_full_download", force_full_download)) {
		return false;
	}

	//! We do have 'force_full_download' - strip it
	auto new_extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
	*new_extended_info = extended_info;
	new_extended_info->options.erase("force_full_download");
	if (!new_extended_info->options.count("file_size")) {
		new_extended_info->options["file_size"] = Value::UBIGINT(GetFileSize());
	}
	path.extended_info = new_extended_info;
	return force_full_download;
}

bool CachingFileHandle::CacheAllowed() const {
	return caching_mode != CachingMode::NO_CACHING && CachingFileSystem::ShouldCacheFile(db, path.path) &&
	       ExternalFileCache::Get(db).IsEnabled();
}

shared_ptr<FileHandle> CachingFileHandle::GetFileHandle() {
	auto handle = TryGetFileHandle();
	if (!handle) {
		throw IOException("Cannot open file \"%s\": file does not exist", path.path);
	}
	return handle;
}

shared_ptr<FileHandle> CachingFileHandle::TryGetFileHandle() {
	const auto opened = [&]() {
		annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		return file_handle;
	};
	if (auto handle = opened()) {
		return handle;
	}
	const auto opening = ExternalFileCacheUtil::LockForIO(open_mutex);
	if (auto handle = opened()) {
		return handle;
	}

	// The cache reads blocks in parallel through one FileHandle. Request parallel access on it to avoid races in
	// implementations that require explicit opt-in for concurrent pread-style access (e.g., HTTPFS).
	auto internal_flags = flags | FileFlags::FILE_FLAGS_PARALLEL_ACCESS;
	internal_flags.SetCachingMode(CachingMode::NO_CACHING);
	auto handle = file_system.OpenFile(path, internal_flags);
	annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
	file_handle = std::move(handle);
	return file_handle;
}

void CachingFileHandle::SetOpenedInfo(ExternalFileCacheFileInfo opened) {
	cache_valid_until = opened.validation.cache_valid_until;
	opened_info = std::move(opened);
	info.store(&*opened_info, std::memory_order_release);
}

shared_ptr<InputFile> CachingFileHandle::GetInputFile() {
	if (!CacheAllowed()) {
		return nullptr;
	}
	shared_ptr<InputFile> file;
	{
		annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		file = cached_file;
	}
	if (!file) {
		ExternalFileCacheFileInfo current;
		shared_ptr<FileHandle> source;
		{
			annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
			current = Info();
			current.validation.cache_valid_until = cache_valid_until;
			if (opened_info) {
				source = file_handle;
			}
		}
		auto &cache = ExternalFileCache::Get(db);
		if (current.validation.IsCacheReuseProhibited() ||
		    (Validate() && !current.validation.cache_valid_until &&
		     !CacheValidation::HasValidationMetadata(current.validation))) {
			cache.ForgetFile(path.path);
			return nullptr;
		}
		file = cache.OpenFile(path.path, current, Validate(), std::move(source));
		annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		if (!cached_file) {
			cached_file = file;
		}
		file = cached_file;
	}
	const auto &cached = file->Info().validation;
	if (cached.IsExpired() || file->Blocks().Expired()) {
		return nullptr;
	}
	return file;
}

shared_ptr<FileHandle> CachingFileHandle::GetSource() {
	auto source = GetFileHandle();
	if (&Info() == &known_info) {
		auto opened = ExternalFileCacheUtil::GetFileInfo(*source);
		annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		if (!opened_info) {
			SetOpenedInfo(std::move(opened));
		}
	}
	return source;
}

bool CachingFileHandle::OpenSource(InputFile &file) {
	auto source = GetSource();
	if (!CacheValidation::IsAnotherVersion(file.Info().validation, Info().validation)) {
		file.SetSource(std::move(source));
		return true;
	}
	ExternalFileCache::Get(db).ForbidReuse(file);
	annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
	if (cached_file.get() == &file) {
		cached_file.reset();
	}
	return false;
}

void CachingFileHandle::ReadAndRecord(data_ptr_t buffer, idx_t nr_bytes, idx_t location) {
	auto handle = GetSource();
	ExternalFileCacheUtil::PrefaultLocalRead(*handle, buffer, nr_bytes);
	const auto read_start = steady_clock::now();
	handle->Read(context, buffer, nr_bytes, location);
	if (auto valid_until = handle->file_system.GetCacheValidUntil(*handle)) {
		const annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		CacheValidation::TightenDeadline(cache_valid_until, valid_until);
	}
	RecordReadThroughput(duration<double>(steady_clock::now() - read_start).count(), nr_bytes);
}

FileBufferHandleGroup CachingFileHandle::ReadUncached(idx_t nr_bytes, idx_t location) {
	auto buf = ExternalFileCache::AllocateUncached(db, nr_bytes);
	const auto data = buf.GetDataMutable();
	const idx_t piece_size = IsRemoteFile() ? Settings::Get<ExternalFileCacheRemoteMaxBlockSizeSetting>(db)
	                                        : Settings::Get<ExternalFileCacheLocalMaxBlockSizeSetting>(db);
	// idle worker threads also run async tasks, so the pieces are only sure to run serially without any other thread
	const bool single_threaded =
	    !TaskScheduler::GetScheduler(db).HasWorkers() ||
	    (TaskScheduler::QueryThreads(context) <= 1 && TaskScheduler::QueryAsyncThreads(context) == 0);
	const auto exact_uncached = [&]() {
		return !ExternalFileCache::Get(db).IsEnabled() &&
		       Settings::Get<ExternalFileCacheRequestSizingSetting>(db) == ExternalFileCacheRequestSizing::EXACT;
	};
	if (nr_bytes <= piece_size || !CachingFileSystem::ShouldCacheFile(db, path.path) || !CanSeek() || single_threaded ||
	    exact_uncached()) {
		ReadAndRecord(data, nr_bytes, location);
		return OnePin(std::move(buf));
	}
	// Split into the same pieces as cached reads.
	TaskExecutor executor(context, TaskSchedulerType::ASYNC);
	for (idx_t offset = 0; offset < nr_bytes; offset += piece_size) {
		executor.ScheduleTask(
		    [this, data, location, offset, size = MinValue(piece_size, nr_bytes - offset)]() {
			    ReadAndRecord(data + offset, size, location + offset);
		    },
		    "ReadRangeTask");
	}
	executor.WorkOnTasks();
	return OnePin(std::move(buf));
}

void CachingFileHandle::MapLocalFile() {
	auto client = context.TryGetClientContext();
	if (!client || CacheAllowed() || !OnDiskFile()) {
		return;
	}
	auto mapping = MapForReading(*client, path.path, true, GetFileSize(), 0);
	if (mapping) {
		rows = make_shared_ptr<MappedRowSource>(shared_ptr<MemoryMappedFile>(std::move(mapping)));
	}
}

FileBufferHandleGroup CachingFileHandle::PinMapped(idx_t nr_bytes, idx_t location) {
	const auto &mapping = rows->Mapping();
	const auto data = mapping->GetData(location, nr_bytes);
	GetFileHandle()->ReadInPlace(context, nr_bytes, location);
	vector<FilePin> pins;
	pins.emplace_back(make_shared_ptr<MappedRange>(mapping, location, location + nr_bytes), data, nr_bytes);
	return FileBufferHandleGroup(std::move(pins));
}

FileBufferHandleGroup CachingFileHandle::Read(const idx_t nr_bytes, const idx_t location,
                                              const std::span<const FileRange> absorb_ranges) {
	if (nr_bytes == 0) {
		return FileBufferHandleGroup();
	}
	if (rows && nr_bytes >= MAPPED_READ_MIN_BYTES) {
		rows->Want(location, location + nr_bytes);
		return PinMapped(nr_bytes, location);
	}
	auto file = GetInputFile();
	if (!file) {
		return ReadUncached(nr_bytes, location);
	}
	if (MinValue(location + nr_bytes, size_at_open) > file->GetSize()) {
		throw IOException("Cannot read %llu bytes at offset %llu of \"%s\": the file had %llu bytes when it was opened "
		                  "and has %llu now",
		                  nr_bytes, location, path.path, size_at_open, file->GetSize());
	}
	if (location >= file->GetSize()) {
		return FileBufferHandleGroup();
	}
	DUCKDB_LOG(context, ExternalFileCacheLogType, path.path, ExternalFileCacheLogType::READ_EVENT,
	           MinValue(nr_bytes, file->GetSize() - location), location);
	auto &cache = ExternalFileCache::Get(db);
	vector<FilePin> pins;
	if (!file->HasSource()) {
		pins = cache.TryPinRange(*file, location, nr_bytes, context);
		if (pins.empty() && !OpenSource(*file)) {
			return Read(nr_bytes, location, absorb_ranges);
		}
	}
	if (pins.empty()) {
		pins = cache.PinRangeOfWhole(*file, location, nr_bytes, {context, absorb_ranges});
	}
	if (file->ReuseForbidden()) {
		cache.ForbidReuse(*file);
		annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		cached_file.reset();
		cache_valid_until = timestamp_t::ninfinity();
	}
	return FileBufferHandleGroup(std::move(pins));
}

optional<FileBufferHandleGroup> CachingFileHandle::TryReadResident(const idx_t nr_bytes, const idx_t location) {
	if (nr_bytes == 0) {
		return FileBufferHandleGroup();
	}
	if (rows && nr_bytes >= MAPPED_READ_MIN_BYTES) {
		if (!rows->Mapping()->IsCached(location, nr_bytes)) {
			return nullopt;
		}
		return PinMapped(nr_bytes, location);
	}
	auto file = GetInputFile();
	if (!file || location >= file->GetSize() || nr_bytes > file->GetSize() - location) {
		return nullopt;
	}
	auto pins = ExternalFileCache::Get(db).TryPinRange(*file, location, nr_bytes, context);
	if (pins.empty()) {
		return nullopt;
	}
	DUCKDB_LOG(context, ExternalFileCacheLogType, path.path, ExternalFileCacheLogType::READ_EVENT, nr_bytes, location);
	return FileBufferHandleGroup(std::move(pins));
}

optional_idx CachingFileHandle::ReadAhead(const idx_t nr_bytes, const idx_t location, const idx_t needed) {
	auto file = GetInputFile();
	if (!file || file->IsUnbacked()) {
		return optional_idx();
	}
	const auto end = MinValue(location + nr_bytes, file->GetSize());
	if (location >= end || file->GetCache().IsHeld(*file, location, end - location) ||
	    Settings::Get<ExternalFileCacheRequestSizingSetting>(db) == ExternalFileCacheRequestSizing::EXACT) {
		return location + nr_bytes;
	}
	if (!file->HasSource() && !OpenSource(*file)) {
		return ReadAhead(nr_bytes, location, needed);
	}
	const auto asked = file->ReadAhead(location, end - location, MinValue(needed, end - location), context);
	return asked < end ? MaxValue(asked, location) : location + nr_bytes;
}

FileBufferHandleGroup CachingFileHandle::Read(idx_t &nr_bytes) {
	// If we can't seek, we can't use the cache for these calls,
	// because we won't be able to seek over any parts we skipped by reading from the cache
	if (!CanSeek() || !GetInputFile()) {
		auto buf = ExternalFileCache::AllocateUncached(db, nr_bytes);
		auto file_handle = GetSource();
		// Do positional read if handle can seek, otherwise have to fallback to sequential read.
		if (file_handle->CanSeek()) {
			const auto file_size = file_handle->GetFileSize();
			nr_bytes = position >= file_size ? 0 : MinValue(nr_bytes, file_size - position);
			file_handle->Read(context, buf.GetDataMutable(), nr_bytes, position);
		} else {
			nr_bytes = NumericCast<idx_t>(file_handle->Read(context, buf.GetDataMutable(), nr_bytes));
		}
		buf.Narrow(0, nr_bytes);
		position += nr_bytes;
		return OnePin(std::move(buf));
	}

	const idx_t file_size = GetFileSize();
	if (position >= file_size) {
		nr_bytes = 0;
		return {};
	}

	nr_bytes = MinValue(nr_bytes, file_size - position);
	auto group = Read(nr_bytes, position);
	position += nr_bytes;
	return group;
}

void CachingFileHandle::ReadInPlace(idx_t nr_bytes, idx_t location) {
	GetFileHandle()->ReadInPlace(context, nr_bytes, location);
}

string CachingFileHandle::GetPath() const {
	return path.path;
}

idx_t CachingFileHandle::GetFileSize() {
	return MaxValue(size_at_open, Info().validation.file_size);
}

timestamp_t CachingFileHandle::GetLastModifiedTime() {
	return Info().validation.last_modified;
}

string CachingFileHandle::GetVersionTag() {
	return Info().validation.version_tag;
}

CacheValidationInfo CachingFileHandle::GetValidationInfo() const {
	return Info().validation;
}

bool CachingFileHandle::Validate() const {
	if (!CachingFileSystem::ShouldCacheFile(db, path.path)) {
		// uncached files have no stale state to serve, so their metadata must always be read fresh
		return true;
	}
	switch (validate) {
	case CacheValidationMode::VALIDATE_ALL:
		return true;
	case CacheValidationMode::VALIDATE_REMOTE:
		return FileSystem::IsRemoteFile(path.path);
	case CacheValidationMode::NO_VALIDATION:
		return false;
	default:
		return true;
	}
}

bool CachingFileHandle::CanSeek() {
	return Info().can_seek;
}

bool CachingFileHandle::IsRemoteFile() const {
	return FileSystem::IsRemoteFile(path.path);
}

bool CachingFileHandle::OnDiskFile() {
	return Info().on_disk;
}

bool CachingFileHandle::TryGetNetworkThroughput(NetworkThroughputEstimate &result) {
	// Remote files measure throughput in their own file system; local files fit it from this handle's own reads, which
	// the cache makes for it when it may.
	if (GetFileHandle()->TryGetNetworkThroughput(result)) {
		return true;
	}
	shared_ptr<InputFile> file;
	{
		const annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		file = cached_file;
	}
	return (file && file->TryGetThroughput(result)) || throughput_estimator.TryEstimate(result);
}

idx_t CachingFileHandle::CountCachedBlocks(idx_t location, idx_t nr_bytes) {
	const auto file = GetInputFile();
	return file ? ExternalFileCache::Get(db).CountCachedParts(*file, location, nr_bytes) : 0;
}

bool CachingFileHandle::IsCached(idx_t location, idx_t nr_bytes) {
	const auto file = GetInputFile();
	return file && location <= file->GetSize() && nr_bytes <= file->GetSize() - location &&
	       ExternalFileCache::Get(db).IsCached(*file, location, nr_bytes);
}

idx_t CachingFileHandle::GetPinnedMemory(idx_t location, idx_t nr_bytes, idx_t &counted) {
	const auto file = GetInputFile();
	if (!file) {
		return BufferManager::GetAllocSize(nr_bytes + Storage::DEFAULT_BLOCK_HEADER_SIZE);
	}
	const auto &blocks = file->Blocks();
	const auto start = MaxValue(counted, blocks.BlockStart(blocks.BlockOf(location)));
	const auto end = MinValue(blocks.BlockStart(blocks.BlockCountOf(location + nr_bytes)), file->GetSize());
	if (nr_bytes == 0 || start >= end) {
		return 0;
	}
	counted = end;
	return BufferManager::GetAllocSize(end - start);
}

idx_t CachingFileHandle::GetMaxMemory() const {
	return BufferManager::GetBufferManager(db).GetMaxMemory();
}

void CachingFileHandle::RecordReadThroughput(double total_seconds, idx_t bytes) {
	if (IsRemoteFile() || !(total_seconds > 0)) {
		return;
	}
	throughput_estimator.AddSample(total_seconds, bytes);
}

idx_t CachingFileHandle::SeekPosition() {
	return position;
}

void CachingFileHandle::Seek(idx_t location) {
	position = location;
	shared_ptr<FileHandle> handle;
	{
		const annotated_lock_guard<annotated_mutex> guard(file_handle_mutex);
		handle = file_handle;
	}
	if (handle) {
		handle->Seek(location);
	}
}

} // namespace duckdb
