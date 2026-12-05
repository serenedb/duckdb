#include "duckdb/common/compressed_file_system.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/path.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/common/memory_mapped_file.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system_wrapper.hpp"
#include "duckdb/storage/external_file_cache/external_file_cache.hpp"

#include <absl/cleanup/cleanup.h>

namespace duckdb {

static constexpr RoleCapability READS_OR_WRITES = RoleCapability::ReadServerFiles | RoleCapability::WriteServerFiles;

static RoleCapability SufficientToOpen(const FileOpenFlags &flags) {
	return flags.OpenForWriting() ? RoleCapability::WriteServerFiles : RoleCapability::ReadServerFiles;
}

void FileSystem::RegisterCompressionFilesystem(unique_ptr<CompressedFileSystem> fs) {
	GetFileSystem().RegisterCompressionFilesystem(std::move(fs));
}

optional_ptr<CompressedFileSystem> FileSystem::GetCompressedFileSystem(const FileCompressionType &compression,
                                                                       const string &path, bool for_writing) {
	if (GetFixedFileSystem()) {
		return nullptr;
	}
	return GetFileSystem().GetCompressedFileSystem(compression, path, for_writing);
}

unique_ptr<FileHandle> FileSystem::OpenFile(const string &path, const FileOpenFlags &flags) {
	return OpenFile(OpenFileInfo(path), flags);
}

unique_ptr<FileHandle> FileSystem::OpenFile(const OpenFileInfo &file, const FileOpenFlags &flags_p) {
	VerifyCanAccessFile(file.path, SufficientToOpen(flags_p));
	if (IsDuckDBExtensionName(file.path)) {
		VerifyCanAccessExtension(file.path, flags_p);
	}
	auto flags = flags_p;
	if (SharesCreatedFiles() && !flags.CreatePrivateFile()) {
		flags |= FileFlags::FILE_FLAGS_SHARED;
	}
	if (flags.OpenForWriting()) {
		FileChanged(file.path);
	}
	auto fixed_fs = GetFixedFileSystem();
	if (fixed_fs) {
		return fixed_fs->OpenFile(GetContext(), file, flags);
	}
	if (flags.GetCachingMode() != CachingMode::NO_CACHING) {
		flags.SetCachingMode(file.GetCachingMode(flags.GetCachingMode()));
	}
	if (flags.GetCachingMode() == CachingMode::NO_CACHING) {
		return GetFileSystem().OpenFile(GetContext(), file, flags);
	}
	return OpenCachedFile(file, flags);
}

unique_ptr<FileHandle> FileSystem::OpenCachedFile(const OpenFileInfo &file, const FileOpenFlags &flags) {
	// the cache holds the file as stored, the file system applies the compression on top of it
	auto raw_flags = flags;
	raw_flags.SetCompression(FileCompressionType::UNCOMPRESSED);
	raw_flags.SetCachingMode(CachingMode::NO_CACHING);

	auto &context = GetContext();
	auto caching_file_system =
	    make_shared_ptr<CachingFileSystemWrapper>(*this, context.GetDatabase(), flags.GetCachingMode());
	auto handle = caching_file_system->OpenFile(context, file, raw_flags);
	if (!handle) {
		return nullptr;
	}
	return GetFileSystem().WrapOpenedFile(GetContext(), std::move(handle), file, flags);
}

unique_ptr<MemoryMappedFile> FileSystem::MemoryMapFile(const OpenFileInfo &path, const FileOpenFlags &flags,
                                                       const MMapOptions &options) {
	VerifyCanAccessFile(path.path, SufficientToOpen(flags));
	if (IsDuckDBExtensionName(path.path)) {
		VerifyCanAccessExtension(path.path, flags);
	}
	return FindFileSystem(path.path).MemoryMapFile(GetContext(), path, flags, options);
}

shared_ptr<InputFile> FileSystem::OpenBlockFile(const string &path) {
	VerifyCanAccessFile(path, RoleCapability::ReadServerFiles);
	return FindFileSystem(path).OpenBlockFile(GetContext(), path);
}

shared_ptr<InputFile> FileSystem::OpenInputFile(const string &path, MappedFileAccess access) {
	if (auto blocks = OpenBlockFile(path)) {
		return blocks;
	}
	auto mapping = MemoryMapFile(OpenFileInfo(path), FileFlags::FILE_FLAGS_READ, MMapOptions());
	if (access != MappedFileAccess::NORMAL) {
		mapping->Advise(access);
	}
	return make_shared_ptr<InputFile>(std::move(mapping));
}

unique_ptr<FileWriter> FileSystem::OpenFileWriter(const string &path) {
	VerifyCanAccessFile(path, RoleCapability::WriteServerFiles);
	if (IsDuckDBExtensionName(path)) {
		VerifyCanAccessExtension(path, FileFlags::FILE_FLAGS_WRITE);
	}
	FileChanged(path);
	return FindFileSystem(path).OpenFileWriter(GetContext(), path);
}

void FileSystem::Compact(const vector<string> &paths) {
	D_ASSERT(!paths.empty());
	for (auto &path : paths) {
		VerifyCanAccessFile(path, RoleCapability::WriteServerFiles);
	}
	FindFileSystem(paths[0]).Compact(GetContext(), paths);
}

FileExistence FileSystem::TryDirectoryExists(const string &directory, optional_ptr<ErrorData> error) {
	try {
		VerifyCanAccessDirectory(directory, READS_OR_WRITES);
		return FindFileSystem(directory).TryDirectoryExists(GetContext(), directory, error);
	} catch (std::exception &ex) {
		return BaseFileSystem::ClassifyExistenceFailure(ex, error);
	}
}

bool FileSystem::DirectoryExists(const string &directory) {
	VerifyCanAccessDirectory(directory, READS_OR_WRITES);
	return FindFileSystem(directory).DirectoryExists(GetContext(), directory);
}

void FileSystem::CreateDirectory(const string &directory) {
	CreateDirectoryExtended(directory, {CreateDirectoryMode::SINGLE});
}

bool FileSystem::CreateDirectoryExtended(const string &directory, const CreateDirectoryOptions &options_p) {
	auto options = options_p;
	if (SharesCreatedFiles()) {
		options.shared = true;
	}
	if (options.mode != CreateDirectoryMode::RECURSIVE) {
		VerifyCanAccessDirectory(directory, RoleCapability::WriteServerFiles);
		return FindFileSystem(directory).CreateDirectoryExtended(GetContext(), directory, options);
	}
	// access is checked for every ancestor: walk up to the first existing directory, then create downwards
	auto parsed = Path::FromString(directory);
	vector<string> directories;
	while (!parsed.GetPathSegments().empty() && !DirectoryExists(parsed.ToString())) {
		directories.push_back(parsed.ToString());
		parsed = parsed.Parent();
	}
	if (parsed.GetPathSegments().empty() && !DirectoryExists(parsed.ToString())) {
		directories.push_back(parsed.ToString());
	}
	bool target_created = false;
	for (auto riter = directories.rbegin(); riter != directories.rend(); ++riter) {
		auto created = CreateDirectoryExtended(*riter, {CreateDirectoryMode::SINGLE, options.sync, options.shared});
		if (*riter == directories.front()) {
			target_created = created;
		}
	}
	return target_created;
}

void FileSystem::CreateDirectoriesRecursive(const string &path) {
	CreateDirectoryExtended(path, {CreateDirectoryMode::RECURSIVE});
}

void FileSystem::RemoveDirectory(const string &directory) {
	RemoveDirectoryExtended(directory, {RemoveDirectoryMode::RECURSIVE});
}

bool FileSystem::RemoveDirectoryExtended(const string &directory, const RemoveDirectoryOptions &options) {
	VerifyCanAccessDirectory(directory, RoleCapability::WriteServerFiles);
	const auto removed = FindFileSystem(directory).RemoveDirectoryExtended(GetContext(), directory, options);
	DirectoryRemoved(directory);
	return removed;
}

void FileSystem::MoveFile(const string &source, const string &target) {
	VerifyCanAccessFile(source, RoleCapability::WriteServerFiles);
	VerifyCanAccessFile(target, RoleCapability::WriteServerFiles);
	if (IsDuckDBExtensionName(target) && !IsDuckDBExtensionName(source)) {
		throw PermissionException(
		    "File '%s' cannot be moved to '%s', files ending with '.duckdb_extension' are reserved for DuckDB "
		    "extensions, and these can only be installed through the INSTALL command, or moved if both are "
		    "extensions'",
		    source, target);
	}
	FindFileSystem(source).MoveFile(GetContext(), source, target);
	FileChanged(source);
	FileChanged(target);
}

void FileSystem::CopyFile(const string &source, const string &target) {
	VerifyCanAccessFile(source, RoleCapability::ReadServerFiles);
	VerifyCanAccessFile(target, RoleCapability::WriteServerFiles);
	if (IsDuckDBExtensionName(target)) {
		VerifyCanAccessExtension(target, FileFlags::FILE_FLAGS_WRITE);
	}
	FindFileSystem(source).CopyFile(GetContext(), source, target);
	FileChanged(target);
}

FileExistence FileSystem::TryFileExists(const string &filename, optional_ptr<ErrorData> error) {
	try {
		VerifyCanAccessFile(filename, READS_OR_WRITES);
		return FindFileSystem(filename).TryFileExists(GetContext(), filename, error);
	} catch (std::exception &ex) {
		return BaseFileSystem::ClassifyExistenceFailure(ex, error);
	}
}

bool FileSystem::FileExists(const string &filename) {
	VerifyCanAccessFile(filename, READS_OR_WRITES);
	return FindFileSystem(filename).FileExists(GetContext(), filename);
}

optional<FileMetadata> FileSystem::GetStatsIfExists(const OpenFileInfo &file) {
	VerifyCanAccessFile(file.path, READS_OR_WRITES);
	return FindFileSystem(file.path).GetStatsIfExists(GetContext(), file);
}

bool FileSystem::IsPipe(const string &filename) {
	return FindFileSystem(filename).IsPipe(GetContext(), filename);
}

void FileSystem::RemoveFile(const string &filename) {
	VerifyCanAccessFile(filename, RoleCapability::WriteServerFiles);
	FindFileSystem(filename).RemoveFile(GetContext(), filename);
	FileChanged(filename);
}

bool FileSystem::TryRemoveFile(const string &filename) {
	VerifyCanAccessFile(filename, RoleCapability::WriteServerFiles);
	if (!FindFileSystem(filename).TryRemoveFile(GetContext(), filename)) {
		return false;
	}
	FileChanged(filename);
	return true;
}

void FileSystem::RemoveFiles(const vector<string> &filenames) {
	auto files_by_fs = FilesByFileSystem(filenames);
	// a removal that fails part way has removed some of the files: they changed either way
	absl::Cleanup changed = [&] {
		for (const auto &filename : filenames) {
			FileChanged(filename);
		}
	};
	for (auto &entry : files_by_fs) {
		entry.first.get().RemoveFiles(GetContext(), entry.second);
	}
}

void FileSystem::SyncDirectory(const string &directory) {
	VerifyCanAccessDirectory(directory, RoleCapability::WriteServerFiles);
	FindFileSystem(directory).SyncDirectory(GetContext(), directory);
}

void FileSystem::SyncFiles(const vector<string> &paths) {
	for (auto &entry : FilesByFileSystem(paths)) {
		entry.first.get().SyncFiles(GetContext(), entry.second);
	}
}

bool FileSystem::ListFiles(const string &directory, const std::function<void(const string &, bool)> &callback) {
	VerifyCanAccessDirectory(directory, RoleCapability::ReadServerFiles);
	return FindFileSystem(directory).ListFiles(GetContext(), directory, callback);
}

bool FileSystem::ListFiles(const string &directory, const std::function<void(OpenFileInfo &info)> &callback,
                           const ListFilesOptions &options) {
	VerifyCanAccessDirectory(directory, RoleCapability::ReadServerFiles);
	return FindFileSystem(directory).ListFiles(GetContext(), directory, callback, options);
}

vector<OpenFileInfo> FileSystem::Glob(const string &path) {
	VerifyCanAccessFile(path, RoleCapability::ReadServerFiles);
	return FindFileSystem(path).Glob(GetContext(), path);
}

unique_ptr<MultiFileList> FileSystem::Glob(const string &path, const FileGlobInput &input) {
	VerifyCanAccessFile(path, RoleCapability::ReadServerFiles);
	return FindFileSystem(path).Glob(GetContext(), path, input);
}

unique_ptr<MultiFileList> FileSystem::GlobFileList(const string &pattern, const FileGlobInput &input) {
	auto result = Glob(pattern, input);
	if (result->IsEmpty()) {
		if (input.behavior == FileGlobOptions::FALLBACK_GLOB && !FileSystem::HasGlob(pattern)) {
			// if we have no glob in the pattern and we have an extension, we try to glob
			if (input.extension.empty()) {
				throw InternalException("FALLBACK_GLOB requires an extension to be specified");
			}
			string new_pattern = JoinPath(JoinPath(pattern, "**"), "*." + input.extension);
			result = GlobFileList(new_pattern, FileGlobOptions::ALLOW_EMPTY);
			if (!result->IsEmpty()) {
				// we found files by globbing the target as if it was a directory - return them
				return result;
			}
		}
		if (!input.AllowsEmpty()) {
			throw IOException("No files found that match the pattern \"%s\"", pattern);
		}
	}
	return result;
}

vector<OpenFileInfo> FileSystem::GlobFiles(const string &pattern, const FileGlobInput &input) {
	return GlobFileList(pattern, input)->GetAllFiles();
}

string FileSystem::CanonicalizePath(const string &path) {
	// canonicalizing does not need the file system extension of the path, so it is not autoloaded
	return PathFileSystem(path).CanonicalizePath(GetContext(), path);
}

string FileSystem::GetHomeDirectory() {
	return FileSystem::GetHomeDirectory(GetContext());
}

string FileSystem::ExpandPath(const string &path) {
	return FileSystem::ExpandPath(GetContext(), path);
}

BaseFileSystem &FileSystem::FindFileSystem(const string &path) {
	auto fixed_fs = GetFixedFileSystem();
	if (fixed_fs) {
		return *fixed_fs;
	}
	return GetFileSystem().FindFileSystem(GetContext(), path);
}

BaseFileSystem &FileSystem::PathFileSystem(const string &path) const {
	auto fixed_fs = GetFixedFileSystem();
	if (fixed_fs) {
		return *fixed_fs;
	}
	return GetFileSystem().FindFileSystem(path);
}

reference_map_t<BaseFileSystem, vector<string>> FileSystem::FilesByFileSystem(const vector<string> &paths) {
	reference_map_t<BaseFileSystem, vector<string>> files_by_fs;
	for (const auto &path : paths) {
		VerifyCanAccessFile(path, RoleCapability::WriteServerFiles);
		files_by_fs[FindFileSystem(path)].push_back(path);
	}
	return files_by_fs;
}

void FileSystem::VerifyCanAccessFileInternal(const string &path, FileType type, RoleCapability sufficient) {
	if (!ChecksAccess()) {
		return;
	}
	auto &context = GetContext();
	if (auto client = context.TryGetClientContext()) {
		client->CheckFileAccess(path, sufficient);
	}
	auto &config = context.GetDatabase().config;
	if (!config.CanAccessFile(context, path, type)) {
		throw PermissionException("Cannot access %s \"%s\" - file system operations are disabled by configuration",
		                          type == FileType::FILE_TYPE_DIR ? "directory" : "file", path);
	}
}

void FileSystem::VerifyCanAccessFile(const string &path, RoleCapability sufficient) {
	VerifyCanAccessFileInternal(path, FileType::FILE_TYPE_REGULAR, sufficient);
}

void FileSystem::VerifyCanAccessDirectory(const string &path, RoleCapability sufficient) {
	VerifyCanAccessFileInternal(path, FileType::FILE_TYPE_DIR, sufficient);
}

} // namespace duckdb
