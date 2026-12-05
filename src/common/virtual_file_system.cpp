#include "duckdb/main/context.hpp"
#include "duckdb/common/virtual_file_system.hpp"

#include "duckdb/common/compressed_file_system.hpp"
#include "duckdb/common/memory_mapped_file.hpp"
#include "duckdb/common/gzip_file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/pipe_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension_helper.hpp"

#include <algorithm>

namespace duckdb {

VirtualFileSystem::VirtualFileSystem() : VirtualFileSystem(make_uniq<LocalFileSystem>()) {
}

VirtualFileSystem::VirtualFileSystem(unique_ptr<BaseFileSystem> &&inner) {
	default_file_system.name = inner->GetName();
	default_file_system.file_system = inner.get();
	default_file_system.owner = std::move(inner);
	VirtualFileSystem::RegisterCompressionFilesystem(make_uniq<GZipFileSystem>());
}

VirtualFileSystem::~VirtualFileSystem() {
}

BaseFileSystem &VirtualFileSystem::GetDefaultFileSystem() {
	return *default_file_system.file_system.load();
}

//! The part of a path whose extension names its compression: a URL's path without its host, query or fragment, or a
//! local path up to a '?' (as IsFileCompressed treats it), except in a Windows long path prefix
static string CompressionSuffixPath(const string &lower_path) {
	auto scheme_end = lower_path.find("://");
	if (scheme_end == string::npos) {
		return StringUtil::StartsWith(lower_path, "\\\\?\\") ? lower_path : lower_path.substr(0, lower_path.find('?'));
	}
	// the host ends at the first '/', '?' or '#'; only a '/' starts a path
	auto path_start = lower_path.find_first_of("/?#", scheme_end + 3);
	if (path_start == string::npos || lower_path[path_start] != '/') {
		return string();
	}
	auto path_end = lower_path.find_first_of("?#", path_start);
	return lower_path.substr(path_start, path_end == string::npos ? string::npos : path_end - path_start);
}

//! The compression a file extension indicates, whether or not a filesystem for it is registered
static FileCompressionType CompressionFromExtension(const string &lower_path) {
	static const pair<const char *, const char *> compression_extensions[] = {
	    {".zst", "zstd"},  {".bz2", "bzip2"}, {".xz", "xz"},  {".lz4", "lz4"},
	    {".br", "brotli"}, {".lzma", "lzma"}, {".zip", "zip"}};
	auto path = CompressionSuffixPath(lower_path);
	for (auto &entry : compression_extensions) {
		if (StringUtil::EndsWith(path, entry.first)) {
			return FileCompressionType(entry.second);
		}
	}
	return FileCompressionType::UNCOMPRESSED;
}

static NotImplementedException UnsupportedCompression(const string &compression, const string &hint) {
	return NotImplementedException(
	    "Attempting to open a compressed file, but the compression type is not supported (compression type \"%s\")%s",
	    compression, hint);
}

optional_ptr<CompressedFileSystem> VirtualFileSystem::FindRegisteredCompression(const string &compression) {
	const idx_t count = compression_system_count;
	for (idx_t i = 0; i < count; i++) {
		auto &compression_system = compression_systems[i];
		auto file_system = compression_system.file_system.load();
		if (file_system && compression_system.compression == compression) {
			return file_system;
		}
	}
	return nullptr;
}

optional_ptr<CompressedFileSystem> VirtualFileSystem::GetCompressedFileSystem(const FileCompressionType &compression,
                                                                              const string &filepath,
                                                                              bool for_writing) {
	auto resolved = compression;
	// For auto-detection, check whether any registered compression filesystem can handle this file.
	if (resolved.IsAutoDetect()) {
		auto lower_path = StringUtil::Lower(filepath);
		if (StringUtil::EndsWith(lower_path, ".tmp")) {
			// strip .tmp
			lower_path = lower_path.substr(0, lower_path.length() - 4);
		}
		const idx_t count = compression_system_count;
		for (idx_t i = 0; i < count; i++) {
			auto file_system = compression_systems[i].file_system.load();
			if (file_system && file_system->CanHandleFile(lower_path)) {
				return file_system;
			}
		}
		resolved = CompressionFromExtension(lower_path);
		// a file written under such a name is written as is (e.g. a blob that is already compressed), except zstd,
		// which has always required its filesystem
		if (for_writing && resolved != FileCompressionType::ZSTD) {
			return nullptr;
		}
		if (resolved.IsUncompressed()) {
			// no applicable compression filesystem was found - consider the file uncompressed
			return nullptr;
		}
		// the file looks compressed but its compression is not registered - fall through to raise an error below
	}
	if (resolved.IsUncompressed()) {
		return nullptr;
	}

	// An explicit compression type was requested - look it up in the registry.
	auto file_system = FindRegisteredCompression(resolved.ToString());
	if (file_system) {
		return file_system;
	}
	// zstd support is provided by the parquet extension - hint at loading it
	string hint;
	if (resolved == FileCompressionType::ZSTD) {
		hint = "\nConsider explicitly \"INSTALL parquet; LOAD parquet;\" to support this compression scheme";
	}
	if (compression.IsAutoDetect()) {
		hint +=
		    StringUtil::Format("\nThe compression was detected from the name of \"%s\"; set compression = 'none' to "
		                       "treat it as uncompressed",
		                       filepath);
	}
	throw UnsupportedCompression(resolved.ToString(), hint);
}

FileCompressionType VirtualFileSystem::ParseCompression(const string &compression) {
	if (FileCompressionType::IsBuiltIn(compression)) {
		return FileCompressionType(compression);
	}
	// an unsupported name is not interned, as interned names are never freed
	auto lower_compression = StringUtil::Lower(compression);
	if (!FindRegisteredCompression(lower_compression)) {
		throw UnsupportedCompression(lower_compression, string());
	}
	return FileCompressionType(lower_compression);
}

unique_ptr<FileHandle> VirtualFileSystem::OpenFile(Context &context, const OpenFileInfo &file, FileOpenFlags flags) {
	const FileCompressionType compression = flags.Compression();
	// open the base file handle in UNCOMPRESSED mode
	flags.SetCompression(FileCompressionType::UNCOMPRESSED);

	auto &internal_filesystem = FindFileSystem(file.path, context.GetDatabase());
	auto file_handle = internal_filesystem.OpenFile(context, file, flags);
	if (!file_handle) {
		return nullptr;
	}
	flags.SetCompression(compression);
	return WrapOpenedFile(context, std::move(file_handle), file, flags);
}

unique_ptr<FileHandle> VirtualFileSystem::WrapOpenedFile(Context &context, unique_ptr<FileHandle> file_handle,
                                                         const OpenFileInfo &file, const FileOpenFlags &flags) {
	const auto &compression = flags.Compression();
	try {
		// Evaluate and apply compression option then.
		// a handle shared between clients must not hold on to the context of the client that opened it
		auto &handle_context = flags.MultiClientAccess() ? context.GetDatabase().GetContext() : context;
		if (file_handle->GetType() == FileType::FILE_TYPE_FIFO) {
			file_handle = PipeFileSystem::OpenPipe(handle_context, std::move(file_handle));
		}
		auto compression_filesystem = GetCompressedFileSystem(compression, file.path, flags.OpenForWriting());
		if (compression_filesystem) {
			file_handle = compression_filesystem->OpenCompressedFile(handle_context, std::move(file_handle),
			                                                         flags.OpenForWriting());
		}
	} catch (...) {
		auto error = std::current_exception();
		if (flags.OpenForWriting() && file_handle) {
			try {
				file_handle->AbortWrite();
			} catch (...) { // NOLINT
			}
		}
		std::rethrow_exception(error);
	}
	return file_handle;
}

void VirtualFileSystem::RegisterSubSystem(unique_ptr<BaseFileSystem> fs) {
	annotated_lock_guard<annotated_mutex> guard(registry_lock);
	auto name = fs->GetName();
	if (FindRegistered(name)) {
		throw InvalidInputException("Filesystem with name %s has already been registered, cannot re-register!", name);
	}
	const idx_t count = sub_system_count;
	if (count == MAX_SUB_SYSTEMS) {
		throw InvalidInputException("Filesystem %s cannot be registered: at most %d filesystems can be registered",
		                            name, MAX_SUB_SYSTEMS);
	}
	auto &sub_system = sub_systems[count];
	sub_system.disabled = disabled_file_systems.contains(name);
	sub_system.name = std::move(name);
	sub_system.file_system = fs.get();
	sub_system.owner = std::move(fs);
	sub_system_count = count + 1;
}

void VirtualFileSystem::RegisterCompressionFilesystem(unique_ptr<CompressedFileSystem> fs) {
	annotated_lock_guard<annotated_mutex> guard(registry_lock);
	auto compression = fs->GetCompressionType().ToString();
	const idx_t count = compression_system_count;
	if (count == MAX_COMPRESSION_SYSTEMS) {
		throw InvalidInputException(
		    "Compression filesystem %s cannot be registered: at most %d compression filesystems can be registered",
		    compression, MAX_COMPRESSION_SYSTEMS);
	}
	auto &compression_system = compression_systems[count];
	compression_system.compression = compression;
	compression_system.file_system = fs.get();
	compression_system.owner = std::move(fs);
	compression_system_count = count + 1;
	for (idx_t i = 0; i < count; i++) {
		if (compression_systems[i].compression == compression) {
			compression_systems[i].file_system = nullptr;
		}
	}
}

optional_ptr<VirtualFileSystem::SubSystem> VirtualFileSystem::FindRegistered(const string &name) {
	const idx_t count = sub_system_count;
	for (idx_t i = 0; i < count; i++) {
		auto &sub_system = sub_systems[i];
		if (sub_system.file_system.load() && sub_system.name == name) {
			return sub_system;
		}
	}
	return nullptr;
}

optional_ptr<VirtualFileSystem::SubSystem> VirtualFileSystem::FindRemovable(const string &name) {
	if (disabled_file_systems.contains(name)) {
		return nullptr;
	}
	return FindRegistered(name);
}

void VirtualFileSystem::UnregisterSubSystem(const string &name) {
	annotated_lock_guard<annotated_mutex> guard(registry_lock);
	auto sub_system = FindRemovable(name);
	if (sub_system) {
		sub_system->file_system = nullptr;
	}
}

unique_ptr<BaseFileSystem> VirtualFileSystem::ExtractSubSystem(const string &name) {
	annotated_lock_guard<annotated_mutex> guard(registry_lock);
	auto sub_system = FindRemovable(name);
	if (!sub_system) {
		return nullptr;
	}
	sub_system->file_system = nullptr;
	return std::move(sub_system->owner);
}

void VirtualFileSystem::SetDisabledFileSystems(const vector<string> &names) {
	annotated_lock_guard<annotated_mutex> guard(registry_lock);
	unordered_set<string> new_disabled_file_systems;
	for (auto &name : names) {
		if (name.empty()) {
			continue;
		}
		if (!new_disabled_file_systems.insert(name).second) {
			throw InvalidInputException("Duplicate disabled file system \"%s\"", name);
		}
	}
	for (auto &disabled_fs : disabled_file_systems) {
		if (!new_disabled_file_systems.contains(disabled_fs)) {
			throw InvalidInputException("File system \"%s\" has been disabled previously, it cannot be re-enabled",
			                            disabled_fs);
		}
	}
	disabled_file_systems = std::move(new_disabled_file_systems);
	default_file_system.disabled = disabled_file_systems.contains(default_file_system.name);
	const idx_t count = sub_system_count;
	for (idx_t i = 0; i < count; i++) {
		auto &sub_system = sub_systems[i];
		sub_system.disabled = disabled_file_systems.contains(sub_system.name);
	}
	any_disabled = !disabled_file_systems.empty();
}

vector<string> VirtualFileSystem::GetDisabledFileSystems() {
	vector<string> names;
	{
		annotated_lock_guard<annotated_mutex> guard(registry_lock);
		names.assign(disabled_file_systems.begin(), disabled_file_systems.end());
	}
	std::sort(names.begin(), names.end());
	return names;
}

vector<string> VirtualFileSystem::ListSubSystems() {
	vector<string> names;
	const idx_t count = sub_system_count;
	for (idx_t i = 0; i < count; i++) {
		auto &sub_system = sub_systems[i];
		if (sub_system.file_system.load()) {
			names.push_back(sub_system.name);
		}
	}
	return names;
}

std::string VirtualFileSystem::GetName() const {
	return "VirtualFileSystem";
}

bool VirtualFileSystem::SubSystemIsDisabled(const string &name) {
	if (!any_disabled) {
		return false;
	}
	if (name == default_file_system.name) {
		return default_file_system.disabled;
	}
	auto sub_system = FindRegistered(name);
	if (sub_system) {
		return sub_system->disabled;
	}
	annotated_lock_guard<annotated_mutex> guard(registry_lock);
	return disabled_file_systems.contains(name);
}

bool VirtualFileSystem::IsDisabledForPath(const string &path) {
	if (!any_disabled) {
		return false;
	}
	return FindSubSystem(path).sub_system.get().disabled;
}

BaseFileSystem &VirtualFileSystem::FindFileSystem(const string &path) {
	return FindFileSystem(path, nullptr);
}

BaseFileSystem &VirtualFileSystem::FindFileSystem(Context &context, const string &path) {
	return FindFileSystem(path, context.GetDatabase());
}

BaseFileSystem &VirtualFileSystem::FindFileSystem(const string &path, optional_ptr<DatabaseInstance> autoload_db) {
	auto match = FindSubSystem(path);
	if (autoload_db && RefersToSameObject(match.sub_system.get(), default_file_system)) {
		ExtensionHelper::AutoLoadExtensionForPath(*autoload_db, path);
		match = FindSubSystem(path);
	}
	auto &fs = match.file_system.get();
	if (match.sub_system.get().disabled) {
		throw PermissionException("File system %s has been disabled by configuration", fs.GetName());
	}
	return fs;
}

VirtualFileSystem::SubSystemMatch VirtualFileSystem::FindSubSystem(const string &path) {
	SubSystemMatch match {default_file_system, *default_file_system.file_system.load()};
	const idx_t count = sub_system_count;
	for (idx_t i = 0; i < count; i++) {
		auto &sub_system = sub_systems[i];
		auto fs = sub_system.file_system.load();
		if (!fs || !fs->CanHandleFile(path)) {
			continue;
		}
		match = {sub_system, *fs};
		if (fs->IsManuallySet()) {
			break;
		}
	}
	return match;
}

} // namespace duckdb
