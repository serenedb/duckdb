#include "test_helpers.hpp"
#include "caching_test_utils.hpp"

#include "duckdb/common/algorithm.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/storage/block_copy_store.hpp"

#include <chrono>
#include <thread>

namespace duckdb {

CachingTestFileGuard::CachingTestFileGuard(const string &filename, const string &content)
    : file_path(TestCreatePath(filename)) {
	auto &local_fs = TestLocalFileSystem();
	auto handle = local_fs.OpenFile(file_path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
	handle->Write(TestServicesContext(), const_cast<char *>(content.data()), content.size(), 0);
	handle->Sync();
}

CachingTestFileGuard::~CachingTestFileGuard() {
	auto &local_fs = TestLocalFileSystem();
	local_fs.TryRemoveFile(file_path);
}

const string &CachingTestFileGuard::GetPath() const {
	return file_path;
}

DuckDB MakeCacheLocalFilesDB() {
	DBConfig config;
	config.SetOptionByName("cache_local_files", true);
	return DuckDB(":memory:", &config);
}

string SimpleTrackingFileSystem::GetName() const {
	return "TrackingFileSystem";
}

bool SimpleTrackingFileSystem::CanHandleFile(const string &path) {
	return StringUtil::StartsWith(path, TestDirectoryPath());
}

bool SimpleTrackingFileSystem::CanSeek() {
	return true;
}

FileMetadata SimpleTrackingFileSystem::Stats(FileHandle &handle) {
	auto metadata = LocalFileSystem::Stats(handle);
	metadata.version_tag = StringUtil::Format("%lld:%lld", metadata.file_size, metadata.last_modification_time.value);
	return metadata;
}

unique_ptr<FileHandle> SimpleTrackingFileSystem::OpenFile(Context &context, const string &path, FileOpenFlags flags) {
	if (!StringUtil::StartsWith(path, CACHING_TEST_REMOTE_PREFIX)) {
		return LocalFileSystem::OpenFile(context, path, flags);
	}
	auto handle = LocalFileSystem::OpenFile(context, path.substr(CACHING_TEST_REMOTE_PREFIX.size()), flags);
	handle->path = path;
	return handle;
}

void SimpleTrackingFileSystem::Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) {
	{
		annotated_lock_guard<annotated_mutex> guard(reads_lock);
		reads.emplace_back(location, NumericCast<idx_t>(nr_bytes));
	}
	LocalFileSystem::Read(handle, buffer, nr_bytes, location);
}

void SimpleTrackingFileSystem::ReadScattered(FileHandle &handle, std::span<const FileReadTarget> targets,
                                             idx_t location) {
	BaseFileSystem::ReadScattered(handle, targets, location);
}

vector<FileRange> SimpleTrackingFileSystem::TakeReads() {
	annotated_lock_guard<annotated_mutex> guard(reads_lock);
	auto result = std::move(reads);
	reads.clear();
	std::sort(result.begin(), result.end(), [](const FileRange &a, const FileRange &b) {
		return a.offset < b.offset || (a.offset == b.offset && a.size < b.size);
	});
	return result;
}

string NoValidationMetadataFileSystem::GetName() const {
	return "NoValidationMetadataFileSystem";
}

bool NoValidationMetadataFileSystem::CanHandleFile(const string &path) {
	return StringUtil::StartsWith(path, TestDirectoryPath());
}

bool NoValidationMetadataFileSystem::CanSeek() {
	return true;
}

FileMetadata NoValidationMetadataFileSystem::Stats(FileHandle &handle) {
	auto metadata = LocalFileSystem::Stats(handle);
	metadata.last_modification_time = timestamp_t(0);
	metadata.version_tag.clear();
	return metadata;
}

string FreshnessOnlyFileSystem::GetName() const {
	return "FreshnessOnlyFileSystem";
}

FileMetadata FreshnessOnlyFileSystem::Stats(FileHandle &handle) {
	auto metadata = NoValidationMetadataFileSystem::Stats(handle);
	metadata.cache_valid_until = timestamp_t(Timestamp::GetCurrentTimestamp().value + max_age_micros);
	return metadata;
}

//! Blocks are read and written in whole sectors
static constexpr int64_t SMALLEST_BLOCK = 4096;

static bool TakeFailure(atomic<idx_t> &left) {
	auto current = left.load();
	while (current != 0 && !left.compare_exchange_weak(current, current - 1)) {
	}
	return current != 0;
}

FaultyFileSystem::FaultyFileSystem(string root_p) : root(std::move(root_p)) {
}

string FaultyFileSystem::GetName() const {
	return "FaultyFileSystem";
}

bool FaultyFileSystem::CanHandleFile(const string &path) {
	return StringUtil::StartsWith(path, root);
}

unique_ptr<FileHandle> FaultyFileSystem::OpenFile(Context &context, const string &path, FileOpenFlags flags) {
	if (read_only && flags.OpenForWriting()) {
		throw IOException("Injected failure to open \"%s\" to write", path);
	}
	return LocalFileSystem::OpenFile(context, path, flags);
}

void FaultyFileSystem::Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) {
	if (nr_bytes >= SMALLEST_BLOCK && TakeFailure(failing_reads)) {
		throw IOException("Injected failure to read \"%s\"", handle.path);
	}
	LocalFileSystem::Read(handle, buffer, nr_bytes, location);
}

void FaultyFileSystem::Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) {
	if (nr_bytes >= SMALLEST_BLOCK && TakeFailure(failing_writes)) {
		throw IOException("Injected failure to write \"%s\"", handle.path);
	}
	LocalFileSystem::Write(handle, buffer, nr_bytes, location);
}

bool FaultyFileSystem::TryRemoveFile(Context &context, const string &filename) {
	if (keeps_files) {
		throw IOException("Injected failure to remove \"%s\"", filename);
	}
	return LocalFileSystem::TryRemoveFile(context, filename);
}

bool FaultyFileSystem::ListFilesExtended(Context &context, const string &directory,
                                         const std::function<void(OpenFileInfo &info)> &callback,
                                         const ListFilesOptions &options) {
	if (StringUtil::EndsWith(directory, BlockCopyStore::DIRECTORY) && TakeFailure(failing_listings)) {
		throw IOException("Injected failure to list \"%s\"", directory);
	}
	return LocalFileSystem::ListFilesExtended(context, directory, callback, options);
}

bool EventuallyTrue(const std::function<bool()> &condition) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!condition()) {
		if (std::chrono::steady_clock::now() >= deadline) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return true;
}

static bool AwaitFlag(const atomic<bool> &flag) {
	return EventuallyTrue([&] { return flag.load(); });
}

void HeldStep::Hold() {
	reached = true;
	const TaskScheduler::BlockingScope blocking;
	while (!released) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

bool GivesSlotWhileWaiting(DatabaseInstance &db, HeldStep &step, const std::function<void()> &first,
                           const std::function<void()> &second) {
	atomic<bool> waiting {false};
	auto &scheduler = TaskScheduler::GetScheduler(db);
	TaskExecutor holder(scheduler, scheduler.CreateAccount(SchedulerClass::FOREGROUND));
	TaskExecutor waiter(scheduler, scheduler.CreateAccount(SchedulerClass::FOREGROUND));
	TaskExecutor releaser(scheduler, scheduler.CreateAccount(SchedulerClass::FOREGROUND));
	holder.ScheduleTask([&]() { first(); }, "HoldingTask");
	const bool held = AwaitFlag(step.reached);
	waiter.ScheduleTask(
	    [&]() {
		    waiting = true;
		    second();
	    },
	    "WaitingTask");
	const bool started = AwaitFlag(waiting);
	releaser.ScheduleTask([&]() { step.released = true; }, "ReleasingTask");
	const bool released = AwaitFlag(step.released);
	step.released = true;
	releaser.WorkOnTasks();
	waiter.WorkOnTasks();
	holder.WorkOnTasks();
	return held && started && released;
}

} // namespace duckdb
