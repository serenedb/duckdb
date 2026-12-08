//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/base_file_system.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/enums/file_compression_type.hpp"
#include "duckdb/common/enums/file_glob_options.hpp"
#include "duckdb/common/enums/file_write_mode.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/file_buffer.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/path.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector.hpp"

#include <cstring>
#include <functional>
#include <span>

#undef CreateDirectory
#undef MoveFile
#undef RemoveDirectory

namespace duckdb {

class AttachedDatabase;
class DatabaseInstance;
class BaseFileSystem;
class FileSystem;
class Logger;
class ClientContext;
class Context;
class CompressedFileSystem;
class InputFile;
class MemoryMappedFile;
struct MMapOptions;
class MultiFileList;

enum class CreateDirectoryMode : uint8_t {
	//! Create the target directory only; its parent directory must already exist.
	SINGLE,
	//! Create the target directory and any missing parent directories.
	RECURSIVE
};

enum class RemoveDirectoryMode : uint8_t {
	//! Remove the target only; return false if it is missing or non-empty and never remove its contents.
	SINGLE,
	//! Remove the target directory and all files and directories contained in it.
	RECURSIVE
};

struct CreateDirectoryOptions {
	CreateDirectoryMode mode = CreateDirectoryMode::SINGLE;
	bool sync = false;
	bool shared = false;
};

struct RemoveDirectoryOptions {
	RemoveDirectoryMode mode = RemoveDirectoryMode::SINGLE;
	//! Fails with the reason when something of the directory cannot be removed, instead of leaving it; a directory
	//! that does not exist is still no failure
	bool strict = false;
};

struct ListFilesOptions {
	bool recursive = false;
	//! Fails with the reason when a directory cannot be read or one of its entries cannot be examined, instead of
	//! listing less; a directory that does not exist still lists nothing
	bool strict = false;
};

enum class FileType {
	//! Regular file
	FILE_TYPE_REGULAR,
	//! Directory
	FILE_TYPE_DIR,
	//! FIFO named pipe
	FILE_TYPE_FIFO,
	//! Socket
	FILE_TYPE_SOCKET,
	//! Symbolic link
	FILE_TYPE_LINK,
	//! Block device
	FILE_TYPE_BLOCKDEV,
	//! Character device
	FILE_TYPE_CHARDEV,
	//! Unknown or invalid file handle
	FILE_TYPE_INVALID,
};

enum class FileSyncParallelism : uint8_t { SERIAL, PARALLEL };

enum class FileExistence : uint8_t { EXISTS, MISSING, FORBIDDEN, UNKNOWN };

struct FileMetadata {
	int64_t file_size = -1;
	timestamp_t last_modification_time = timestamp_t::ninfinity();
	FileType file_type = FileType::FILE_TYPE_INVALID;
	optional_idx device_id;
	optional_idx file_id;
	//! Optional: tag that uniquely identifies the version of the file (e.g., HTTP ETag).
	//! Empty if the storage backend does not provide one.
	string version_tag;
	//! Time until which (inclusive) cached data may be served without revalidation.
	//! Unset means the backend provides no freshness information; infinities mean always valid/invalid.
	optional<timestamp_t> cache_valid_until;

	// A key-value pair of the extended file metadata, which could store any attributes.
	unordered_map<string, Value> extended_file_info;
};

//! Bytes after the end of a file written from start to end, which its writer fills in place
struct FileWriteWindow {
	data_ptr_t data = nullptr;
	idx_t size = 0;
};

//! Writes a new file from start to end in place: the bytes of the file are written straight into the windows it
//! gives. A writer destroyed before it closes aborts
class FileWriter {
public:
	DUCKDB_API virtual ~FileWriter();

	//! The memory the next bytes of the file go to, at least one byte
	DUCKDB_API virtual FileWriteWindow Window() = 0;
	//! Appends the first [nr_bytes] bytes of the last window, whose CRC32C is [crc32c], to the file
	DUCKDB_API virtual void Commit(idx_t nr_bytes, uint32_t crc32c) = 0;
	//! Appends [nr_bytes] bytes of the caller's, after a commit, when the writer takes them that way at least as
	//! cheaply as through its windows. Returns false, having written nothing, when they have to go through a window
	DUCKDB_API virtual bool Append(const_data_ptr_t data, idx_t nr_bytes) = 0;
	//! Finishes the file at the bytes committed
	DUCKDB_API virtual void Close() = 0;
	//! Drops the file and the bytes committed
	DUCKDB_API virtual void Abort() noexcept = 0;
};

class FileWriteHold {
public:
	DUCKDB_API virtual ~FileWriteHold();
};

//! A buffer one piece of a scattered read fills, or the bytes it skips when it has no data
struct FileReadTarget {
	data_ptr_t data = nullptr;
	idx_t size = 0;

	//! The bytes a scattered read into [targets] reads
	static idx_t TotalSize(std::span<const FileReadTarget> targets) {
		idx_t size = 0;
		for (auto &target : targets) {
			size += target.size;
		}
		return size;
	}
};

//! Told, while a scattered read goes on, how many of its targets hold their bytes for good: a reader of the first
//! bytes of a long read does not wait for its last ones
class FileReadProgress {
public:
	virtual ~FileReadProgress() = default;
	//! The first [count] targets are filled
	virtual void Filled(idx_t count) = 0;
};

class FileReadTargetWriter {
public:
	explicit FileReadTargetWriter(std::span<const FileReadTarget> targets_p,
	                              optional_ptr<FileReadProgress> progress_p = nullptr)
	    : targets(targets_p), capacity(FileReadTarget::TotalSize(targets_p)), progress(progress_p) {
	}

	idx_t Capacity() const {
		return capacity;
	}
	idx_t Written() const {
		return written;
	}

	bool Write(const_data_ptr_t data, idx_t size) {
		if (size > capacity - written) {
			return false;
		}
		written += size;
		while (size > 0) {
			auto &target = targets[index];
			const auto chunk = MinValue(size, target.size - offset);
			if (target.data && index >= told) {
				memcpy(target.data + offset, data, chunk);
			}
			data += chunk;
			size -= chunk;
			offset += chunk;
			if (offset == target.size) {
				index++;
				offset = 0;
				if (publishing && index > told) {
					told = index;
					progress->Filled(index);
				}
			}
		}
		return true;
	}

	//! The bytes written from here on are final: the progress is told of every target they fill
	void Publish() {
		publishing = bool(progress);
	}

	//! Starts over, unpublished. The targets the progress was told of keep their bytes: they may be read already
	void Reset() {
		index = 0;
		offset = 0;
		written = 0;
		publishing = false;
	}

private:
	std::span<const FileReadTarget> targets;
	idx_t capacity;
	optional_ptr<FileReadProgress> progress;
	idx_t index = 0;
	idx_t offset = 0;
	idx_t written = 0;
	//! The targets the progress was told of
	idx_t told = 0;
	bool publishing = false;
};

//! Measured network throughput for a (remote) file handle. Used to size prefetch coalescing gaps.
struct NetworkThroughputEstimate {
	//! Round-trip latency + request setup, in seconds
	double latency_seconds = 0;
	//! Single-stream throughput, in bytes per second
	double bandwidth_bytes_per_s = 0;
};

struct FileHandle {
public:
	DUCKDB_API FileHandle(BaseFileSystem &file_system, string path, FileOpenFlags flags);
	FileHandle(const FileHandle &) = delete;
	DUCKDB_API virtual ~FileHandle();

	// Read at [nr_bytes] bytes into [buffer], and return the bytes actually read.
	// File offset will be changed, which advances for number of bytes read.
	DUCKDB_API int64_t Read(void *buffer, idx_t nr_bytes);
	DUCKDB_API int64_t Read(Context &context, void *buffer, idx_t nr_bytes);
	DUCKDB_API int64_t Write(void *buffer, idx_t nr_bytes);
	DUCKDB_API int64_t Write(Context &context, void *buffer, idx_t nr_bytes);
	// Read at [nr_bytes] bytes into [buffer].
	// File offset will not be changed.
	DUCKDB_API void Read(void *buffer, idx_t nr_bytes, idx_t location);
	DUCKDB_API void Read(Context &context, void *buffer, idx_t nr_bytes, idx_t location);
	DUCKDB_API void ReadInPlace(Context &context, idx_t nr_bytes, idx_t location);
	DUCKDB_API void Write(void *buffer, idx_t nr_bytes, idx_t location);
	DUCKDB_API void Write(Context &context, void *buffer, idx_t nr_bytes, idx_t location);
	DUCKDB_API void Seek(idx_t location);
	DUCKDB_API void Reset();
	DUCKDB_API idx_t SeekPosition();
	DUCKDB_API void Sync();
	//! Starts writing back [location, location + nr_bytes), already written, so a later Sync waits less
	DUCKDB_API void HintWriteback(idx_t location, idx_t nr_bytes);
	DUCKDB_API void Truncate(int64_t new_size);
	//! Abandon an incomplete write without publishing any buffered or staged data.
	DUCKDB_API void AbortWrite();
	DUCKDB_API string ReadLine();
	DUCKDB_API string ReadLine(Context &context);
	DUCKDB_API bool Trim(idx_t offset_bytes, idx_t length_bytes);
	DUCKDB_API virtual idx_t GetProgress();
	DUCKDB_API virtual FileCompressionType GetFileCompressionType();

	DUCKDB_API virtual bool CanSeek();
	DUCKDB_API FileWriteMode GetWriteMode();
	DUCKDB_API bool WritesMayBlock();
	DUCKDB_API virtual bool IsPipe(Context &context);
	DUCKDB_API bool OnDiskFile();
	//! Try to obtain a network throughput estimate (Local files return false).
	DUCKDB_API bool TryGetNetworkThroughput(NetworkThroughputEstimate &result);
	DUCKDB_API idx_t GetFileSize();
	DUCKDB_API FileType GetType();
	DUCKDB_API FileMetadata Stats();

	DUCKDB_API void TryAddLogger(Context &context);

	//! Closes the file handle.
	DUCKDB_API virtual void Close() = 0;

	string GetPath() const {
		return path;
	}

	FileOpenFlags GetFlags() const {
		return flags;
	}

	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<const TARGET &>(*this);
	}

public:
	BaseFileSystem &file_system;
	string path;
	FileOpenFlags flags;

	shared_ptr<Logger> logger;
	//! Whether reads/writes through this handle are counted in the query's I/O metrics. Set to false for
	//! wrapper handles (e.g. compressed files) that delegate the real on-disk I/O to a child handle, so that
	//! the bytes are attributed to the child handle (the actual disk I/O) and not double-counted.
	bool track_io = true;
};

class BaseFileSystem {
public:
	DUCKDB_API virtual ~BaseFileSystem();

	DUCKDB_API virtual unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags);
	DUCKDB_API unique_ptr<FileHandle> OpenFile(Context &context, const OpenFileInfo &path, const FileOpenFlags &flags);

	//! Open a memory-mapped view of [path]. Throws if not supported by this filesystem.
	DUCKDB_API virtual unique_ptr<MemoryMappedFile> MemoryMapFile(Context &context, const OpenFileInfo &path,
	                                                              FileOpenFlags flags, const MMapOptions &options);
	//! [path] as a file of cache blocks, which a reader pins, when this filesystem reads the file through the
	//! external file cache; null for a file it reads any other way, such as by mapping it
	DUCKDB_API virtual shared_ptr<InputFile> OpenBlockFile(Context &context, const string &path);
	//! A writer of a new file at [path], replacing any file there, that fills the file in place. A filesystem that
	//! reads [path] through the external file cache keeps the blocks written there for the file's readers
	DUCKDB_API virtual unique_ptr<FileWriter> OpenFileWriter(Context &context, const string &path);
	//! Copies each closed file at [paths] this filesystem keeps in cache blocks into one buffer-managed allocation,
	//! which spills only while nothing maps it; readers that pinned its blocks keep them until they close. Either all
	//! of these files are copied or, when one fails, none. Any other file stays as it is
	DUCKDB_API virtual void Compact(Context &context, const vector<string> &paths);

	//! Read exactly nr_bytes from the specified location in the file. Fails if nr_bytes could not be read. This is
	//! equivalent to calling SetFilePointer(location) followed by calling Read().
	DUCKDB_API virtual void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location);
	DUCKDB_API virtual void ReadInPlace(FileHandle &handle, idx_t nr_bytes, idx_t location);
	//! Reads the consecutive bytes at [location] into [targets] in order, as one read, skipping the bytes of a target
	//! without data. Fails if they could not all be read.
	DUCKDB_API virtual void ReadScattered(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location);
	//! ReadScattered that tells [progress] of each target as it fills, when the file system reads the bytes in order
	//! from a response it has checked; one that cannot tells nothing
	DUCKDB_API virtual void ReadStreamed(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location,
	                                     FileReadProgress &progress);
	//! Write exactly nr_bytes to the specified location in the file. Fails if nr_bytes could not be written. This is
	//! equivalent to calling SetFilePointer(location) followed by calling Write().
	DUCKDB_API virtual void Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location);
	DUCKDB_API virtual void WriteHeld(FileHandle &handle, data_ptr_t buffer, idx_t nr_bytes, idx_t location,
	                                  uint32_t crc32c, unique_ptr<FileWriteHold> hold);
	//! Read nr_bytes from the specified file into the buffer, moving the file pointer forward by nr_bytes. Returns the
	//! amount of bytes read.
	DUCKDB_API virtual int64_t Read(FileHandle &handle, void *buffer, int64_t nr_bytes);
	//! Write nr_bytes from the buffer into the file, moving the file pointer forward by nr_bytes.
	DUCKDB_API virtual int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes);
	//! Excise a range of the file. The OS can drop pages from the page-cache, and the file-system is free to deallocate
	//! this range (sparse file support). Reads to the range will succeed but will return undefined data.
	DUCKDB_API virtual bool Trim(FileHandle &handle, idx_t offset_bytes, idx_t length_bytes);

	//! Returns the file size of a file handle, returns -1 on error
	DUCKDB_API virtual int64_t GetFileSize(FileHandle &handle);
	//! Returns the file last modified time of a file handle, returns timespec with zero on all attributes on error
	DUCKDB_API virtual timestamp_t GetLastModifiedTime(FileHandle &handle);
	//! Returns a tag that uniquely identifies the version of the file,
	//! used for checking cache invalidation for CachingFileSystem httpfs files
	DUCKDB_API virtual string GetVersionTag(FileHandle &handle);
	//! Returns the current cache freshness deadline, if provided by the file system
	DUCKDB_API virtual optional<timestamp_t> GetCacheValidUntil(FileHandle &handle);
	//! Returns the file type of the attached handle
	DUCKDB_API virtual FileType GetFileType(FileHandle &handle);
	//! Returns the file stats of the attached handle.
	DUCKDB_API virtual FileMetadata Stats(FileHandle &handle);
	//! Returns the stats of a file, or nullopt if the file does not exist.
	DUCKDB_API virtual optional<FileMetadata> GetStatsIfExists(Context &context, const OpenFileInfo &file);
	//! Truncate a file to a maximum size of new_size, new_size should be smaller than or equal to the current size of
	//! the file
	DUCKDB_API virtual void Truncate(FileHandle &handle, int64_t new_size);

	//! Check if a directory exists
	DUCKDB_API virtual FileExistence TryDirectoryExists(Context &context, const string &directory,
	                                                    optional_ptr<ErrorData> error = nullptr);
	DUCKDB_API bool DirectoryExists(Context &context, const string &directory);
	//! Create a directory if it does not exist
	DUCKDB_API virtual void CreateDirectory(Context &context, const string &directory);
	//! Create one directory or a directory tree. Returns whether this call is known to have created the target.
	DUCKDB_API virtual bool CreateDirectoryExtended(Context &context, const string &directory,
	                                                const CreateDirectoryOptions &options);
	//! Helper function that uses DirectoryExists and CreateDirectory to ensure all directories in path are created
	DUCKDB_API virtual void CreateDirectoriesRecursive(Context &context, const string &path);
	//! Recursively remove a directory and all files in it
	DUCKDB_API virtual void RemoveDirectory(Context &context, const string &directory);
	//! Remove an empty directory or a directory tree. Returns whether the target was removed.
	DUCKDB_API virtual bool RemoveDirectoryExtended(Context &context, const string &directory,
	                                                const RemoveDirectoryOptions &options);

	//! List files in a directory, invoking the callback method for each one with (filename, is_dir)
	DUCKDB_API virtual bool ListFiles(Context &context, const string &directory,
	                                  const std::function<void(const string &, bool)> &callback);
	DUCKDB_API bool ListFiles(Context &context, const string &directory,
	                          const std::function<void(OpenFileInfo &info)> &callback,
	                          const ListFilesOptions &options = ListFilesOptions());

	//! Move a file from source path to the target, StorageManager relies on this being an atomic action for ACID
	//! properties. [target] may be a path of another file system; the default copies [source] there (CopyFile), then
	//! removes it. A move onto [source] itself is refused (RefuseSameFile)
	DUCKDB_API virtual void MoveFile(Context &context, const string &source, const string &target);
	//! Copies [source] to [target], which may be a path of another file system. The default reads [source] in chunks
	//! and writes [target] from start to end through the file system of [context] (FileSystem::OpenFileWriter), so the
	//! target takes the upload path of its own file system; a copy that fails aborts that write, leaving no part of it.
	//! A copy onto [source] itself is refused (RefuseSameFile)
	DUCKDB_API virtual void CopyFile(Context &context, const string &source, const string &target);
	//! Whether [path] and [other] name one file of this file system. The default compares them canonicalized
	//! (CanonicalizePath)
	DUCKDB_API virtual bool IsSameFile(Context &context, const string &path, const string &other);
	//! Check if a file exists
	DUCKDB_API virtual FileExistence TryFileExists(Context &context, const string &filename,
	                                               optional_ptr<ErrorData> error = nullptr);
	DUCKDB_API bool FileExists(Context &context, const string &filename);
	DUCKDB_API static FileExistence ClassifyExistenceFailure(const std::exception &ex, optional_ptr<ErrorData> error);
	//! Check if path is a pipe or character device
	DUCKDB_API virtual bool IsPipe(Context &context, const string &filename);
	//! Remove a file from disk
	DUCKDB_API virtual void RemoveFile(Context &context, const string &filename);
	//! Remove a file from disk if it exists - if it does not exist, return false
	DUCKDB_API virtual bool TryRemoveFile(Context &context, const string &filename);
	//! Remove multiple files from disk - does not error if any file does not exist. A file that cannot be removed
	//! does not keep the others: its failure is thrown once all were tried
	DUCKDB_API virtual void RemoveFiles(Context &context, const vector<string> &filenames);
	//! Sync a file handle to disk
	DUCKDB_API virtual void FileSync(FileHandle &handle);
	DUCKDB_API virtual FileSyncParallelism SyncParallelism(FileHandle &handle);
	//! Starts writing back [location, location + nr_bytes) of a file being written; does nothing by default
	DUCKDB_API virtual void HintWriteback(FileHandle &handle, idx_t location, idx_t nr_bytes);
	//! Makes the names of the files created, moved or removed in [directory] durable; a filesystem without
	//! directory entries has nothing to sync
	DUCKDB_API virtual void SyncDirectory(Context &context, const string &directory);
	//! Makes the bytes of the closed files at [paths] durable. A local file system starts writing all of them back
	//! before it waits for any, so their blocks are allocated in one journal transaction
	DUCKDB_API virtual void SyncFiles(Context &context, const vector<string> &paths);
	//! Abandon an incomplete write represented by this file handle.
	DUCKDB_API virtual void AbortFileWrite(FileHandle &handle);
	//! Gets the users home directory
	DUCKDB_API virtual string GetHomeDirectory();
	//! Expands a given path, including e.g. expanding the home directory of the user
	DUCKDB_API virtual string ExpandPath(const string &path);
	//! Path separator for path
	DUCKDB_API virtual string PathSeparator(const string &path);
	//! Checks if path is is an absolute path
	DUCKDB_API virtual bool IsPathAbsolute(const string &path);
	//! Join two paths together. A name joined onto a path that is normalized already is not parsed
	DUCKDB_API static string JoinPath(std::string_view a, std::string_view path);
	// Join N paths together
	template <typename... ARGS>
	static string JoinPath(std::string_view a, std::string_view b, ARGS... args) {
		return JoinPath(JoinPath(a, b), args...);
	}
	//! Convert separators in a path to the local separators (e.g. convert "/" into \\ on windows)
	DUCKDB_API string ConvertSeparators(const string &path);
	//! Extract the base name of a file (e.g. if the input is lib/example.dll the base name is 'example')
	DUCKDB_API string ExtractBaseName(const string &path);
	//! Extract the extension of a file (e.g. if the input is lib/example.dll the extension is 'dll')
	DUCKDB_API string ExtractExtension(const string &path);
	//! Extract the name of a file (e.g if the input is lib/example.dll the name is 'example.dll')
	DUCKDB_API string ExtractName(const string &path);

	//! Runs a glob on the file system, returning a list of matching files
	DUCKDB_API virtual vector<OpenFileInfo> Glob(Context &context, const string &path);
	DUCKDB_API unique_ptr<MultiFileList> Glob(Context &context, const string &path, const FileGlobInput &input);

	//! Whether or not a sub-system can handle a specific file path
	DUCKDB_API virtual bool CanHandleFile(const string &fpath);

	//! Set the file pointer of a file handle to a specified location. Reads and writes will happen from this location
	DUCKDB_API virtual void Seek(FileHandle &handle, idx_t location);
	//! Reset a file to the beginning (equivalent to Seek(handle, 0) for simple files)
	DUCKDB_API virtual void Reset(FileHandle &handle);
	DUCKDB_API virtual idx_t SeekPosition(FileHandle &handle);

	//! If FS was manually set by the user
	DUCKDB_API virtual bool IsManuallySet();
	//! Return the write ordering contract for this handle.
	DUCKDB_API virtual FileWriteMode GetWriteMode(FileHandle &handle);
	DUCKDB_API virtual bool WritesMayBlock(FileHandle &handle);
	//! Whether or not we can seek into the file
	DUCKDB_API virtual bool CanSeek();
	//! Whether or not the FS handles plain files on disk. This is relevant for certain optimizations, as random reads
	//! in a file on-disk are much cheaper than e.g. random reads in a file over the network
	DUCKDB_API virtual bool OnDiskFile(FileHandle &handle);
	//! Try to obtain a measured network throughput estimate. Default: not supported (returns false).
	//! Used for file systems
	DUCKDB_API virtual bool TryGetNetworkThroughput(FileHandle &handle, NetworkThroughputEstimate &result);

	DUCKDB_API virtual unique_ptr<FileHandle> OpenCompressedFile(Context &context, unique_ptr<FileHandle> handle,
	                                                             bool write);

	//! Whether this is a LocalFileSystem instance.
	DUCKDB_API virtual bool IsLocalFileSystem() const;

	//! Return the name of the filesystem. Used for forming diagnosis messages.
	DUCKDB_API virtual std::string GetName() const = 0;

	//! Canonicalize a path
	DUCKDB_API virtual string CanonicalizePath(Context &context, const string &path);
	//! Canonicalizes a path without consulting the file system: removes "." and ".." segments
	DUCKDB_API string GenericCanonicalizePath(const string &path);

protected:
	DUCKDB_API virtual unique_ptr<FileHandle> OpenFileExtended(Context &context, const OpenFileInfo &path,
	                                                           FileOpenFlags flags);
	DUCKDB_API virtual bool SupportsOpenFileExtended() const;

	DUCKDB_API virtual bool ListFilesExtended(Context &context, const string &directory,
	                                          const std::function<void(OpenFileInfo &info)> &callback,
	                                          const ListFilesOptions &options);
	DUCKDB_API virtual bool SupportsListFilesExtended() const;
	DUCKDB_API bool WalkFiles(Context &context, const string &directory,
	                          const std::function<void(OpenFileInfo &info)> &callback, const ListFilesOptions &options);

	DUCKDB_API virtual unique_ptr<MultiFileList> GlobFilesExtended(Context &context, const string &path,
	                                                               const FileGlobInput &input);
	DUCKDB_API virtual bool SupportsGlobExtended() const;

	//! Throws before anything is opened when [target] is [source] itself (IsSameFile): copying a file onto itself
	//! would truncate or replace it before it is read, and the move would then remove it
	DUCKDB_API void RefuseSameFile(Context &context, const string &source, const string &target);
	DUCKDB_API void CopyFileThrough(Context &context, const string &source, const string &target,
	                                optional_ptr<BaseFileSystem> target_file_system);

public:
	template <class TARGET>
	TARGET &Cast() {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<TARGET &>(*this);
	}

	template <class TARGET>
	const TARGET &Cast() const {
		DynamicCastCheck<TARGET>(this);
		return reinterpret_cast<const TARGET &>(*this);
	}
};

} // namespace duckdb
