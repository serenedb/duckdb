#include "catch.hpp"
#include "bound_file_system.hpp"
#include "duckdb/common/compressed_file_system.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/file_buffer.hpp"
#include "duckdb/common/base_file_system.hpp"
#include "duckdb/common/fstream.hpp"
#include "duckdb/common/gzip_file_system.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/memory_mapped_file.hpp"
#include "duckdb/common/path.hpp"
#include "duckdb/common/serializer/buffered_file_reader.hpp"
#include "duckdb/common/serializer/buffered_file_writer.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/main/database_file_system.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"
#if (!defined(_WIN32) && !defined(WIN32))
#define TEST_HAVE_SYMLINK
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include "duckdb/common/windows.hpp"
#endif

#include <absl/crc/crc32c.h>
#include <thread>

using namespace duckdb;

namespace {

//! The database-wide Context used by the tests that work on a raw file system without a database
Context &FsTestContext() {
	return TestServicesContext();
}

class ExistingDirectoryFileSystem : public BaseFileSystem {
public:
	string GetName() const override {
		return "ExistingDirectoryFileSystem";
	}

	FileExistence TryDirectoryExists(Context &, const string &, optional_ptr<ErrorData>) override {
		return FileExistence::EXISTS;
	}

	void CreateDirectory(Context &, const string &) override {
		create_called = true;
	}

public:
	bool create_called = false;
};

class TestContextFileSystem : public FileSystem {
public:
	TestContextFileSystem(VirtualFileSystem &file_system_p, Context &context_p)
	    : file_system(file_system_p), context(context_p) {
	}

private:
	VirtualFileSystem &GetFileSystem() const override {
		return file_system;
	}

	Context &GetContext() const override {
		return context;
	}

private:
	VirtualFileSystem &file_system;
	Context &context;
};

void CreateDummyFile(string fname) {
	string normalized_string;
	if (StringUtil::StartsWith(fname, "file:///")) {
#ifdef _WIN32
		normalized_string = fname.substr(8);
#else
		normalized_string = fname.substr(7);
#endif

	} else if (StringUtil::StartsWith(fname, "file://localhost/")) {
#ifdef _WIN32
		normalized_string = fname.substr(18);
#else
		normalized_string = fname.substr(18);
#endif
	} else {
		normalized_string = fname;
	}

	ofstream outfile(normalized_string);
	outfile << "I_AM_A_DUMMY" << endl;
	outfile.close();
}

// Fake compress file handle and filesystem implementation, which doesn't contain any (de)compression functionality but
// just the interface compatibility.
class FakeCompressFileHandle : public FileHandle {
public:
	FakeCompressFileHandle(BaseFileSystem &internal_file_system, duckdb::unique_ptr<FileHandle> internal_file_handle_p)
	    : FileHandle(internal_file_system, internal_file_handle_p->GetPath(), internal_file_handle_p->GetFlags()),
	      internal_file_handle(std::move(internal_file_handle_p)) {
	}

	void Close() override {
		internal_file_handle->Close();
	}

	duckdb::unique_ptr<FileHandle> internal_file_handle;
};
class FakeCompressFileSystem : public CompressedFileSystem {
public:
	duckdb::unique_ptr<FileHandle> OpenCompressedFile(Context &context, duckdb::unique_ptr<FileHandle> handle,
	                                                  bool write) override {
		(void)context; // Suppress compilation warning.
		(void)write;
		return make_uniq<FakeCompressFileHandle>(*this, std::move(handle));
	}

	FileCompressionType GetCompressionType() override {
		return FileCompressionType("fake_compress");
	}
	bool CanHandleFile(const string &fpath) override {
		return StringUtil::EndsWith(fpath, ".compress");
	}
	duckdb::unique_ptr<StreamWrapper> CreateStream() override {
		return nullptr;
	}
	idx_t InBufferSize() override {
		return 0;
	}
	idx_t OutBufferSize() override {
		return 0;
	}
	string GetName() const override {
		return "FakeCompress";
	}
};

} // namespace

TEST_CASE("Make sure the file:// protocol works as expected", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto dname = TestMakeAbsolute(TestCreatePath("TEST_DIR"), FileSystem::GetWorkingDirectory());
	auto dname_converted_slashes = StringUtil::Replace(dname, "\\", "/");

	// handle differences between windows and linux
	if (StringUtil::StartsWith(dname_converted_slashes, "/")) {
		dname_converted_slashes = dname_converted_slashes.substr(1);
	}

	// Path of format file:///bla/bla on 'nix and file:///X:/bla/bla on Windows
	auto dname_triple_slash = string("file:///") + dname_converted_slashes;
	// Path of format file://localhost/bla/bla on 'nix and file://localhost/X:/bla/bla on Windows
	auto dname_localhost = string("file://localhost/") + dname_converted_slashes;
	auto dname_no_host = string("file:/") + dname_converted_slashes;

	string fname = "TEST_FILE";
	string fname2 = "TEST_FILE_TWO";

	if (fs.DirectoryExists(dname_triple_slash)) {
		fs.RemoveDirectory(dname_triple_slash);
	}

	fs.CreateDirectory(dname_triple_slash);
	REQUIRE(fs.DirectoryExists(dname_triple_slash));
	REQUIRE(!fs.FileExists(dname_triple_slash));

	// we can call this again and nothing happens
	fs.CreateDirectory(dname_triple_slash);

	auto fname_in_dir = fs.JoinPath(dname_triple_slash, fname);
	auto fname_in_dir2 = fs.JoinPath(dname_localhost, fname2);
	auto fname_in_dir3 = fs.JoinPath(dname_no_host, fname2);

	CreateDummyFile(fname_in_dir);
	REQUIRE(fs.FileExists(fname_in_dir));
	REQUIRE(!fs.DirectoryExists(fname_in_dir));

	size_t n_files = 0;
	REQUIRE(fs.ListFiles(dname_triple_slash, [&n_files](const string &path, bool) { n_files++; }));

	REQUIRE(n_files == 1);

	REQUIRE(fs.FileExists(fname_in_dir));
	REQUIRE(!fs.FileExists(fname_in_dir2));

	auto file_listing = fs.Glob(fs.JoinPath(dname_triple_slash, "*"));

	fs.MoveFile(fname_in_dir, fname_in_dir2);

	REQUIRE(!fs.FileExists(fname_in_dir));
	REQUIRE(fs.FileExists(fname_in_dir2));

	auto file_listing_after_move = fs.Glob(fs.JoinPath(dname_no_host, "*"));

	fs.RemoveDirectory(dname_triple_slash);

	REQUIRE(!fs.DirectoryExists(dname_triple_slash));
	REQUIRE(!fs.FileExists(fname_in_dir));
	REQUIRE(!fs.FileExists(fname_in_dir2));
}

TEST_CASE("Make sure file system operators work as advertised", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto dname = TestCreatePath("TEST_DIR");
	string fname = "TEST_FILE";
	string fname2 = "TEST_FILE_TWO";

	if (fs.DirectoryExists(dname)) {
		fs.RemoveDirectory(dname);
	}

	fs.CreateDirectory(dname);
	REQUIRE(fs.DirectoryExists(dname));
	REQUIRE(!fs.FileExists(dname));

	// we can call this again and nothing happens
	fs.CreateDirectory(dname);

	auto fname_in_dir = fs.JoinPath(dname, fname);
	auto fname_in_dir2 = fs.JoinPath(dname, fname2);

	CreateDummyFile(fname_in_dir);
	REQUIRE(fs.FileExists(fname_in_dir));
	REQUIRE(!fs.DirectoryExists(fname_in_dir));

	size_t n_files = 0;
	REQUIRE(fs.ListFiles(dname, [&n_files](const string &path, bool) { n_files++; }));

	REQUIRE(n_files == 1);

	REQUIRE(fs.FileExists(fname_in_dir));
	REQUIRE(!fs.FileExists(fname_in_dir2));

	fs.MoveFile(fname_in_dir, fname_in_dir2);

	REQUIRE(!fs.FileExists(fname_in_dir));
	REQUIRE(fs.FileExists(fname_in_dir2));

	fs.RemoveDirectory(dname);

	REQUIRE(!fs.DirectoryExists(dname));
	REQUIRE(!fs.FileExists(fname_in_dir));
	REQUIRE(!fs.FileExists(fname_in_dir2));
}

TEST_CASE("A recursive ListFiles lists every file below a directory and no directory", "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto root = TestCreatePath("list_files_recursive");
	if (fs.DirectoryExists(root)) {
		fs.RemoveDirectory(root);
	}
	auto deeper = fs.JoinPath(fs.JoinPath(root, "sub"), "deeper");
	fs.CreateDirectoriesRecursive(deeper);
	fs.CreateDirectory(fs.JoinPath(root, "empty"));
	CreateDummyFile(fs.JoinPath(root, "a"));
	CreateDummyFile(fs.JoinPath(fs.JoinPath(root, "sub"), "b"));
	CreateDummyFile(fs.JoinPath(deeper, "c"));

	ListFilesOptions recursive;
	recursive.recursive = true;
	vector<string> listed;
	fs.ListFiles(
	    root,
	    [&](OpenFileInfo &info) {
		    REQUIRE(!FileSystem::IsDirectory(info));
		    listed.push_back(info.path);
	    },
	    recursive);
	std::sort(listed.begin(), listed.end());
	auto sub = fs.JoinPath("sub", "b");
	auto sub_deeper = fs.JoinPath(fs.JoinPath("sub", "deeper"), "c");
	REQUIRE(listed == vector<string> {"a", sub, sub_deeper});

	listed.clear();
	fs.ListFiles(
	    fs.JoinPath(root, "empty"), [&](OpenFileInfo &info) { listed.push_back(info.path); }, recursive);
	REQUIRE(listed.empty());
	fs.RemoveDirectory(root);
}

#ifndef _WIN32
TEST_CASE("Character devices use streaming file semantics", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	REQUIRE(fs.IsPipe("/dev/null"));
	auto handle = fs.OpenFile("/dev/null", FileFlags::FILE_FLAGS_WRITE);
	REQUIRE(handle->GetWriteMode() == FileWriteMode::SEQUENTIAL);
}
#endif

TEST_CASE("RemoveDirectoryExtended never removes directory contents in single mode", "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto directory = TestCreatePath("try_remove_empty_directory");
	if (fs.DirectoryExists(directory)) {
		fs.RemoveDirectory(directory);
	}
	fs.CreateDirectory(directory);

	auto file = fs.JoinPath(directory, "keep");
	CreateDummyFile(file);
	REQUIRE(!fs.RemoveDirectoryExtended(directory, {RemoveDirectoryMode::SINGLE}));
	REQUIRE(fs.DirectoryExists(directory));
	REQUIRE(fs.FileExists(file));

	fs.RemoveFile(file);
	REQUIRE(fs.RemoveDirectoryExtended(directory, {RemoveDirectoryMode::SINGLE}));
	REQUIRE(!fs.DirectoryExists(directory));
	REQUIRE(!fs.RemoveDirectoryExtended(directory, {RemoveDirectoryMode::SINGLE}));
}

TEST_CASE("Test directory cleanup preserves a concurrently created sibling", "[file_system]") {
	class ConcurrentDirectoryFileSystem : public LocalFileSystem {
	public:
		explicit ConcurrentDirectoryFileSystem(string root_p) : root(std::move(root_p)) {
		}

		bool ListFilesExtended(Context &context, const string &directory,
		                       const std::function<void(OpenFileInfo &)> &callback,
		                       const ListFilesOptions &options) override {
			auto result = LocalFileSystem::ListFilesExtended(context, directory, callback, options);
			if (directory == root && !created_sibling) {
				created_sibling = true;
				auto sibling = JoinPath(root, "active_run");
				CreateDirectory(context, sibling);
				CreateDummyFile(JoinPath(sibling, "database.wal"));
			}
			return result;
		}

		string root;
		bool created_sibling = false;
	};

	auto root = TestCreatePath("cleanup_ancestor");
	ConcurrentDirectoryFileSystem concurrent_fs(root);
	BoundFileSystem fs(concurrent_fs, FsTestContext());
	auto leaf = fs.JoinPath(root, "finished_run");
	fs.CreateDirectoriesRecursive(leaf);
	ReclaimTestDirectoryLevels(fs, leaf, {root, leaf});
	REQUIRE(concurrent_fs.created_sibling);
	REQUIRE(!fs.DirectoryExists(leaf));
	REQUIRE(fs.FileExists(fs.JoinPath(root, "active_run/database.wal")));
	fs.RemoveDirectory(root);
}

TEST_CASE("Extended directory operations report target ownership", "[file_system]") {
	ExistingDirectoryFileSystem existing_directory_fs;
	REQUIRE(!existing_directory_fs.CreateDirectoryExtended(FsTestContext(), "virtual_directory",
	                                                       {CreateDirectoryMode::SINGLE}));
	REQUIRE(!existing_directory_fs.create_called);
	REQUIRE(!existing_directory_fs.RemoveDirectoryExtended(FsTestContext(), "virtual_directory",
	                                                       {RemoveDirectoryMode::SINGLE}));

	auto &fs = TestLocalFileSystem();
	auto directory = TestCreatePath("try_create_directory");
	if (fs.DirectoryExists(directory)) {
		fs.RemoveDirectory(directory);
	}

	atomic<bool> start {false};
	atomic<idx_t> created {0};
	atomic<idx_t> errors {0};
	vector<std::thread> threads;
	for (idx_t i = 0; i < 8; i++) {
		threads.emplace_back([&]() {
			while (!start) {
				std::this_thread::yield();
			}
			try {
				if (fs.CreateDirectoryExtended(directory, {CreateDirectoryMode::SINGLE})) {
					created++;
				}
			} catch (...) {
				errors++;
			}
		});
	}
	start = true;
	for (auto &thread : threads) {
		thread.join();
	}

	REQUIRE(errors == 0);
	REQUIRE(created == 1);
	REQUIRE(!fs.CreateDirectoryExtended(directory, {CreateDirectoryMode::SINGLE}));
	REQUIRE(fs.RemoveDirectoryExtended(directory, {RemoveDirectoryMode::SINGLE}));

	auto recursive_parent = TestCreatePath("try_create_directory_recursive");
	if (fs.DirectoryExists(recursive_parent)) {
		fs.RemoveDirectory(recursive_parent);
	}
	auto recursive_leaf = fs.JoinPath(fs.JoinPath(recursive_parent, "nested"), "leaf");
	REQUIRE(fs.CreateDirectoryExtended(recursive_leaf, {CreateDirectoryMode::RECURSIVE}));
	REQUIRE(fs.DirectoryExists(recursive_leaf));
	REQUIRE(!fs.CreateDirectoryExtended(recursive_leaf, {CreateDirectoryMode::RECURSIVE}));
	REQUIRE(fs.RemoveDirectoryExtended(recursive_parent, {RemoveDirectoryMode::RECURSIVE}));
	REQUIRE(!fs.DirectoryExists(recursive_parent));

	auto file_path = TestCreatePath("try_create_directory_file");
	fs.TryRemoveFile(file_path);
	{ auto handle = fs.OpenFile(file_path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW); }
	REQUIRE_THROWS(fs.CreateDirectoryExtended(file_path, {CreateDirectoryMode::SINGLE}));
	REQUIRE_THROWS(fs.RemoveDirectoryExtended(file_path, {RemoveDirectoryMode::SINGLE}));
	fs.RemoveFile(file_path);
}

TEST_CASE("Extended directory operations forward the context", "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = con.context->GetContext();
	LocalFileSystem fs;
	auto home_directory = TestCreatePath("extended_directory_opener");
	if (fs.DirectoryExists(FsTestContext(), home_directory)) {
		fs.RemoveDirectory(FsTestContext(), home_directory);
	}
	fs.CreateDirectory(FsTestContext(), home_directory);
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("SET home_directory = '%s'", home_directory)));

	auto directory = "~/parent/child";
	REQUIRE(fs.CreateDirectoryExtended(context, directory, {CreateDirectoryMode::RECURSIVE}));
	auto absolute_parent = fs.JoinPath(home_directory, "parent");
	auto file = fs.JoinPath(fs.JoinPath(absolute_parent, "child"), "file");
	CreateDummyFile(file);
	REQUIRE(fs.RemoveDirectoryExtended(context, "~/parent", {RemoveDirectoryMode::RECURSIVE}));
	REQUIRE(!fs.DirectoryExists(FsTestContext(), absolute_parent));
	fs.RemoveDirectory(FsTestContext(), home_directory);
}

TEST_CASE("A glob uses the file system's extended glob where it has one", "[file_system]") {
	class ExtendedGlobFileSystem : public BaseFileSystem {
	public:
		string GetName() const override {
			return "ExtendedGlobFileSystem";
		}
		bool CanHandleFile(const string &path) override {
			return StringUtil::StartsWith(path, "extglob://");
		}
		vector<OpenFileInfo> Glob(Context &, const string &) override {
			throw InvalidInputException("the plain glob of a file system with an extended glob");
		}
		bool SupportsGlobExtended() const override {
			return true;
		}
		duckdb::unique_ptr<MultiFileList> GlobFilesExtended(Context &, const string &, const FileGlobInput &) override {
			vector<OpenFileInfo> files {OpenFileInfo("extglob://bucket/a.json")};
			return make_uniq<SimpleMultiFileList>(std::move(files));
		}
	};
	DuckDB db(nullptr);
	Connection con(db);
	VirtualFileSystem vfs;
	vfs.RegisterSubSystem(make_uniq<ExtendedGlobFileSystem>());
	TestContextFileSystem fs(vfs, con.context->GetContext());
	auto files = fs.Glob("extglob://bucket/*.json");
	REQUIRE(files.size() == 1);
	REQUIRE(files[0].path == "extglob://bucket/a.json");
}

TEST_CASE("Recursive directory creation checks access for every ancestor", "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = con.context->GetContext();
	auto &fs = TestLocalFileSystem();
	VirtualFileSystem vfs;
	TestContextFileSystem opener_fs(vfs, context);
	auto base = TestCreatePath("extended_directory_permissions");
	if (fs.DirectoryExists(base)) {
		fs.RemoveDirectory(base);
	}
	auto allowed_root = fs.JoinPath(fs.JoinPath(base, "parent"), "allowed");
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("SET allowed_directories = ['%s']", allowed_root)));
	REQUIRE_NO_FAIL(con.Query("SET enable_external_access = false"));

	auto target = fs.JoinPath(allowed_root, "child");
	REQUIRE_THROWS(opener_fs.CreateDirectoryExtended(target, {CreateDirectoryMode::RECURSIVE}));
	REQUIRE(!fs.DirectoryExists(base));
}

TEST_CASE("The internal filesystem reaches what enable_external_access refuses", "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &internal = db.instance->GetInternalFileSystem();
	auto directory = TestCreatePath("internal_file_system");
	if (internal.DirectoryExists(directory)) {
		internal.RemoveDirectory(directory);
	}
	REQUIRE_NO_FAIL(con.Query("SET enable_external_access = false"));
	REQUIRE_THROWS(FileSystem::GetFileSystem(*db.instance).CreateDirectory(directory));
	internal.CreateDirectory(directory);
	REQUIRE(internal.DirectoryExists(directory));
	internal.RemoveDirectory(directory);
	REQUIRE(!internal.DirectoryExists(directory));
}

// note: the integer count is chosen as 512 so that we write 512*8=4096 bytes to the file
// this is required for the Direct-IO as on Windows Direct-IO can only write multiples of sector sizes
// sector sizes are typically one of [512/1024/2048/4096] bytes, hence a 4096 bytes write succeeds.
#define INTEGER_COUNT 512

TEST_CASE("Test file operations", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	duckdb::unique_ptr<FileHandle> handle, handle2;
	int64_t test_data[INTEGER_COUNT];
	for (int i = 0; i < INTEGER_COUNT; i++) {
		test_data[i] = i;
	}

	auto fname = TestCreatePath("test_file");

	// standard reading/writing test

	// open file for writing
	REQUIRE_NOTHROW(handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE));
	// write 10 integers
	REQUIRE_NOTHROW(handle->Write(FsTestContext(), (void *)test_data, sizeof(int64_t) * INTEGER_COUNT, 0));
	// close the file
	handle.reset();

	for (int i = 0; i < INTEGER_COUNT; i++) {
		test_data[i] = 0;
	}
	// now open the file for reading
	REQUIRE_NOTHROW(handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_READ));
	// Check file stats.
	const auto file_metadata = fs.Stats(*handle);
	REQUIRE(file_metadata.file_size == 4096);
	REQUIRE(file_metadata.file_type == FileType::FILE_TYPE_REGULAR);
	REQUIRE(file_metadata.last_modification_time > timestamp_t {-1});

	// read the 10 integers back
	REQUIRE_NOTHROW(handle->Read(FsTestContext(), (void *)test_data, sizeof(int64_t) * INTEGER_COUNT, 0));
	// check the values of the integers
	for (int i = 0; i < 10; i++) {
		REQUIRE(test_data[i] == i);
	}
	handle.reset();
	fs.RemoveFile(fname);
}

TEST_CASE("Truncate shrinks a file and grows it with zero-fill", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto fname = TestCreatePath("truncate_semantics_file");
	fs.TryRemoveFile(fname);

	auto handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE |
	                                     FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	vector<char> payload(4096, 'x');
	handle->Write(FsTestContext(), payload.data(), payload.size(), 0);
	REQUIRE(handle->GetFileSize() == 4096);

	// shrinking cuts the file at exactly new_size
	handle->Truncate(1000);
	REQUIRE(handle->GetFileSize() == 1000);

	// growing extends the file with zero bytes
	handle->Truncate(3000);
	REQUIRE(handle->GetFileSize() == 3000);
	vector<char> read_back(3000);
	handle->Read(FsTestContext(), read_back.data(), read_back.size(), 0);
	vector<char> expected(3000, '\0');
	std::fill(expected.begin(), expected.begin() + 1000, 'x');
	REQUIRE(read_back == expected);

	handle->Truncate(0);
	REQUIRE(handle->GetFileSize() == 0);

	handle.reset();
	fs.RemoveFile(fname);
}

TEST_CASE("Truncate cuts at the requested size under concurrent reads", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto fname = TestCreatePath("truncate_concurrent_read_file");
	fs.TryRemoveFile(fname);

	// readers only touch [0, READ_REGION), truncation oscillates between sizes well above it
	constexpr idx_t READ_REGION = 64 * 1024;
	constexpr idx_t SMALL_SIZE = 256 * 1024;
	constexpr idx_t LARGE_SIZE = 512 * 1024;
	constexpr idx_t TRUNCATE_ITERATIONS = 200;

	auto handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE |
	                                     FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	vector<char> payload(LARGE_SIZE, 'x');
	handle->Write(FsTestContext(), payload.data(), payload.size(), 0);
	REQUIRE(handle->GetFileSize() == NumericCast<int64_t>(LARGE_SIZE));

	// positional reads on a shared handle must not perturb concurrent truncation
	atomic<bool> done {false};
	atomic<idx_t> reader_errors {0};
	atomic<idx_t> reads_done {0};
	vector<std::thread> readers;
	for (idx_t t = 0; t < 2; t++) {
		readers.emplace_back([&, t]() {
			vector<char> buffer(4096);
			const vector<char> expected(4096, 'x');
			idx_t offset = t * 8192;
			while (!done) {
				try {
					handle->Read(FsTestContext(), buffer.data(), buffer.size(), offset);
					if (buffer != expected) {
						reader_errors++;
						break;
					}
					reads_done++;
				} catch (...) {
					reader_errors++;
					break;
				}
				offset = (offset + 4096) % READ_REGION;
			}
		});
	}

	// start truncating only once the readers are actively moving the file pointer
	while (reads_done == 0 && reader_errors == 0) {
		std::this_thread::yield();
	}

	idx_t size_errors = 0;
	for (idx_t i = 0; i < TRUNCATE_ITERATIONS; i++) {
		auto new_size = i % 2 == 0 ? SMALL_SIZE : LARGE_SIZE;
		handle->Truncate(NumericCast<int64_t>(new_size));
		if (handle->GetFileSize() != NumericCast<int64_t>(new_size)) {
			size_errors++;
			break;
		}
	}
	done = true;
	for (auto &reader : readers) {
		reader.join();
	}

	REQUIRE(size_errors == 0);
	REQUIRE(reader_errors == 0);
	REQUIRE(handle->GetFileSize() == NumericCast<int64_t>(LARGE_SIZE));

	handle.reset();
	fs.RemoveFile(fname);
}

TEST_CASE("GetStatsIfExists returns path metadata", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto fname = TestCreatePath("stats_if_exists");
	fs.TryRemoveFile(fname);

	vector<char> payload {'s', 't', 'a', 't', 's'};
	{
		auto handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		handle->Write(payload.data(), payload.size());
		handle->Sync();
	}

	auto metadata = fs.GetStatsIfExists(fname);
	REQUIRE(metadata.has_value());
	REQUIRE(metadata->file_size == NumericCast<int64_t>(payload.size()));
	REQUIRE(metadata->file_type == FileType::FILE_TYPE_REGULAR);
	REQUIRE(metadata->last_modification_time > timestamp_t {-1});
	REQUIRE(!metadata->version_tag.empty());
	auto handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_READ);
	auto handle_metadata = handle->Stats();
	REQUIRE(metadata->file_id == handle_metadata.file_id);
	REQUIRE(metadata->version_tag == handle_metadata.version_tag);
	REQUIRE(!fs.GetStatsIfExists(fname + ".missing").has_value());

	fs.RemoveFile(fname);
}

#ifndef _WIN32
TEST_CASE("Local modification times keep the fraction of a second", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	const auto fname = TestCreatePath("subsecond_modification_time");
	fs.TryRemoveFile(fname);
	CreateDummyFile(fname);

	// two modification times within the same second
	static constexpr int64_t MODIFICATION_SECONDS = 1700000000;
	struct timespec times[2];
	times[0].tv_sec = MODIFICATION_SECONDS;
	times[0].tv_nsec = 0;
	times[1].tv_sec = MODIFICATION_SECONDS;
	times[1].tv_nsec = 250000000;
	REQUIRE(utimensat(AT_FDCWD, fname.c_str(), times, 0) == 0);
	const auto first = fs.GetStatsIfExists(fname);
	REQUIRE(first.has_value());
	REQUIRE(first->last_modification_time.value == MODIFICATION_SECONDS * Interval::MICROS_PER_SEC + 250000);

	times[1].tv_nsec = 750000000;
	REQUIRE(utimensat(AT_FDCWD, fname.c_str(), times, 0) == 0);
	const auto second = fs.GetStatsIfExists(fname);
	REQUIRE(second.has_value());
	REQUIRE(second->last_modification_time.value == MODIFICATION_SECONDS * Interval::MICROS_PER_SEC + 750000);
	REQUIRE(second->file_size == first->file_size);
	REQUIRE(second->file_id == first->file_id);
	REQUIRE(second->version_tag != first->version_tag);
	{
		auto handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->Stats().version_tag == second->version_tag);
	}

	DuckDB db(nullptr);
	Connection con(db);
	auto result = con.Query("SELECT epoch_us(last_modified) FROM read_blob('" + fname + "')");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(MODIFICATION_SECONDS * Interval::MICROS_PER_SEC + 750000)}));

	fs.RemoveFile(fname);
}
#endif

TEST_CASE("absolute paths", "[file_system]") {
	duckdb::LocalFileSystem fs;

#ifndef _WIN32
	REQUIRE(fs.IsPathAbsolute("/home/me"));
	REQUIRE(!fs.IsPathAbsolute("./me"));
	REQUIRE(!fs.IsPathAbsolute("me"));
#else
	const std::string long_path = "\\\\?\\D:\\very long network\\";
	REQUIRE(fs.IsPathAbsolute(long_path));
	const std::string network = "\\\\network_drive\\filename.csv";
	REQUIRE(fs.IsPathAbsolute(network));
	REQUIRE(fs.IsPathAbsolute("C:\\folder\\filename.csv"));
	REQUIRE(fs.IsPathAbsolute("C:/folder\\filename.csv"));
#endif
}

TEST_CASE("Test RemoveFiles", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto dname = TestCreatePath("test_remove_files");

	if (fs.DirectoryExists(dname)) {
		fs.RemoveDirectory(dname);
	}
	fs.CreateDirectory(dname);

	auto file1 = fs.JoinPath(dname, "file1.txt");
	auto file2 = fs.JoinPath(dname, "file2.txt");
	auto file3 = fs.JoinPath(dname, "file3.txt");
	auto file4 = fs.JoinPath(dname, "file4.txt");
	CreateDummyFile(file1);
	CreateDummyFile(file2);
	CreateDummyFile(file3);

	REQUIRE(fs.FileExists(file1));
	REQUIRE(fs.FileExists(file2));
	REQUIRE(fs.FileExists(file3));
	REQUIRE(!fs.FileExists(file4));

	fs.RemoveFiles({file1, file2});
	REQUIRE(!fs.FileExists(file1));
	REQUIRE(!fs.FileExists(file2));
	REQUIRE(fs.FileExists(file3));
	REQUIRE(!fs.FileExists(file4));

	fs.RemoveDirectory(dname);
}

TEST_CASE("extract subsystem", "[file_system]") {
	duckdb::VirtualFileSystem vfs;
	duckdb::unique_ptr<BaseFileSystem> local_filesystem = make_uniq<LocalFileSystem>();
	auto *local_filesystem_ptr = local_filesystem.get();
	vfs.RegisterSubSystem(std::move(local_filesystem));

	// Extract a non-existent filesystem gets nullptr.
	REQUIRE(vfs.ExtractSubSystem("non-existent") == nullptr);

	// Extract an existing filesystem.
	auto extracted_filesystem = vfs.ExtractSubSystem(local_filesystem_ptr->GetName());
	REQUIRE(extracted_filesystem.get() == local_filesystem_ptr);

	// Re-extraction gets nullptr.
	REQUIRE(vfs.ExtractSubSystem("non-existent") == nullptr);

	// Register a subfilesystem and disable, which is not allowed to extract.
	const ::duckdb::string target_fs = extracted_filesystem->GetName();
	const ::duckdb::vector<string> disabled_subfilesystems {target_fs};
	vfs.RegisterSubSystem(std::move(extracted_filesystem));
	vfs.SetDisabledFileSystems(disabled_subfilesystems);
	REQUIRE(vfs.ExtractSubSystem(target_fs) == nullptr);
}

TEST_CASE("re-register subsystem", "[file_system]") {
	duckdb::VirtualFileSystem vfs;

	// First time registration should succeed.
	duckdb::unique_ptr<BaseFileSystem> local_filesystem = make_uniq<LocalFileSystem>();
	vfs.RegisterSubSystem(std::move(local_filesystem));

	// Re-register an already registered subfilesystem should throw.
	duckdb::unique_ptr<BaseFileSystem> second_local_filesystem = make_uniq<LocalFileSystem>();
	REQUIRE_THROWS(vfs.RegisterSubSystem(std::move(second_local_filesystem)));
}

TEST_CASE("Combined open flags keep the caching mode", "[file_system]") {
	FileOpenFlags cached(FileFlags::FILE_FLAGS_READ);
	cached.SetCachingMode(CachingMode::ALWAYS_CACHE);
	REQUIRE((cached | FileFlags::FILE_FLAGS_PARALLEL_ACCESS).GetCachingMode() == CachingMode::ALWAYS_CACHE);
	REQUIRE((FileOpenFlags(FileFlags::FILE_FLAGS_PARALLEL_ACCESS) | cached).GetCachingMode() ==
	        CachingMode::ALWAYS_CACHE);
}

namespace {

class PrefixFileSystem : public LocalFileSystem {
public:
	explicit PrefixFileSystem(string name_p) : name(std::move(name_p)) {
	}

	string GetName() const override {
		return name;
	}

	bool CanHandleFile(const string &fpath) override {
		return StringUtil::StartsWith(fpath, name + "://");
	}

private:
	string name;
};

class CountingGZipFileSystem : public GZipFileSystem {
public:
	explicit CountingGZipFileSystem(idx_t &opens_p) : opens(opens_p) {
	}

	unique_ptr<FileHandle> OpenCompressedFile(Context &context, unique_ptr<FileHandle> handle, bool write) override {
		opens++;
		return GZipFileSystem::OpenCompressedFile(context, std::move(handle), write);
	}

private:
	idx_t &opens;
};

} // namespace

TEST_CASE("Path calls run while filesystems are registered and disabled", "[file_system]") {
	DBConfig config;
	Settings::Set<ThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(5));
	DuckDB db(nullptr, &config);
	VirtualFileSystem vfs;
	constexpr idx_t file_systems = 16;
	atomic<bool> done {false};
	atomic<idx_t> shrunk {0};
	TaskExecutor executor(TaskScheduler::GetScheduler(*db.instance));
	for (idx_t t = 0; t < 4; t++) {
		executor.ScheduleTask(
		    [&]() {
			    idx_t seen = 0;
			    while (!done.load()) {
				    auto names = vfs.ListSubSystems();
				    if (names.size() < seen) {
					    shrunk++;
				    }
				    seen = names.size();
				    vfs.IsDisabledForPath("fs3://file");
				    vfs.SubSystemIsDisabled("fs7");
			    }
		    },
		    "FileSystemTestTask");
	}
	for (idx_t i = 0; i < file_systems; i++) {
		vfs.RegisterSubSystem(make_uniq<PrefixFileSystem>("fs" + std::to_string(i)));
	}
	vfs.SetDisabledFileSystems({"fs3"});
	vfs.SetDisabledFileSystems({"fs3", "fs7"});
	done = true;
	executor.WorkOnTasks();
	REQUIRE(shrunk == 0);
	REQUIRE(vfs.ListSubSystems().size() == file_systems);
	REQUIRE(vfs.IsDisabledForPath("fs3://file"));
	REQUIRE(vfs.SubSystemIsDisabled("fs7"));
}

TEST_CASE("A filesystem disabled before it registers is disabled, and an unregistered one gives its paths back",
          "[file_system]") {
	VirtualFileSystem vfs;
	vfs.SetDisabledFileSystems({"fs1"});
	REQUIRE(vfs.SubSystemIsDisabled("fs1"));
	REQUIRE(!vfs.SubSystemIsDisabled("fs2"));
	vfs.RegisterSubSystem(make_uniq<PrefixFileSystem>("fs1"));
	vfs.RegisterSubSystem(make_uniq<PrefixFileSystem>("fs2"));
	REQUIRE(vfs.SubSystemIsDisabled("fs1"));
	REQUIRE(vfs.IsDisabledForPath("fs1://file"));
	REQUIRE_THROWS_MATCHES(
	    vfs.FindFileSystem("fs1://file"), std::exception,
	    ExceptionMatches(ExceptionType::PERMISSION, Catch::Contains("has been disabled by configuration")));
	REQUIRE(!vfs.IsDisabledForPath("fs2://file"));

	vfs.UnregisterSubSystem("fs1");
	vfs.UnregisterSubSystem("fs2");
	REQUIRE(vfs.ListSubSystems() == vector<string> {"fs1"});
	vfs.SetDisabledFileSystems({"fs1", "fs2"});
	REQUIRE(vfs.SubSystemIsDisabled("fs2"));
	REQUIRE(!vfs.IsDisabledForPath("fs2://file"));

	vfs.RegisterSubSystem(make_uniq<PrefixFileSystem>("fs2"));
	REQUIRE(vfs.ListSubSystems() == vector<string> {"fs1", "fs2"});
	REQUIRE(vfs.IsDisabledForPath("fs2://file"));
}

TEST_CASE("A virtual filesystem refuses filesystems beyond its slots", "[file_system]") {
	VirtualFileSystem vfs;
	for (idx_t i = 0; i < VirtualFileSystem::MAX_SUB_SYSTEMS; i++) {
		vfs.RegisterSubSystem(make_uniq<PrefixFileSystem>("fs" + std::to_string(i)));
	}
	REQUIRE_THROWS_MATCHES(vfs.RegisterSubSystem(make_uniq<PrefixFileSystem>("one_more")), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cannot be registered")));
	REQUIRE(vfs.ListSubSystems().size() == VirtualFileSystem::MAX_SUB_SYSTEMS);
}

TEST_CASE("The newest compression filesystem of a type opens its files", "[file_system]") {
	VirtualFileSystem vfs;
	idx_t first = 0;
	idx_t second = 0;
	vfs.RegisterCompressionFilesystem(make_uniq<CountingGZipFileSystem>(first));
	vfs.RegisterCompressionFilesystem(make_uniq<CountingGZipFileSystem>(second));
	TestContextFileSystem fs(vfs, FsTestContext());
	auto path = TestCreatePath("newest_compression.csv.gz");
	fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW | FileCompressionType::GZIP)
	    ->Close();
	fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileCompressionType::AUTO_DETECT)->Close();
	REQUIRE(first == 0);
	REQUIRE(second == 2);
	fs.RemoveFile(path);
}

TEST_CASE("Mapped files take read-ahead hints", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto path = TestCreatePath("mapped_file_hints.bin");
	constexpr idx_t size = 1024 * 1024;
	{
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		vector<data_t> data(size, 7);
		handle->Write(FsTestContext(), data.data(), size, 0);
	}
	auto mapped = fs.MemoryMapFile(path, FileFlags::FILE_FLAGS_READ, MMapOptions());
	REQUIRE(mapped->Size() == size);
	mapped->Advise(MappedFileAccess::RANDOM);
	mapped->Advise(MappedFileAccess::SEQUENTIAL);
	mapped->Advise(MappedFileAccess::NORMAL);
	mapped->Prefetch(0, size);
	mapped->Prefetch(size + 10, 100);
	idx_t sum = 0;
	for (idx_t offset = 0; offset < size; offset += 512) {
		sum += mapped->GetData(offset, 1)[0];
	}
	REQUIRE(sum == 7 * size / 512);
	mapped->Close();
	fs.RemoveFile(path);
}

TEST_CASE("A read-only mapping reads zeros in the tail it asks for past the end of its file", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto path = TestCreatePath("mapped_file_tail.bin");
	for (const idx_t size : {idx_t(0), idx_t(1), idx_t(4095), idx_t(4096), idx_t(65536), idx_t(65537)}) {
		INFO("size " << size);
		vector<data_t> data(size, 0x5A);
		{
			auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
			if (size > 0) {
				handle->Write(FsTestContext(), data.data(), size, 0);
			}
		}
		MMapOptions options;
		options.tail = 64;
		auto mapped = fs.MemoryMapFile(path, FileFlags::FILE_FLAGS_READ, options);
		REQUIRE(mapped->Size() == size);
		REQUIRE(mapped->Tail() >= 64);
		const auto bytes = mapped->GetData(0, size);
		REQUIRE((size == 0 || memcmp(bytes, data.data(), size) == 0));
		idx_t nonzero = 0;
		for (idx_t i = 0; i < mapped->Tail(); i++) {
			nonzero += bytes[size + i] != 0;
		}
		REQUIRE(nonzero == 0);
		mapped->Close();
		REQUIRE(mapped->Tail() == 0);
	}
	auto plain = fs.MemoryMapFile(path, FileFlags::FILE_FLAGS_READ, MMapOptions());
	REQUIRE(plain->Tail() == 0);
	plain->Close();
	fs.RemoveFile(path);
}

TEST_CASE("A file the system cannot map fails to map, with or without a tail", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto dir = TestCreatePath("unmappable_dir");
	fs.CreateDirectory(dir);
	{
		auto handle = fs.OpenFile(fs.JoinPath(dir, "entry.bin"),
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	}
	for (const idx_t tail : {idx_t(0), idx_t(4096)}) {
		INFO("tail " << tail);
		MMapOptions options;
		options.tail = tail;
		REQUIRE_THROWS_MATCHES(fs.MemoryMapFile(dir, FileFlags::FILE_FLAGS_READ, options), std::exception,
		                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Could not mmap file")));
	}
	fs.RemoveFile(fs.JoinPath(dir, "entry.bin"));
	fs.RemoveDirectory(dir);
}

TEST_CASE("A mapped file that knows its pages are cached says so for every part of it", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto path = TestCreatePath("mapped_file_cached.bin");
	constexpr idx_t size = 256 * 1024 + 5;
	vector<data_t> data(size, 0x42);
	{
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		handle->Write(FsTestContext(), data.data(), size, 0);
	}
	auto mapped = fs.MemoryMapFile(path, FileFlags::FILE_FLAGS_READ, MMapOptions());
	REQUIRE(memcmp(mapped->GetData(0, size), data.data(), size) == 0);
	if (mapped->IsCached(0, size)) {
		REQUIRE(mapped->IsCached(4097, 100));
		REQUIRE(mapped->IsCached(size - 1, 10));
		REQUIRE(mapped->IsCached(size, 10));
	}
	mapped->Release(0, size);
	REQUIRE(memcmp(mapped->GetData(0, size), data.data(), size) == 0);
	mapped->Close();
	fs.RemoveFile(path);
}

TEST_CASE("Mapped files read evicted ranges back from the file", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto path = TestCreatePath("mapped_file_evict.bin");
	constexpr idx_t size = 1024 * 1024 + 321;
	vector<data_t> data(size);
	for (idx_t i = 0; i < size; i++) {
		data[i] = static_cast<data_t>(i * 31 % 251);
	}
	{
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		handle->Write(FsTestContext(), data.data(), size, 0);
	}
	auto mapped = fs.MemoryMapFile(path, FileFlags::FILE_FLAGS_READ, MMapOptions());
	REQUIRE(memcmp(mapped->GetData(0, size), data.data(), size) == 0);
	mapped->Evict(1000, size - 2000);
	mapped->Evict(0, size);
	mapped->Evict(size - 10, 100);
	mapped->Evict(size + 10, 100);
	REQUIRE(memcmp(mapped->GetData(0, size), data.data(), size) == 0);
	mapped->Close();
	fs.RemoveFile(path);
}

TEST_CASE("Scattered reads of a local file take more targets than one system call reads", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto path = TestCreatePath("scattered_read_many.bin");
	constexpr idx_t size = 2 * 1024 * 1024 + 77;
	vector<data_t> data(size);
	for (idx_t i = 0; i < size; i++) {
		data[i] = static_cast<data_t>(i * 31 % 251 + 1);
	}
	{
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		handle->Write(FsTestContext(), data.data(), size, 0);
	}
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	vector<data_t> read(size, 0);
	vector<FileReadTarget> targets;
	idx_t offset = 100;
	auto add = [&](idx_t bytes, bool skipped) {
		targets.push_back({skipped ? nullptr : read.data() + offset, bytes});
		offset += bytes;
	};
	add(1000, false);
	add(50, true);
	add(1024 * 1024, false);
	add(0, false);
	for (idx_t i = 0; i < 3000; i++) {
		add(7, i % 1500 == 1499);
	}
	add(size - offset - 300, true);
	add(200, false);
	fs.ReadScattered(*handle, targets, 100);

	vector<bool> taken(size, false);
	offset = 100;
	for (auto &target : targets) {
		for (idx_t i = 0; target.data && i < target.size; i++) {
			taken[offset + i] = true;
		}
		offset += target.size;
	}
	idx_t wrong = 0;
	for (idx_t i = 0; i < size; i++) {
		wrong += read[i] != (taken[i] ? data[i] : 0);
	}
	REQUIRE(wrong == 0);
	handle.reset();
	fs.RemoveFile(path);
}

TEST_CASE("Directory syncs and writeback hints reach the local filesystem", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto directory = TestCreatePath("sync_directory");
	fs.CreateDirectory(directory);
	auto path = fs.JoinPath(directory, "written.bin");
	{
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		vector<data_t> data(64 * 1024, 3);
		handle->Write(FsTestContext(), data.data(), data.size(), 0);
		handle->HintWriteback(0, data.size());
		handle->Sync();
	}
	fs.SyncDirectory(directory);
	REQUIRE_THROWS_MATCHES(fs.SyncDirectory(fs.JoinPath(directory, "missing")), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("to sync it")));

	VirtualFileSystem vfs;
	TestContextFileSystem(vfs, FsTestContext()).SyncDirectory(directory);
	fs.RemoveDirectory(directory);
}

TEST_CASE("A buffered file writer keeps writing after its file was truncated", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto path = TestCreatePath("truncated_writer.bin");
	fs.TryRemoveFile(path);
	const vector<data_t> kept(100 * 1024, 1);
	const vector<data_t> dropped(200 * 1024, 2);
	const vector<data_t> later(1024 * 1024, 3);
	constexpr idx_t LATER_WRITES = 10;
	{
		BufferedFileWriter writer(fs, FsTestContext(), path);
		writer.WriteData(kept.data(), kept.size());
		writer.WriteData(dropped.data(), dropped.size());
		writer.Flush();
		writer.Truncate(kept.size());
		REQUIRE(writer.GetFileSize() == kept.size());
		for (idx_t i = 0; i < LATER_WRITES; i++) {
			writer.WriteData(later.data(), later.size());
			writer.Flush();
		}
		REQUIRE(writer.GetFileSize() == kept.size() + LATER_WRITES * later.size());
		writer.Sync();
		writer.Close();
	}
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	REQUIRE(NumericCast<idx_t>(handle->GetFileSize()) == kept.size() + LATER_WRITES * later.size());
	vector<data_t> read(kept.size() + later.size());
	handle->Read(FsTestContext(), read.data(), read.size(), 0);
	REQUIRE(memcmp(read.data(), kept.data(), kept.size()) == 0);
	REQUIRE(memcmp(read.data() + kept.size(), later.data(), later.size()) == 0);
	handle.reset();
	fs.RemoveFile(path);
}

#ifndef _WIN32
TEST_CASE("A buffered file writer writes any amount to a character device", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	BufferedFileWriter writer(fs, FsTestContext(), "/dev/null", FileOpenFlags(FileOpenFlags::FILE_FLAGS_WRITE));
	const vector<data_t> data(1024 * 1024, 7);
	for (idx_t i = 0; i < 10; i++) {
		writer.WriteData(data.data(), data.size());
		writer.Flush();
	}
	REQUIRE(writer.GetTotalWritten() == 10 * data.size());
	writer.Close();
}
#endif

namespace {

//! The bytes of [path]
vector<data_t> ReadWholeFile(FileSystem &fs, const string &path) {
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	vector<data_t> bytes(NumericCast<idx_t>(handle->GetFileSize()));
	handle->Read(FsTestContext(), bytes.data(), bytes.size(), 0);
	return bytes;
}

//! Grows [bytes] by [size] bytes of a pattern and returns where they start
idx_t AppendPattern(vector<data_t> &bytes, idx_t size) {
	const auto from = bytes.size();
	bytes.resize(from + size);
	for (idx_t i = from; i < bytes.size(); i++) {
		bytes[i] = static_cast<data_t>(i * 13 + i / 251);
	}
	return from;
}

} // namespace

TEST_CASE("A buffered file writer copies small writes into its buffer and hands large ones to the file as they are",
          "[file_system]") {
	auto &fs = TestLocalFileSystem();
	constexpr idx_t BUFFER = BufferedFileWriter::DIRECT_WRITE_SIZE;
	auto path = TestCreatePath("buffered_writer_sizes.bin");
	fs.TryRemoveFile(path);
	vector<data_t> expected;
	{
		BufferedFileWriter writer(fs, FsTestContext(), path);
		REQUIRE(writer.handle);
		// below, at and above the buffer's size, into a buffer that is empty, holds bytes or is full
		for (const idx_t size : {idx_t(10), BUFFER, idx_t(1), 3 * BUFFER + 7, BUFFER - 18, idx_t(50), BUFFER - 1,
		                         2 * BUFFER, idx_t(100), BUFFER - 100, idx_t(5)}) {
			const auto from = AppendPattern(expected, size);
			writer.WriteData(expected.data() + from, size);
			REQUIRE(writer.GetTotalWritten() == expected.size());
			REQUIRE(writer.GetFileSize() == expected.size());
		}
		// a truncation inside the buffer drops the bytes the buffer holds past it
		writer.Flush();
		const auto from = AppendPattern(expected, 100);
		writer.WriteData(expected.data() + from, 100);
		expected.resize(expected.size() - 40);
		writer.Truncate(expected.size());
		REQUIRE(writer.GetFileSize() == expected.size());
		writer.Close();
		writer.Close();
		REQUIRE_FALSE(writer.handle);
	}
	REQUIRE(ReadWholeFile(fs, path) == expected);

	// a writer that appends goes on after the bytes of the file, which is not its to drop
	{
		BufferedFileWriter writer(fs, FsTestContext(), path,
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_APPEND);
		const auto from = AppendPattern(expected, BUFFER + 5);
		writer.WriteData(expected.data() + from, BUFFER + 5);
		writer.Sync();
	}
	REQUIRE(ReadWholeFile(fs, path) == expected);
	fs.RemoveFile(path);
}

TEST_CASE("A buffered file writer over a file writer writes a new file and keeps the CRC32C of its bytes",
          "[file_system]") {
	auto &fs = TestLocalFileSystem();
	constexpr idx_t BUFFER = BufferedFileWriter::DIRECT_WRITE_SIZE;
	auto path = TestCreatePath("buffered_writer_in_place.bin");
	fs.TryRemoveFile(path);
	vector<data_t> data;
	AppendPattern(data, 5 * BUFFER + 100);
	const auto crc = [&](idx_t from, idx_t to) {
		return static_cast<uint32_t>(absl::ComputeCrc32c({const_char_ptr_cast(data.data() + from), to - from}));
	};
	{
		BufferedFileWriter writer(fs, path, fs.OpenFileWriter(path));
		REQUIRE_FALSE(writer.handle);
		writer.WriteData(data.data(), 1000);
		REQUIRE(writer.Checksum() == crc(0, 1000));
		// the checksum is of the bytes since the last one, whichever way they reached the file
		writer.WriteData(data.data() + 1000, 10);
		writer.WriteData(data.data() + 1010, data.size() - 1010);
		REQUIRE(writer.Checksum() == crc(1000, data.size()));
		REQUIRE(writer.Checksum() == 0);
		REQUIRE(writer.GetTotalWritten() == data.size());
		writer.Close();
	}
	REQUIRE(ReadWholeFile(fs, path) == data);
	fs.RemoveFile(path);

	// bytes written into a window in place and bytes copied into it in bulk are checksummed together
	idx_t written = 0;
	{
		BufferedFileWriter writer(fs, path, fs.OpenFileWriter(path));
		for (const idx_t size : {idx_t(7), BUFFER - 100, idx_t(300), BUFFER / 2, idx_t(1), BUFFER - 1, idx_t(9)}) {
			writer.Write<data_t>(data[written]);
			writer.WriteData(data.data() + written + 1, size);
			written += size + 1;
		}
		REQUIRE(writer.Checksum() == crc(0, written));
		writer.Close();
	}
	data.resize(written);
	REQUIRE(ReadWholeFile(fs, path) == data);
	fs.RemoveFile(path);
}

struct CanonicalizationTest {
	CanonicalizationTest(string a_p, string b_p, string description_p)
	    : a(std::move(a_p)), b(std::move(b_p)), description(std::move(description_p)) {
	}

	string a;
	string b;
	string description;

	static void Test(const std::vector<CanonicalizationTest> &test_cases);
};

void CanonicalizationTest::Test(const std::vector<CanonicalizationTest> &test_cases) {
	auto &fs = TestLocalFileSystem();
	std::vector<string> failures;
	for (auto &test : test_cases) {
		// test canonicalization
		auto canonical_a = fs.CanonicalizePath(test.a);
		auto canonical_b = fs.CanonicalizePath(test.b);

		if (canonical_a != canonical_b) {
			failures.emplace_back(StringUtil::Format("Canonical path mismatch %s <> %s (original: %s - %s)",
			                                         canonical_a, canonical_b, test.a, test.b));
		}
		if (!fs.IsPathAbsolute(test.a)) {
			// verify absolute and relative paths resolve to the same path
			auto abs_a = fs.JoinPath(FileSystem::GetWorkingDirectory(), test.a);
			auto abs_b = fs.JoinPath(FileSystem::GetWorkingDirectory(), test.b);
			auto canonical_abs_a = fs.CanonicalizePath(abs_a);
			auto canonical_abs_b = fs.CanonicalizePath(abs_b);
			if (canonical_abs_a != canonical_abs_b) {
				failures.emplace_back(StringUtil::Format("Canonical abs path mismatch %s <> %s (original: %s - %s)",
				                                         canonical_abs_a, canonical_abs_b, test.a, test.b));
			}
			// absolute path matches relative path
			if (canonical_abs_a != canonical_a) {
				failures.emplace_back(
				    StringUtil::Format("Canonical abs - relative path mismatch %s <> %s (original: %s)",
				                       canonical_abs_a, canonical_a, test.a));
			}
			REQUIRE(1 == 1);
		}
		REQUIRE(1 == 1);
	}
	if (!failures.empty()) {
		Printer::PrintF("------------- FAILURE -------------");
		for (auto &failure : failures) {
			Printer::PrintF("%s", failure);
		}
		FAIL();
	}
}

TEST_CASE("Test path canonicalization", "[file_system]") {
	std::vector<CanonicalizationTest> test_cases;
	test_cases.emplace_back("src/./common", "src/common", "single dot removal");
	test_cases.emplace_back("src/../common", "common", "parent directory removal");
	test_cases.emplace_back("src/common/..", "src", "trailing parent removal");
	test_cases.emplace_back("./src", "src", "leading dot removal");
	test_cases.emplace_back("src/.", "src", "trailing dot removal");
	test_cases.emplace_back("src/common/../../CMakeLists.txt", "CMakeLists.txt", "multiple parent traversal");
	test_cases.emplace_back("src/./common/./CMakeLists.txt", "src/common/CMakeLists.txt", "multiple dot removal");
	test_cases.emplace_back("./././src", "src", "repeated leading dots");
	test_cases.emplace_back("src/common/../../../CMakeLists.txt", "../CMakeLists.txt", "parent beyond root (relative)");
	test_cases.emplace_back("src//common", "src/common", "double slash");
	test_cases.emplace_back("src///common", "src/common", "triple slash");
	test_cases.emplace_back("src/common/", "src/common", "trailing slash");
	test_cases.emplace_back("src/common//", "src/common", "multiple trailing slashes");
	test_cases.emplace_back(".", ".", "single dot");
	test_cases.emplace_back("..", "..", "single parent");
	test_cases.emplace_back("", "", "empty path");
	test_cases.emplace_back("/", "/", "root only");
	test_cases.emplace_back("src", "src", "simple filename");
	test_cases.emplace_back("src/./common/../CMakeLists.txt/./qux/..", "src/CMakeLists.txt", "mixed operations");
	test_cases.emplace_back("./src/../common/./CMakeLists.txt", "common/CMakeLists.txt", "leading dot with parent");
	test_cases.emplace_back("a/b/c/../../d/e/../f", "a/d/f", "interleaved parents");

#ifdef _WIN32
	auto &fs = TestLocalFileSystem();
	auto current_drive = FileSystem::GetWorkingDirectory().substr(0, 1);

	// Backslash handling
	test_cases.emplace_back("src\\common", "src/common", "backslash separator equivalant to forward slash");
	test_cases.emplace_back("src\\..\\common", "common", "parent with backslash");
	test_cases.emplace_back("src/common\\CMakeLists.txt", "src\\common\\CMakeLists.txt", "mixed separators");

	// Drive letters
	test_cases.emplace_back("C:\\src\\common", "C:\\src\\common", "absolute with drive");
	test_cases.emplace_back("C:\\src\\..\\common", "C:\\common", "parent with drive");
	test_cases.emplace_back("C:src", "src", "drive-relative path");
	test_cases.emplace_back("C:src\\..\\file", "file", "drive-relative with dots");
	test_cases.emplace_back("C:", ".", "drive-relative root");
	test_cases.emplace_back("C:\\", "\\\\?\\C:\\", "drive root");
	test_cases.emplace_back("C:\\..\\common", "C:\\common", ".. in root of known drive");
	test_cases.emplace_back("Z:file", "Z:\\file", "drive-relative in unknown drive");
	test_cases.emplace_back("Z:\\src\\..\\common", "Z:\\common", "parent with drive in non-existent drive");
	test_cases.emplace_back("Z:\\..\\common", "Z:\\common", ".. in root of unknown drive");

	// UNC paths
	test_cases.emplace_back("\\\\server\\share", "\\\\server\\share", "UNC path");
	test_cases.emplace_back("\\\\server\\share\\src\\..\\common", "\\\\server\\share\\common", "UNC with parent");

	// if the current drive is not C:
	for (auto &test_case : test_cases) {
		test_case.a = StringUtil::Replace(test_case.a, "C:", current_drive + ":");
		test_case.b = StringUtil::Replace(test_case.b, "C:", current_drive + ":");
	}
#else
	test_cases.emplace_back("//src/common", "/src/common", "leading double slash");
#endif

	CanonicalizationTest::Test(test_cases);
}

void TestCreateSymlink(const string &source, const string &target, bool directory_link) {
#ifdef TEST_HAVE_SYMLINK
	if (symlink(target.c_str(), source.c_str()) != 0) {
		perror("symlink");
		FAIL();
	}
#else
	// windows - use native APIs
	if (!CreateSymbolicLinkA(source.c_str(), target.c_str(),
	                         (directory_link ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) |
	                             SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
		std::cerr << "Error: " << GetLastError() << std::endl;
		FAIL();
	}
#endif
}

#ifdef TEST_HAVE_SYMLINK
TEST_CASE("Existence checks tell a missing path from one they cannot check", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto dir = TestCreatePath("existence_checks");
	if (fs.DirectoryExists(dir)) {
		fs.RemoveDirectory(dir);
	}
	fs.CreateDirectory(dir);
	auto file = fs.JoinPath(dir, "file");
	CreateDummyFile(file);

	REQUIRE(fs.TryFileExists(file) == FileExistence::EXISTS);
	REQUIRE(fs.TryDirectoryExists(dir) == FileExistence::EXISTS);
	REQUIRE(fs.TryFileExists(fs.JoinPath(dir, "missing")) == FileExistence::MISSING);
	REQUIRE(fs.TryFileExists(fs.JoinPath(file, "below_a_file")) == FileExistence::MISSING);
	REQUIRE(fs.TryFileExists(dir) == FileExistence::MISSING);
	REQUIRE(fs.TryDirectoryExists(file) == FileExistence::MISSING);
	REQUIRE(!fs.IsPipe(fs.JoinPath(dir, "missing")));

	auto loop = fs.JoinPath(dir, "loop");
	TestCreateSymlink(loop, "loop", false);
	ErrorData looped;
	REQUIRE(fs.TryFileExists(loop, &looped) == FileExistence::UNKNOWN);
	REQUIRE(StringUtil::Contains(looped.RawMessage(), loop));
	REQUIRE_THROWS(fs.FileExists(loop));
	REQUIRE_THROWS(fs.DirectoryExists(loop));
	REQUIRE_THROWS(fs.IsPipe(loop));

	fs.RemoveDirectory(dir);
	REQUIRE(!fs.DirectoryExists(dir));
}

TEST_CASE("Removing a file that may be missing tells whether there was one", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto dir = TestCreatePath("try_remove_file");
	if (fs.DirectoryExists(dir)) {
		fs.RemoveDirectory(dir);
	}
	fs.CreateDirectory(dir);
	auto file = fs.JoinPath(dir, "file");
	CreateDummyFile(file);

	REQUIRE(!fs.TryRemoveFile(fs.JoinPath(file, "below_a_file")));
	REQUIRE(fs.TryRemoveFile(file));
	REQUIRE(!fs.FileExists(file));
	REQUIRE(!fs.TryRemoveFile(file));

	fs.RemoveDirectory(dir);
}

TEST_CASE("Removing a directory removes its symlinks without following them", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto target = TestCreatePath("remove_symlinks_target");
	auto dir = TestCreatePath("remove_symlinks");
	for (auto &path : {target, dir}) {
		if (fs.DirectoryExists(path)) {
			fs.RemoveDirectory(path);
		}
		fs.CreateDirectory(path);
	}
	auto kept = fs.JoinPath(target, "kept");
	CreateDummyFile(kept);

	TestCreateSymlink(fs.JoinPath(dir, "directory"), fs.JoinPath(FileSystem::GetWorkingDirectory(), target), true);
	TestCreateSymlink(fs.JoinPath(dir, "dangling"), "missing", false);
	TestCreateSymlink(fs.JoinPath(dir, "loop"), "loop", false);

	fs.RemoveDirectory(dir);
	REQUIRE(!fs.DirectoryExists(dir));
	REQUIRE(fs.FileExists(kept));

	fs.RemoveDirectory(target);
}

TEST_CASE("A strict ListFiles fails where a directory or an entry cannot be read", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto root = TestCreatePath("list_files_strict");
	if (fs.DirectoryExists(root)) {
		fs.RemoveDirectory(root);
	}
	fs.CreateDirectory(root);
	auto file = fs.JoinPath(root, "file");
	CreateDummyFile(file);
	auto loop = fs.JoinPath(root, "loop");
	TestCreateSymlink(loop, "loop", false);

	vector<string> listed;
	const auto list = [&](const string &directory, bool strict, bool recursive) {
		ListFilesOptions options;
		options.strict = strict;
		options.recursive = recursive;
		listed.clear();
		return fs.ListFiles(
		    directory, [&](OpenFileInfo &info) { listed.push_back(info.path); }, options);
	};
	REQUIRE(list(root, false, false));
	REQUIRE(listed == vector<string> {"file"});
	REQUIRE_THROWS_MATCHES(list(root, true, false), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Could not stat")));
	REQUIRE_THROWS_MATCHES(list(root, true, true), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Could not stat")));

	REQUIRE(!list(loop, false, false));
	REQUIRE_THROWS_MATCHES(list(loop, true, false), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Could not list directory")));

	REQUIRE(!list(fs.JoinPath(root, "missing"), true, false));
	REQUIRE(!list(fs.JoinPath(file, "below_a_file"), true, false));

	fs.RemoveFile(loop);
	REQUIRE(list(root, true, true));
	REQUIRE(listed == vector<string> {"file"});

	fs.RemoveDirectory(root);
}

TEST_CASE("RemoveFiles removes every file it can before it reports one it cannot", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto dir = TestCreatePath("remove_files_past_a_failure");
	if (fs.DirectoryExists(dir)) {
		fs.RemoveDirectory(dir);
	}
	fs.CreateDirectory(dir);
	auto first = fs.JoinPath(dir, "first");
	auto last = fs.JoinPath(dir, "last");
	CreateDummyFile(first);
	CreateDummyFile(last);
	auto loop = fs.JoinPath(dir, "loop");
	TestCreateSymlink(loop, "loop", false);

	REQUIRE_THROWS_MATCHES(fs.RemoveFiles({first, fs.JoinPath(loop, "below_a_loop"), last}), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("below_a_loop")));
	REQUIRE(!fs.FileExists(first));
	REQUIRE(!fs.FileExists(last));

	fs.RemoveDirectory(dir);
}

TEST_CASE("A strict recursive directory removal fails with the reason when something stays", "[file_system]") {
	if (geteuid() == 0) {
		// root removes a file whatever the mode of its directory
		return;
	}
	auto &fs = TestLocalFileSystem();
	auto dir = TestCreatePath("remove_directory_strict");
	auto sub = fs.JoinPath(dir, "sub");
	if (fs.DirectoryExists(sub)) {
		REQUIRE(chmod(sub.c_str(), 0700) == 0);
	}
	if (fs.DirectoryExists(dir)) {
		fs.RemoveDirectory(dir);
	}
	fs.CreateDirectoriesRecursive(sub);
	auto file = fs.JoinPath(sub, "file");
	CreateDummyFile(file);
	REQUIRE(chmod(sub.c_str(), 0500) == 0);

	RemoveDirectoryOptions options;
	options.mode = RemoveDirectoryMode::RECURSIVE;
	REQUIRE(!fs.RemoveDirectoryExtended(dir, options));
	options.strict = true;
	try {
		fs.RemoveDirectoryExtended(dir, options);
		FAIL("the removal reported no failure");
	} catch (IOException &ex) {
		REQUIRE(StringUtil::Contains(ErrorData(ex).RawMessage(), strerror(EACCES)));
	}
	REQUIRE(fs.FileExists(file));

	REQUIRE(chmod(sub.c_str(), 0700) == 0);
	REQUIRE(!fs.RemoveDirectoryExtended(fs.JoinPath(dir, "missing"), options));
	REQUIRE(fs.RemoveDirectoryExtended(dir, options));
	REQUIRE(!fs.DirectoryExists(dir));
}
#endif

TEST_CASE("Test path canonicalization with symlinks", "[file_system]") {
	auto &fs = TestLocalFileSystem();

	TestCreateDirectory("real_dir");
	auto real_dir = TestCreatePath("real_dir");
	auto test_dir = TestDirectoryPath();
	auto fake_dir = TestCreatePath("fake_dir");
	auto real_file = fs.JoinPath(real_dir, "real_file");

	TestCreateDirectory(real_dir);
	// create a real file
	{
		DuckDB db(real_file);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl AS SELECT 42 i"));
	}
	// create symlink from fake_dir -> real_dir
	TestCreateSymlink(fake_dir, fs.JoinPath(FileSystem::GetWorkingDirectory(), real_dir), true);
	// create symlink from fake_file -> real_file
	TestCreateSymlink(fs.JoinPath(fake_dir, "fake_file"), fs.JoinPath(FileSystem::GetWorkingDirectory(), real_file),
	                  false);

	// all of these tests are in the test dir
	std::vector<CanonicalizationTest> test_cases;
	test_cases.emplace_back("fake_dir", "real_dir", "base directory");
	test_cases.emplace_back("fake_dir/file", "real_dir/file", "follow directory symlink");
	test_cases.emplace_back("fake_dir/real_file", "real_dir/real_file", "follow directory symlink for real file");
	test_cases.emplace_back("./real_dir/.././fake_dir/.//file", "real_dir/file", "follow directory symlink with dots");
	test_cases.emplace_back("fake_dir/fake_file", "real_dir/real_file", "follow file symlink");
	test_cases.emplace_back("real_dir/.././fake_dir/././fake_file", "././real_dir/././real_file",
	                        "follow file symlink with dots");

#ifndef _WIN32
	// dangling symlinks resolve to the (non-existent) file they point to
	TestCreateSymlink(fs.JoinPath(real_dir, "dangling_link"),
	                  fs.JoinPath(fs.JoinPath(FileSystem::GetWorkingDirectory(), real_dir), "missing_file"), false);
	TestCreateSymlink(fs.JoinPath(real_dir, "dangling_chain"),
	                  fs.JoinPath(fs.JoinPath(FileSystem::GetWorkingDirectory(), real_dir), "dangling_link"), false);
	test_cases.emplace_back("real_dir/dangling_link", "real_dir/missing_file", "follow dangling symlink");
	test_cases.emplace_back("fake_dir/dangling_link", "real_dir/missing_file",
	                        "follow dangling symlink in symlink dir");
	test_cases.emplace_back("real_dir/dangling_chain", "real_dir/missing_file", "follow chain of dangling symlinks");

	// nested/to_real -> real_dir, so nested/to_real/.. is the test dir, not nested
	TestCreateDirectory(TestCreatePath("nested"));
	TestCreateSymlink(fs.JoinPath(TestCreatePath("nested"), "to_real"),
	                  fs.JoinPath(FileSystem::GetWorkingDirectory(), real_dir), true);
#endif

	// prepend everything with the test dir
	for (auto &test_case : test_cases) {
		test_case.a = fs.JoinPath(test_dir, test_case.a);
		test_case.b = fs.JoinPath(test_dir, test_case.b);
	}

#ifndef _WIN32
	// joining the paths would remove the '..' before the symlink is followed, so these are written out
	auto absolute_test_dir = fs.JoinPath(FileSystem::GetWorkingDirectory(), test_dir);
	test_cases.emplace_back(absolute_test_dir + "/nested/to_real/../real_dir/real_file",
	                        absolute_test_dir + "/real_dir/real_file", "follow a symlink before the parent directory");
	test_cases.emplace_back(absolute_test_dir + "/nested/to_real/../missing_file", absolute_test_dir + "/missing_file",
	                        "follow a symlink before the parent directory of a missing file");
#endif

	CanonicalizationTest::Test(test_cases);

#ifndef _WIN32
	// a relative path is made absolute with its '..', which follow the symlink as well
	auto relative_path = test_dir + "/nested/to_real/../real_dir/real_file";
	if (!fs.IsPathAbsolute(relative_path)) {
		REQUIRE(fs.CanonicalizePath(relative_path) == fs.CanonicalizePath(absolute_test_dir + "/real_dir/real_file"));
	}
#endif
}

TEST_CASE("Test path canonicalization keeps a URI as an absolute path", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	// the local file system canonicalizes the paths of a file system that is not loaded yet
	for (auto &path : {string("s3://bucket/dir/"), string("https://blobs.duckdb.org/databases/stations.duckdb")}) {
		auto canonical = fs.CanonicalizePath(path);
		REQUIRE(StringUtil::StartsWith(canonical, StringUtil::Split(path, "://")[0] + "://"));
		REQUIRE(!StringUtil::Contains(canonical, FileSystem::GetWorkingDirectory()));
	}
}

TEST_CASE("filesystem concurrent access and deletion", "[file_system]") {
	auto &fs = TestLocalFileSystem();

	auto fname = TestCreatePath("concurrent_delete_test_file");
	const string payload = "DELETE_WHILE_OPEN_CONTENT";

	// Open first handle to create/write, then close it.
	auto write_handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
	write_handle->Write(FsTestContext(), static_cast<void *>(const_cast<char *>(payload.c_str())), payload.size(),
	                    /*location=*/0);
	write_handle->Sync();
	write_handle.reset();
	REQUIRE(fs.FileExists(fname));

	// Open second handle for reading.
	auto read_handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_READ);

	// Delete the file while the read handle is still open.
	fs.RemoveFile(fname);
	REQUIRE(!fs.FileExists(fname));

	// Reading from the already-open read handle should still return the content.
	string read_back(payload.size(), '\0');
	read_handle->Read(FsTestContext(), static_cast<void *>(const_cast<char *>(read_back.data())), payload.size(),
	                  /*location=*/0);
	REQUIRE(read_back == payload);

	// Close the remaining handle; the file should not exist.
	read_handle.reset();
	REQUIRE(!fs.FileExists(fname));
}

TEST_CASE("Moving over an open file preserves existing handles", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto source = TestCreatePath("move_over_open_file_source");
	auto target = TestCreatePath("move_over_open_file_target");
	const vector<char> source_data {'s', 'o', 'u', 'r', 'c', 'e'};
	const vector<char> target_data {'t', 'a', 'r', 'g', 'e', 't'};

	auto write = [&](const string &path, vector<char> data) {
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		handle->Write(data.data(), data.size());
	};
	auto read = [](FileHandle &handle, idx_t size) {
		vector<char> data(size);
		handle.Read(data.data(), data.size());
		return data;
	};

	fs.TryRemoveFile(source);
	fs.TryRemoveFile(target);
	write(source, source_data);
	write(target, target_data);

	auto open_target = fs.OpenFile(target, FileFlags::FILE_FLAGS_READ);
	fs.MoveFile(source, target);

	REQUIRE(!fs.FileExists(source));
	REQUIRE(fs.FileExists(target));
	REQUIRE(read(*open_target, target_data.size()) == target_data);
	REQUIRE(read(*fs.OpenFile(target, FileFlags::FILE_FLAGS_READ), source_data.size()) == source_data);

	open_target.reset();
	fs.RemoveFile(target);
}

TEST_CASE("exclusive create fails when the file exists", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto fname = TestCreatePath("exclusive_create_test_file");
	for (auto create_flag : {FileFlags::FILE_FLAGS_FILE_CREATE, FileFlags::FILE_FLAGS_FILE_CREATE_NEW}) {
		for (auto null_if_exists : {false, true}) {
			CAPTURE(create_flag.GetFlagsInternal(), null_if_exists);
			fs.TryRemoveFile(fname);
			auto flags = FileFlags::FILE_FLAGS_WRITE | create_flag | FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE;
			if (null_if_exists) {
				flags |= FileFlags::FILE_FLAGS_NULL_IF_EXISTS;
			}

			// Both creation modes must succeed on a new path, including with NULL_IF_EXISTS.
			string payload = "EXCLUSIVE_CREATE_ORIGINAL_CONTENT";
			auto handle = fs.OpenFile(fname, flags);
			REQUIRE(handle != nullptr);
			handle->Write(FsTestContext(), payload.data(), payload.size(), 0);
			handle->Sync();
			handle.reset();
			REQUIRE(fs.FileExists(fname));

			if (null_if_exists) {
				REQUIRE(fs.OpenFile(fname, flags) == nullptr);
			} else {
				REQUIRE_THROWS_WITH(fs.OpenFile(fname, flags), Catch::Contains("Cannot open file"));
			}

			// A collision must not truncate or alter the existing file.
			string read_back(payload.size(), '\0');
			auto read_handle = fs.OpenFile(fname, FileFlags::FILE_FLAGS_READ);
			REQUIRE(read_handle->GetFileSize() == payload.size());
			read_handle->Read(FsTestContext(), read_back.data(), read_back.size(), 0);
			REQUIRE(read_back == payload);
			read_handle.reset();

			// A regular file cannot be a parent directory; NULL_IF_EXISTS must not hide this error.
			REQUIRE_THROWS_WITH(fs.OpenFile(fs.JoinPath(fname, "child"), flags), Catch::Contains("Cannot open file"));

			auto reopen = fs.OpenFile(fname, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
			REQUIRE(reopen != nullptr);
			reopen.reset();

			fs.RemoveFile(fname);
			REQUIRE(!fs.FileExists(fname));
		}
	}
}

// ------------------------------------------------------------------------------------------------
// Path struct tests
// ------------------------------------------------------------------------------------------------

TEST_CASE("Path parses and correctly structures fields", "[file_system]") {
	Path output;

	SECTION("local files") {
		output = Path::FromString("a/b");
		CHECK(output.GetScheme() == "");
		CHECK(output.GetAuthority() == "");
		CHECK(output.GetAnchor() == "");
		CHECK(output.IsAbsolute() == false);
		CHECK(output.GetPath() == "a/b");

		output = Path::FromString("/..////a/./b/../c");
		CHECK(output.GetScheme() == "");
		CHECK(output.GetAuthority() == "");
		CHECK(output.GetAnchor() == "/");
		CHECK(output.GetPath() == "a/c");
		CHECK(output.IsAbsolute() == true);
	}

	SECTION("file schemes") {
		output = Path::FromString("file:/a/b");
		CHECK(output.GetScheme() == "file:");
		CHECK(output.GetAuthority() == "");
		CHECK(output.GetAnchor() == "/");
		CHECK(output.IsAbsolute() == true);
		CHECK(output.GetPath() == "a/b");

		output = Path::FromString("file://localhost/a/b");
		CHECK(output.GetScheme() == "file://");
		CHECK(output.GetAuthority() == "localhost");
		CHECK(output.GetAnchor() == "/");
		CHECK(output.IsAbsolute() == true);
		CHECK(output.GetPath() == "a/b");

		output = Path::FromString("file:///a/b");
		CHECK(output.GetScheme() == "file://");
		CHECK(output.GetAuthority() == "");
		CHECK(output.GetAnchor() == "/");
		CHECK(output.IsAbsolute() == true);
		CHECK(output.GetPath() == "a/b");

		output = Path::FromString("file://LOCALHOST/a/b");
		CHECK(output.GetScheme() == "file://");
		CHECK(output.GetAuthority() == "LOCALHOST");
		CHECK(output.GetAnchor() == "/");
		CHECK(output.GetPath() == "a/b");

#if defined(_WIN32)
		output = Path::FromString(R"(c:..\foo)");
		CHECK(output.GetScheme() == "");
		CHECK(output.GetAuthority() == "");
		CHECK(output.GetAnchor() == "C:");
		CHECK(output.IsAbsolute() == false);
		CHECK(output.GetPath() == R"(..\foo)");

		output = Path::FromString(R"(c:\..\foo)");
		CHECK(output.GetScheme() == "");
		CHECK(output.GetAuthority() == "");
		CHECK(output.GetAnchor() == R"(C:\)");
		CHECK(output.IsAbsolute() == true);
		CHECK(output.GetPath() == "foo");
#endif
	}

	SECTION("URI schemes") {
		output = Path::FromString("az://container/b/c");
		CHECK(output.GetScheme() == "az://");
		CHECK(output.GetAuthority() == "container");
		CHECK(output.GetAnchor() == "/");
		CHECK(output.IsAbsolute());
		CHECK(output.GetPath() == "b/c");
	}

#if defined(_WIN32)
	SECTION("UNC schemes") {
		output = Path::FromString(R"(\\foo\bar)");
		CHECK(output.GetScheme() == R"(\\)");
		CHECK(output.GetAuthority() == R"(foo\bar)");
		CHECK(output.GetAnchor() == R"(\)");
		CHECK(output.GetPath().empty());

		CHECK_THROWS(Path::FromString(R"(\\\\ab)"));
		CHECK_THROWS(Path::FromString(R"(\\foo\)"));
		CHECK_THROWS(Path::FromString(R"(\\foo\\)"));
	}
#endif
}

TEST_CASE("Path::FromString/ToString round-trips", "[file_system]") {
	using std::make_tuple;

	enum ResultType { ERR = false, OK_ = true };

	ResultType return_exp;
	std::string input;
	std::string output_exp;

	// L() converts / to the local separator (mirrors playground L helper)
	auto L = [](const string &path) {
		string out(path);
#ifdef _WIN32
		for (size_t pos = 0; (pos = out.find('/', pos)) != string::npos; pos++) {
			out[pos] = '\\';
		}
#endif
		return out;
	};

	// clang-format off
	SECTION("local files") {
		std::tie(return_exp, input, output_exp) = GENERATE(table<ResultType, std::string, std::string>({
		    make_tuple(OK_, "",         "."),
		    make_tuple(OK_, "a",        "a"),
		    make_tuple(OK_, "a/b",      "a/b"),
		    make_tuple(OK_, ".",        "."),
		    make_tuple(OK_, "..",       ".."),
		    make_tuple(OK_, "/",        "/"),
		    make_tuple(OK_, "/a",       "/a"),
		    make_tuple(OK_, "/a/b",     "/a/b"),
		    make_tuple(OK_, "/a/b/",    "/a/b/"),

		    // backslash ok separator on all platforms; confirm output sep = first sep in input
		    make_tuple(OK_, R"(a\b)",             "a/b"),
		    make_tuple(OK_, R"(/a\b\c)",          "/a/b/c"),
		    make_tuple(OK_, R"(/data\csv\*.csv)", "/data/csv/*.csv"),

		    make_tuple(OK_, "foo/bar://baz",  "foo/bar:/baz"),
		    make_tuple(OK_, "/foo/bar://baz", "/foo/bar:/baz"),
		}));
	}

#if defined(_WIN32)
	SECTION("local files (windows drive)") {
		std::tie(return_exp, input, output_exp) = GENERATE(table<ResultType, std::string, std::string>({
		    make_tuple(OK_, "C:",   "C:"),
		    make_tuple(OK_, "c:b",  "C:b"),
		    make_tuple(OK_, "c:/b", "C:/b"),
		}));
	}
#endif

	SECTION("file schemes") {
		std::tie(return_exp, input, output_exp) = GENERATE(table<ResultType, std::string, std::string>({
		    make_tuple(OK_, "file:/",       "file:/"),
		    make_tuple(OK_, "file:/a",      "file:/a"),
		    make_tuple(OK_, "file:/a/b",    "file:/a/b"),

		    make_tuple(OK_, "file://localhost",     "file://localhost/"),
		    make_tuple(OK_, "file://localhost/",    "file://localhost/"),
		    make_tuple(OK_, "file://localhost/a",   "file://localhost/a"),
		    make_tuple(OK_, "file://localhost/a/b", "file://localhost/a/b"),

		    make_tuple(ERR, "file://otherhost/a/b", ""),
		    make_tuple(ERR, "file://otherhost",     ""),
		    make_tuple(ERR, "file://",              ""),

		    make_tuple(OK_, "file:///",     "file:///"),
		    make_tuple(OK_, "file:///a",    "file:///a"),
		    make_tuple(OK_, "file:///a/b",  "file:///a/b"),
		}));
	}

#if defined(_WIN32)
	SECTION("file schemes (windows drive)") {
		std::tie(return_exp, input, output_exp) = GENERATE(table<ResultType, std::string, std::string>({
		    make_tuple(OK_, "file:/c:/b",               "file:/C:/b"),
		    make_tuple(OK_, "file://localhost/c://b",   "file://localhost/C:/b"),
		    make_tuple(OK_, "file:///c:///b",           "file:///C:/b"),
		    make_tuple(OK_, "file://localhost//c://b",  "file://localhost/c:/b"),
		    make_tuple(OK_, "file://localhost/c://localhost/b", "file://localhost/C:/localhost/b"),
		}));
	}
#endif

	SECTION("URI schemes") {
		std::tie(return_exp, input, output_exp) = GENERATE(table<ResultType, std::string, std::string>({
		    make_tuple(OK_, "S3://bucket/bar/baz",     "s3://bucket/bar/baz"),
		    make_tuple(OK_, "s3://bucket/bar/baz",     "s3://bucket/bar/baz"),
		    make_tuple(OK_, "s3://bucket/bar/../baz",  "s3://bucket/baz"),
		    make_tuple(OK_, "s3://bucket/..",          "s3://bucket/"),
		    make_tuple(OK_, "s3://bucket/../..",       "s3://bucket/"),
		    make_tuple(OK_, "s3://bucket/c:/B/",       "s3://bucket/c:/B/"),
		}));
	}
	// clang-format on

	CAPTURE(input);
	if (return_exp == OK_) {
		CHECK(L(Path::FromString(input).ToString()) == L(output_exp));
	} else {
		CHECK_THROWS(Path::FromString(input).ToString());
	}
}

TEST_CASE("Path::JoinPath table-based tests", "[file_system]") {
	using std::make_tuple;

	enum ResultType { ERR = false, OK_ = true };

	ResultType return_exp;
	std::string lhs, rhs, joined_exp;

	auto L = [](const string &path) {
		string out(path);
#ifdef _WIN32
		for (size_t pos = 0; (pos = out.find('/', pos)) != string::npos; pos++) {
			out[pos] = '\\';
		}
#endif
		return out;
	};

	auto do_join = [](const string &a, const string &b) {
		return Path::FromString(a).Join(b).ToString();
	};

	// clang-format off
	SECTION("local files") {
		std::tie(return_exp, lhs, rhs, joined_exp) = GENERATE(table<ResultType, std::string, std::string, std::string>({
		    make_tuple(OK_, "",   "",  "."),
		    make_tuple(OK_, "",   ".", "."),
		    make_tuple(OK_, ".",  "",  "."),
		    make_tuple(OK_, ".",  ".", "."),
		    make_tuple(OK_, "",   "a", "a"),
		    make_tuple(OK_, "a",  "",  "a"),
		    make_tuple(OK_, "a",  "b", "a/b"),
		    make_tuple(OK_, "/.", ".", "/"),
		    make_tuple(OK_, "/",  "a", "/a"),
		    make_tuple(OK_, "/a", "",  "/a"),
		    make_tuple(OK_, "/a", "b", "/a/b"),

		    // abs path sub-path helper
		    make_tuple(OK_, "/",  "/a",     "/a"),
		    make_tuple(OK_, "/",  "/a/b/c", "/a/b/c"),
		    make_tuple(OK_, "/a", "/a",     "/a"),
		    make_tuple(OK_, "/a", "/a/b",   "/a/b"),

		    // abs path fails
		    make_tuple(ERR, "/a", "/",  ""),
		    make_tuple(ERR, "/a", "/b", ""),

		    // extra slashes
		    make_tuple(OK_, "dir//sub/", "./file",      "dir/sub/file"),
		    make_tuple(OK_, "dir/sub", "../sibling",    "dir/sibling"),
		    make_tuple(OK_, "dir///", "nested///child", "dir/nested/child"),

		    // single & double dots
		    make_tuple(OK_, "/", "./..",         "/"),
		    make_tuple(OK_, "", "./..",          ".."),
		    make_tuple(OK_, "..", "a/..",        ".."),
		    make_tuple(OK_, "..", "../a",        "../../a"),
		    make_tuple(OK_, "./..", "./..",      "../.."),
		    make_tuple(OK_, "a/bar", "..",       "a"),
		    make_tuple(OK_, "a/bar", "../..",    "."),
		    make_tuple(OK_, "a/bar", "../../..", ".."),

		    make_tuple(OK_, "./a/././b/./", "././c/././", "a/b/c/"),

		    make_tuple(OK_, "dir/sub/..", "sibling",        "dir/sibling"),
		    make_tuple(OK_, "./dir/sub/..", "sibling",      "dir/sibling"),
		    make_tuple(OK_, "./dir/sub/./..", "sibling",    "dir/sibling"),
		    make_tuple(OK_, "dir/..", "../..",              "../.."),
		    make_tuple(OK_, "/usr/local", "../..",          "/"),
		    make_tuple(OK_, "/", "usr/local",               "/usr/local"),
		    make_tuple(OK_, "/usr/local", "../../..",       "/"),

		    make_tuple(ERR, "dir", "/abs/path", ""),
		    make_tuple(ERR, "/fo",  "/foobar",  ""),

		    // scheme-like token embedded after leading slash is treated as path, not scheme
		    make_tuple(OK_, "/foo/proto://bar", "a", "/foo/proto:/bar/a"),
		}));
	}

	SECTION("file and URI schemes") {
		std::tie(return_exp, lhs, rhs, joined_exp) = GENERATE(table<ResultType, std::string, std::string, std::string>({
		    make_tuple(OK_, "file:/", "",                   "file:/"),
		    make_tuple(OK_, "file:/", "../..",              "file:/"),
		    make_tuple(OK_, "file:/", "bin",                "file:/bin"),
		    make_tuple(OK_, "file:/usr", "",                "file:/usr"),
		    make_tuple(OK_, "file:/usr", "bin",             "file:/usr/bin"),
		    make_tuple(OK_, "file:/usr/local", "../bin",    "file:/usr/bin"),

		    make_tuple(OK_, "file://localhost/usr", "../bin",       "file://localhost/bin"),
		    make_tuple(OK_, "file://localhost/usr/local", "../bin", "file://localhost/usr/bin"),
		    make_tuple(OK_, "file:///usr/local", "../bin",          "file:///usr/bin"),

		    make_tuple(OK_, "s3://host", "bar/baz", "s3://host/bar/baz"),
		    make_tuple(OK_, "s3://host", "..",      "s3://host/"),
		    make_tuple(OK_, "s3://host", "../..",   "s3://host/"),

		    make_tuple(ERR, "/usr/local", "/var/log",   ""),
		    make_tuple(ERR, "s3://foo", "/foo/bar/baz", ""),
		    make_tuple(ERR, "s3://foo", "az://foo",     ""),

		    make_tuple(ERR, "s3://b/foo",      "s3://b/foobar",       ""),
		    make_tuple(ERR, "s3://BUCKET/foo", "s3://bucket/foo/bar", ""),
		    make_tuple(ERR, "s3://bucket/FOO", "s3://bucket/foo/bar", ""),

		    // sub-path joins
		    make_tuple(OK_, "file:/usr",             "file:/usr/local",            "file:/usr/local"),
		    make_tuple(OK_, "file://localhost/usr",  "file://localhost/usr/local", "file://localhost/usr/local"),
		    make_tuple(OK_, "file:///usr",           "file:///usr/local",          "file:///usr/local"),
		    make_tuple(OK_, "s3://bucket/a",         "s3://bucket/a/b",            "s3://bucket/a/b"),
		    make_tuple(OK_, "s3://bucket/a",         "s3://bucket/a",              "s3://bucket/a"),
		    // scheme normalized to lowercase (RFC 3986)
		    make_tuple(OK_, "S3://bucket/a",         "s3://bucket/a/b",            "s3://bucket/a/b"),
		}));
	}

#if defined(_WIN32)
	SECTION("windows files and schemes") {
		std::tie(return_exp, lhs, rhs, joined_exp) = GENERATE(table<ResultType, std::string, std::string, std::string>({
		    make_tuple(OK_, R"(C:\)", R"(..)",              R"(C:\)"),
		    make_tuple(OK_, R"(C:\)", R"(..\..)",           R"(C:\)"),
		    make_tuple(OK_, R"(C:\)", "system32",           R"(C:\system32)"),

		    make_tuple(OK_, "C:", "system32",               "C:system32"),
		    make_tuple(OK_, "C:relpath", "sub",             R"(C:relpath\sub)"),
		    make_tuple(OK_, "C:relpath", R"(..\sib)",       "C:sib"),

		    make_tuple(ERR, R"(C:\foo)", R"(D:\bar)",       ""),
		    make_tuple(ERR, R"(C:\foo)", R"(D:bar)",        ""),
		    make_tuple(ERR, R"(C:foo)", R"(D:bar)",         ""),
		    make_tuple(ERR, R"(C:\foo)", R"(D:\foo\bar)",   ""),

		    // extended UNC variants
		    make_tuple(OK_, R"(\\server\share)", R"(sub)",              R"(\\server\share\sub)"),
		    make_tuple(OK_, R"(\\?\UNC\server\share)", R"(sub\.\dir)",  R"(\\?\UNC\server\share\sub\dir)"),
		    make_tuple(OK_, R"(\\?\c:\sub)", R"(dir)",                  R"(\\?\C:\sub\dir)"),

		    // '..' dropping at front of abs path
		    make_tuple(OK_, R"(\\server\share)", R"(..\sibling)", R"(\\server\share\sibling)"),

		    // case-insensitive path prefix
		    make_tuple(OK_, R"(C:\FOO)",  R"(C:\foo\bar)",  R"(C:\foo\bar)"),
		    make_tuple(OK_, "C:/FOO",     "C:/foo/bar",     "C:/foo/bar"),

		    // case-insensitive UNC authority
		    make_tuple(OK_, R"(\\Server\Share\foo)",  R"(\\server\share\foo\bar)",  R"(\\Server\Share\foo\bar)"),
		}));
	}
#endif
	// clang-format on

	CAPTURE(lhs, rhs);
	if (return_exp == OK_) {
		CHECK(L(do_join(lhs, rhs)) == L(joined_exp));
	} else {
		CHECK_THROWS(do_join(lhs, rhs));
	}
}

TEST_CASE("Path attributes", "[file_system]") {
	using std::make_tuple;

	auto L = [](const string &path) {
		string out(path);
#ifdef _WIN32
		for (size_t pos = 0; (pos = out.find('/', pos)) != string::npos; pos++) {
			out[pos] = '\\';
		}
#endif
		return out;
	};

	std::string input;

	SECTION("IsAbsolute + IsLocal") {
		bool is_absolute_exp = false;
		bool is_local_exp = false;
		enum AbsType { REL = false, ABS = true };
		enum LocalTypeType { REMOTE = false, LOCAL_ = true };

		// clang-format off
		SECTION("posix and URI") {
			std::tie(input, is_absolute_exp, is_local_exp) = GENERATE(table<std::string, bool, bool>({
			    make_tuple("",                    REL, LOCAL_),
			    make_tuple("a/b",                 REL, LOCAL_),
			    make_tuple("/",                   ABS, LOCAL_),
			    make_tuple("/a/b",                ABS, LOCAL_),
			    make_tuple("file:/a/b",           ABS, LOCAL_),
			    make_tuple("file:///a/b",         ABS, LOCAL_),
			    make_tuple("s3://bucket/foo",     ABS, REMOTE),
			    make_tuple("az://container/foo",  ABS, REMOTE),
			    make_tuple("http://host/path",    ABS, REMOTE),
			}));
		}
#if defined(_WIN32)
		SECTION("windows") {
			std::tie(input, is_absolute_exp, is_local_exp) = GENERATE(table<std::string, bool, bool>({
			    make_tuple(R"(C:\foo)",          ABS, LOCAL_),
			    make_tuple(R"(C:foo)",           REL, LOCAL_),
			    make_tuple(R"(\\server\share)",  ABS, REMOTE),
			    make_tuple(R"(\\?\C:\foo)",      ABS, LOCAL_),
			}));
		}
#endif
		// clang-format on

		CAPTURE(input);
		auto p = Path::FromString(input);
		CHECK(p.IsAbsolute() == is_absolute_exp);
		CHECK(p.IsLocal() == is_local_exp);
	}

	SECTION("HasTrailingSeparator") {
		bool exp = false;

		// clang-format off
		SECTION("posix and URI") {
			std::tie(input, exp) = GENERATE(table<std::string, bool>({
			    make_tuple("",           false),
			    make_tuple("foo/bar",    false),
			    make_tuple("foo/bar/",   true),
			    make_tuple("/",          true),
			    make_tuple("/a/b",       false),
			    make_tuple("/a/b/",      true),
			    make_tuple("s3://b/p",   false),
			    make_tuple("s3://b/p/",  true),
			}));
		}
#if defined(_WIN32)
		SECTION("windows") {
			std::tie(input, exp) = GENERATE(table<std::string, bool>({
			    make_tuple("C:/",        true),
			    make_tuple("C:/foo",     false),
			    make_tuple("C:/foo/",    true),
			    make_tuple(R"(C:\)",     true),
			    make_tuple(R"(C:\foo)",  false),
			    make_tuple(R"(C:\foo\)", true),
			}));
		}
#endif

		CAPTURE(input);
		CHECK(Path::FromString(input).HasTrailingSeparator() == exp);
	}

	SECTION("trailing separator ToString") {
		// bare anchor: anchor already ends with sep, no double-emit
		CHECK(L(Path::FromString("/").ToString()) 				== L("/"));
		CHECK(L(Path::FromString("/foo/bar/").ToString()) 		== L("/foo/bar/"));
		CHECK(L(Path::FromString("/foo/bar").ToString()) 		== L("/foo/bar"));
		CHECK(Path::FromString("s3://bucket/a/b/").ToString() 	== "s3://bucket/a/b/");
#if defined(_WIN32)
		CHECK(Path::FromString("C:/").ToString() 				== "C:/");
		CHECK(L(Path::FromString("C:/foo/").ToString()) 		== L("C:/foo/"));
#endif
	}

	SECTION("trailing separator Join") {
		CHECK(Path::FromString("a/b").Join("c/").HasTrailingSeparator() == true);
		CHECK(Path::FromString("a/b").Join("c").HasTrailingSeparator()  == false);
		CHECK(L(Path::FromString("a/b/").Join("c/").ToString()) == L("a/b/c/"));
		CHECK(L(Path::FromString("a/b/").Join("c").ToString())  == L("a/b/c"));
	}

	SECTION("GetTrailingSeparator") {
		// has segments + trailing sep → string(1, separator)
		CHECK(Path::FromString("/foo/bar/").GetTrailingSeparator()  == "/");
		CHECK(Path::FromString("foo/bar/").GetTrailingSeparator()   == "/");
		CHECK(Path::FromString("s3://b/p/").GetTrailingSeparator()  == "/");
		// has segments, no trailing sep → ""
		CHECK(Path::FromString("/foo/bar").GetTrailingSeparator()   == "");
		CHECK(Path::FromString("foo/bar").GetTrailingSeparator()    == "");
		CHECK(Path::FromString("s3://b/p").GetTrailingSeparator()   == "");
		// no segments (bare anchors): anchor already ends with sep, no double-emit
		CHECK(Path::FromString("/").GetTrailingSeparator()          == "");
		CHECK(Path::FromString("").GetTrailingSeparator()           == "");
		CHECK(Path::FromString("s3://b/").GetTrailingSeparator()    == "");
#if defined(_WIN32)
		CHECK(L(Path::FromString(R"(C:\foo\)").GetTrailingSeparator()) == L("/"));
		CHECK(Path::FromString(R"(C:\)").GetTrailingSeparator()        == "");  // no segments
#endif
	}
	// clang-format on
}

TEST_CASE("Path one-off tests", "[file_system]") {
	// confirm that Join("..") and Parent() behaviors are identical in corner case
	auto dotdot = Path::FromString("..");
	CHECK(dotdot.Parent().ToString() == "../..");
	CHECK(dotdot.Join("..").ToString() == "../..");

	auto dotdot_a = Path::FromString("../a");
	CHECK(dotdot_a.Parent().ToString() == "..");
	CHECK(dotdot_a.Join("..").ToString() == "..");

	CHECK(Path::FromString("a").Join("b").ToString() == "a/b");
	CHECK(Path::FromString("a").Join("b", "c").ToString() == "a/b/c");
	CHECK(Path::FromString("a").Join("b", "c", "d").ToString() == "a/b/c/d");

	CHECK(Path::FromString("a").Join(std::vector<string>()).ToString() == "a");
	CHECK(Path::FromString("a").Join(std::vector<string>({"b"})).ToString() == "a/b");
	CHECK(Path::FromString("a").Join(std::vector<string>({"b", "c"})).ToString() == "a/b/c");
}

TEST_CASE("Path::FromString parses only the bytes of its view", "[file_system]") {
	const string text = "s3://bucket/a/b and more/";
	const auto remote = Path::FromString(std::string_view(text).substr(0, 15));
	CHECK(remote.ToString() == "s3://bucket/a/b");
	CHECK(remote.IsRemote());
	CHECK_FALSE(remote.HasTrailingSeparator());

	const string local = "/x/y/../z/tail";
	CHECK(Path::FromString(std::string_view(local).substr(0, 9)).ToString() == "/x/z");
}

#ifdef _WIN32
TEST_CASE("Check path canonicalization on Windows", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	auto canonical_work_dir = fs.CanonicalizePath(FileSystem::GetWorkingDirectory());
	// check that long path prefix "\\?\" or "\\?\UNC\" is not present
	REQUIRE(!StringUtil::StartsWith(canonical_work_dir, "\\\\"));
}

char GenChar(idx_t i) {
	char idx = static_cast<char>(i % 26);
	return idx + 'a';
}

string GenPath(idx_t len) {
	string res;
	idx_t i = 0;
	while (res.length() < len) {
		if (i > 0 && i % 16 == 0) {
			res.push_back('\\');
		} else {
			res.push_back(GenChar(i));
		}
		i++;
	}
	REQUIRE(res.length() == len);
	return res;
}

string GenString(idx_t len) {
	string res;
	idx_t i = 0;
	while (res.length() < len) {
		res.push_back(GenChar(i));
		i++;
	}
	REQUIRE(res.length() == len);
	return res;
}

TEST_CASE("Test long paths on Windows", "[file_system]") {
	idx_t max_dir_path_len = 247;
	idx_t work_dir_path_len = 240;

	auto &fs = TestLocalFileSystem();
	string cwd = FileSystem::GetWorkingDirectory();
	string test_dir = TestDirectoryPath();
	test_dir = fs.JoinPath(test_dir, "test_long_path");
	test_dir = fs.JoinPath(cwd, test_dir);
	REQUIRE(test_dir.length() < max_dir_path_len - 1);
	fs.CreateDirectory(test_dir);

	string work_dir = fs.JoinPath(test_dir, GenPath(work_dir_path_len - test_dir.length() - 1));
	REQUIRE(work_dir.length() == work_dir_path_len);
	fs.CreateDirectoriesRecursive(work_dir);
	REQUIRE(fs.DirectoryExists(work_dir));

	std::vector<char> test_buf = {'f', 'o', 'o'};

	// create/remove files
	for (idx_t i = 1; i < 32; i++) {
		string name = "f_" + GenString(i);
		string path = fs.JoinPath(work_dir, name);
		auto fd = fs.OpenFile(path, FileFlags::FILE_FLAGS_FILE_CREATE_NEW | FileFlags::FILE_FLAGS_WRITE);
		fd->Write(test_buf.data(), test_buf.size());
		fd->Close();
		REQUIRE(fs.FileExists(path));
		fs.RemoveFile(path);
		REQUIRE(!fs.FileExists(path));
	}

	// create/remove directories
	for (idx_t i = 1; i < 32; i++) {
		string name = "d_" + GenString(i);
		string path = fs.JoinPath(work_dir, name);
		fs.CreateDirectory(path);
		REQUIRE(fs.DirectoryExists(path));
		fs.RemoveDirectory(path);
		REQUIRE(!fs.DirectoryExists(path));
	}

	// move file
	string src_path = fs.JoinPath(work_dir, "move_src_" + GenString(32));
	{
		auto fd = fs.OpenFile(src_path, FileFlags::FILE_FLAGS_FILE_CREATE_NEW | FileFlags::FILE_FLAGS_WRITE);
		fd->Write(test_buf.data(), test_buf.size());
		fd->Close();
	}
	REQUIRE(fs.FileExists(src_path));
	string dest_path = fs.JoinPath(work_dir, "move_dest_" + GenString(32));
	fs.MoveFile(src_path, dest_path);
	REQUIRE(!fs.FileExists(src_path));
	REQUIRE(fs.FileExists(dest_path));
	{
		auto fd = fs.OpenFile(dest_path, FileFlags::FILE_FLAGS_READ);
		std::vector<char> buf;
		buf.resize(3);
		auto read = fd->Read(buf.data(), buf.size());
		fd->Close();
		REQUIRE(read == 3);
		REQUIRE(std::string(buf.data(), buf.size()) == "foo");
	}

	// non-clean paths
	{
		string long_dir = fs.JoinPath(work_dir, "long_dir_" + GenString(32));
		fs.CreateDirectory(long_dir);
		REQUIRE(fs.DirectoryExists(long_dir));
		string dir1 = long_dir + "/dir1";
		string dir2 = long_dir + "/dir1/.//..\\dir2";
		string dir2_clean = fs.JoinPath(long_dir, "dir2");
		string file1 = dir2 + "/file1";
		fs.CreateDirectory(dir1);
		REQUIRE(fs.DirectoryExists(dir1));
		fs.CreateDirectory(dir2);
		REQUIRE(fs.DirectoryExists(dir2));
		REQUIRE(fs.DirectoryExists(dir2_clean));
		auto fd = fs.OpenFile(file1, FileFlags::FILE_FLAGS_FILE_CREATE_NEW | FileFlags::FILE_FLAGS_WRITE);
		fd->Write(test_buf.data(), test_buf.size());
		fd->Close();
		REQUIRE(fs.FileExists(file1));
	}

	// pre-existing prefix
	{
		string name = "prefix_dir_" + GenString(32);
		string path = fs.JoinPath(work_dir, name);
		string prefixed = "\\\\?\\" + path;
		fs.CreateDirectory(prefixed);
		REQUIRE(fs.DirectoryExists(prefixed));
		REQUIRE(fs.DirectoryExists(path));
	}

	// cleaning up, as not all tools can remove long dirs
	fs.RemoveDirectory(work_dir);
}
#endif // _WIN32

TEST_CASE("compression filesystem registration and lookup", "[file_system]") {
	// Create a local file which pretends to be fake-compressed.
	auto filepath = TestCreatePath("fake_compression_file.compress");
	auto &fs = TestLocalFileSystem();
	{
		const string payload = "CREATE_COMPRESSED_FILE";
		auto write_handle = fs.OpenFile(filepath, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		write_handle->Write(FsTestContext(), static_cast<void *>(const_cast<char *>(payload.c_str())), payload.size(),
		                    0);
		write_handle->Sync();
	}

	VirtualFileSystem vfs;
	vfs.RegisterCompressionFilesystem(make_uniq<FakeCompressFileSystem>());

	// Auto-detection matches the fake compression filesystem based on the file name.
	FileOpenFlags flags = FileOpenFlags::FILE_FLAGS_READ;
	flags.SetCompression(FileCompressionType::AUTO_DETECT);
	auto file_handle = vfs.OpenFile(FsTestContext(), OpenFileInfo(filepath), flags);

	// Downcast to make sure compressed file handle is created.
	REQUIRE(file_handle != nullptr);
	auto &compressed_file_handle = file_handle->Cast<FakeCompressFileHandle>();
	REQUIRE(compressed_file_handle.internal_file_handle != nullptr);
	file_handle.reset();

	// Explicitly requesting the registered compression type works as well.
	flags.SetCompression(FileCompressionType("fake_compress"));
	file_handle = vfs.OpenFile(FsTestContext(), OpenFileInfo(filepath), flags);
	REQUIRE(file_handle != nullptr);
	REQUIRE(file_handle->Cast<FakeCompressFileHandle>().internal_file_handle != nullptr);
	file_handle.reset();

	// Explicitly requesting a compression type that has not been registered throws.
	flags.SetCompression(FileCompressionType("nonexistent_compress"));
	REQUIRE_THROWS(vfs.OpenFile(FsTestContext(), OpenFileInfo(filepath), flags));

	fs.RemoveFile(filepath);
}

TEST_CASE("JoinPath keeps a remote URL's query string at the end of the path", "[file_system]") {
	LocalFileSystem fs;
	// A query string rides at the end, not buried before the appended segment.
	REQUIRE(fs.JoinPath("s3://bucket/dir?s3_sse_c_key=abc", "file.parquet") ==
	        "s3://bucket/dir/file.parquet?s3_sse_c_key=abc");
	// Nested appends (a hive directory, then the file) keep it at the end -- the partitioned COPY case.
	auto hive_dir = fs.JoinPath("s3://bucket/dir?s3_sse_c_key=abc", "part=7");
	REQUIRE(hive_dir == "s3://bucket/dir/part=7?s3_sse_c_key=abc");
	REQUIRE(fs.JoinPath(hive_dir, "data_0.parquet") == "s3://bucket/dir/part=7/data_0.parquet?s3_sse_c_key=abc");
	// A URL without a query is unchanged.
	REQUIRE(fs.JoinPath("s3://bucket/dir", "file.parquet") == "s3://bucket/dir/file.parquet");
	// A '?' in a plain (non-URL) path is a literal character, not a query delimiter.
	REQUIRE(fs.JoinPath("/tmp/weird?name", "file.parquet") == "/tmp/weird?name/file.parquet");
}

TEST_CASE("JoinPath of a name onto a path gives what parsing both gives, normalized or not", "[file_system]") {
	LocalFileSystem fs;
	const auto parsed = [](const string &a, const string &b) {
		return Path::FromString(a).Join(b).ToString();
	};
	for (const string a :
	     {"/",       "/a",        "/a/b",       "/a/b/",       "a",          "a/b",       "a/b/",
	      "s3://b",  "s3://b/",   "s3://b/dir", "s3://b/d/s/", "memory://i", "az://c/d",  "/a/.hidden",
	      "/a/...",  "~/.duckdb", "",           ".",           "..",         "/a//b",     "/a/./b",
	      "/a/../b", "a/b//",     "S3://b/dir", "s3:///dir",   "s3://",      "file:/a/b", "file:///a/b",
	      "/a\\b",   "x://y/z",   "/a://b",     "./a",         "../a",       "/a/..",     "/a/."}) {
		for (const string b : {"file", "file.parquet", ".hidden", "...", "part=7", "a b", "name?x"}) {
			INFO(a + " + " + b);
			REQUIRE(fs.JoinPath(a, b) == parsed(a, b));
		}
	}
	REQUIRE(fs.JoinPath("/a/b", "c") == "/a/b/c");
	REQUIRE(fs.JoinPath("s3://bucket", "c") == "s3://bucket/c");
	REQUIRE(fs.JoinPath("/a/b", "../c") == "/a/c");
	REQUIRE(fs.JoinPath("/a/b", "./c/d") == "/a/b/c/d");
	REQUIRE(fs.JoinPath("/a/b", "") == "/a/b");
	REQUIRE(fs.JoinPath("/a/b", "c", "d", "e") == "/a/b/c/d/e");
}

TEST_CASE("The database filesystem tells remote paths as the path parser does, in-memory ones aside", "[file_system]") {
	for (const string remote : {"s3://bucket/key", "s3://bucket", "https://host/path", "az://container/blob",
	                            "abfss://fs@account.dfs.core.windows.net/dir", "hf://datasets/user/repo/file",
	                            "S3://bucket/key", "filex://host/a"}) {
		INFO(remote);
		REQUIRE(DatabaseFileSystem::IsRemote(remote));
		REQUIRE(Path::FromString(remote).IsRemote());
	}
	for (const string local : {"", "/", "/a/b", "a/b", "/a://b", "file:///a/b", "file://localhost/a/b",
	                           "FILE://localhost/a", "file:x://host/a", "x://y"}) {
		INFO(local);
		REQUIRE_FALSE(DatabaseFileSystem::IsRemote(local));
		REQUIRE_FALSE(Path::FromString(local).IsRemote());
	}
	REQUIRE_FALSE(DatabaseFileSystem::IsRemote("memory://index/file"));
}

TEST_CASE("Scattered reads fill their buffers in order", "[file_system]") {
	constexpr idx_t SIZE = 4096;
	auto &fs = TestLocalFileSystem();
	const auto path = TestCreatePath("scattered_read.bin");
	vector<data_t> bytes(SIZE);
	for (idx_t i = 0; i < SIZE; i++) {
		bytes[i] = data_t(i * 31 + 7);
	}
	{
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		handle->Write(FsTestContext(), bytes.data(), SIZE, 0);
		handle->Sync();
	}
	DuckDB db(nullptr);
	Connection con(db);
	VirtualFileSystem vfs;
	TestContextFileSystem vfs_fs(vfs, FsTestContext());
	for (auto *wrapper : {&fs, static_cast<FileSystem *>(&vfs_fs), &FileSystem::GetFileSystem(*con.context)}) {
		for (const bool staged : {false, true}) {
			auto &file_system = *wrapper;
			auto handle = file_system.OpenFile(path, FileFlags::FILE_FLAGS_READ);
			vector<data_t> a(3), b(1000), c(97);
			constexpr idx_t SKIPPED = 50;
			const FileReadTarget targets[] = {
			    {a.data(), a.size()}, {nullptr, SKIPPED}, {b.data(), b.size()}, {c.data(), c.size()}};
			constexpr idx_t LOCATION = 7;
			if (staged) {
				handle->file_system.BaseFileSystem::ReadScattered(*handle, targets, LOCATION);
			} else {
				file_system.ReadScattered(*handle, targets, LOCATION);
			}
			REQUIRE(memcmp(a.data(), bytes.data() + LOCATION, a.size()) == 0);
			idx_t offset = LOCATION + a.size() + SKIPPED;
			for (auto *part : {&b, &c}) {
				REQUIRE(memcmp(part->data(), bytes.data() + offset, part->size()) == 0);
				offset += part->size();
			}
			const FileReadTarget past_end[] = {{b.data(), b.size()}, {c.data(), c.size()}};
			REQUIRE_THROWS(file_system.ReadScattered(*handle, past_end, SIZE - 500));
		}
	}
	{
		auto write_only = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE);
		vector<data_t> refused(10);
		const FileReadTarget targets[] = {{refused.data(), refused.size()}};
		REQUIRE_THROWS_MATCHES(fs.ReadScattered(*write_only, targets, 0), std::exception,
		                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Could not read from file")));
	}
	fs.RemoveFile(path);
}

TEST_CASE("A buffered file reader reads on from where it seeks to", "[file_system]") {
	auto &fs = TestLocalFileSystem();
	const auto path = TestCreatePath("buffered_reader_seek.bin");
	constexpr uint32_t VALUES = 100000;
	{
		BufferedFileWriter writer(fs, FsTestContext(), path);
		for (uint32_t i = 0; i < VALUES; i++) {
			writer.Write<uint32_t>(i);
		}
		writer.Sync();
		writer.Close();
	}
	BufferedFileReader reader(fs, path.c_str());
	reader.Seek(sizeof(uint32_t) * 77777);
	REQUIRE(reader.Read<uint32_t>() == 77777);
	reader.Seek(sizeof(uint32_t));
	REQUIRE(reader.Read<uint32_t>() == 1);
	REQUIRE(reader.Read<uint32_t>() == 2);
	fs.RemoveFile(path);
}

TEST_CASE("Wrapping file systems hand writeback hints and writers to the file system under them", "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &vfs = FileSystem::GetFileSystem(*db.instance);
	auto &client = FileSystem::GetFileSystem(*con.context);
	const auto path = TestCreatePath("wrapped_writer.bin");
	string written(5000, 'w');
	{
		auto writer = client.OpenFileWriter(path);
		REQUIRE(writer);
		REQUIRE(writer->Append(const_data_ptr_cast(written.data()), written.size()));
		writer->Close();
	}
	auto handle = client.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
	vfs.HintWriteback(*handle, 0, written.size());
	client.HintWriteback(*handle, 0, written.size());
	string read(written.size(), '\0');
	handle->Read(FsTestContext(), read.data(), read.size(), 0);
	REQUIRE(read == written);
	handle.reset();
	vfs.RemoveFile(path);
}

TEST_CASE("A scattered read tells its progress once of each target its published bytes fill", "[file_system]") {
	struct Told final : public FileReadProgress {
		void Filled(idx_t count) override {
			counts.push_back(count);
		}
		vector<idx_t> counts;
	} told;
	vector<data_t> a(4), b(6), c(2);
	const FileReadTarget targets[] = {{a.data(), a.size()}, {nullptr, 3}, {b.data(), b.size()}, {c.data(), c.size()}};
	data_t first[15], second[15];
	for (idx_t i = 0; i < 15; i++) {
		first[i] = data_t(1 + i);
		second[i] = data_t(101 + i);
	}
	FileReadTargetWriter writer(targets, &told);

	// bytes written before they are published tell nothing
	REQUIRE(writer.Write(first, 5));
	REQUIRE(told.counts.empty());
	writer.Reset();
	writer.Publish();
	REQUIRE(writer.Write(first, 3));
	REQUIRE(told.counts.empty());
	REQUIRE(writer.Write(first + 3, 6));
	REQUIRE(told.counts == vector<idx_t> {1, 2});

	// a writer that starts over leaves the targets it told of as they are
	writer.Reset();
	REQUIRE(writer.Write(second, 15));
	REQUIRE(!writer.Write(second, 1));
	REQUIRE(writer.Written() == 15);
	REQUIRE(told.counts == vector<idx_t> {1, 2});
	REQUIRE(a == vector<data_t> {1, 2, 3, 4});
	REQUIRE(b == vector<data_t> {108, 109, 110, 111, 112, 113});
	REQUIRE(c == vector<data_t> {114, 115});
	writer.Reset();
	writer.Publish();
	REQUIRE(writer.Write(first, 15));
	REQUIRE(told.counts == vector<idx_t> {1, 2, 3, 4});
	REQUIRE(b == vector<data_t> {8, 9, 10, 11, 12, 13});
	REQUIRE(c == vector<data_t> {14, 15});

	// a file system that reads its targets at once tells nothing, behind the wrappers too
	DuckDB db(nullptr);
	Connection con(db);
	auto &fs = TestLocalFileSystem();
	VirtualFileSystem vfs;
	TestContextFileSystem vfs_fs(vfs, FsTestContext());
	const auto path = TestCreatePath("streamed_read.bin");
	{
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		handle->Write(FsTestContext(), first, 15, 0);
	}
	told.counts.clear();
	for (auto file_system : {&fs, static_cast<FileSystem *>(&vfs_fs), &FileSystem::GetFileSystem(*con.context)}) {
		auto handle = file_system->OpenFile(path, FileFlags::FILE_FLAGS_READ);
		std::fill(b.begin(), b.end(), 0);
		file_system->ReadStreamed(*handle, targets, 0, told);
		REQUIRE(b == vector<data_t> {8, 9, 10, 11, 12, 13});
	}
	REQUIRE(told.counts.empty());
	fs.RemoveFile(path);
}

namespace {

class SourceFileSystem : public BaseFileSystem {
public:
	struct Handle : FileHandle {
		Handle(BaseFileSystem &fs, const string &path, FileOpenFlags flags, const vector<data_t> &bytes_p)
		    : FileHandle(fs, path, flags), bytes(bytes_p) {
		}
		void Close() override {
		}

		const vector<data_t> &bytes;
		idx_t position = 0;
	};

	string GetName() const override {
		return "SourceFileSystem";
	}
	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, "source://");
	}
	unique_ptr<FileHandle> OpenFile(Context &, const string &path, FileOpenFlags flags) override {
		opens++;
		return make_uniq<Handle>(*this, path, flags, files.at(path));
	}
	int64_t Read(FileHandle &handle_p, void *buffer, int64_t nr_bytes) override {
		auto &handle = handle_p.Cast<Handle>();
		if (handle.position >= fail_at) {
			throw IOException("Could not read from file \"%s\": Input/output error", handle.path);
		}
		const auto count = MinValue<idx_t>(NumericCast<idx_t>(nr_bytes), handle.bytes.size() - handle.position);
		memcpy(buffer, handle.bytes.data() + handle.position, count);
		handle.position += count;
		return NumericCast<int64_t>(count);
	}
	int64_t GetFileSize(FileHandle &handle) override {
		return NumericCast<int64_t>(handle.Cast<Handle>().bytes.size());
	}
	void MoveFile(Context &context, const string &source, const string &target) override {
		moves++;
		if (refuse_moves) {
			throw NotImplementedException("%s cannot move \"%s\"", GetName(), source);
		}
		BaseFileSystem::MoveFile(context, source, target);
	}
	void RemoveFile(Context &, const string &path) override {
		files.erase(path);
	}
	FileExistence TryFileExists(Context &, const string &path, optional_ptr<ErrorData>) override {
		return files.find(path) != files.end() ? FileExistence::EXISTS : FileExistence::MISSING;
	}

	unordered_map<string, vector<data_t>> files;
	idx_t fail_at = NumericLimits<idx_t>::Maximum();
	bool refuse_moves = false;
	idx_t opens = 0;
	idx_t moves = 0;
};

void WriteWholeFile(FileSystem &fs, const string &path, const vector<data_t> &bytes) {
	BufferedFileWriter writer(fs, path, fs.OpenFileWriter(path));
	writer.WriteData(bytes.data(), bytes.size());
	writer.Close();
}

} // namespace

TEST_CASE("Files copy and move between local and memory files through the writer of the target", "[file_system]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	vector<data_t> bytes;
	AppendPattern(bytes, 3 * BufferedFileWriter::DIRECT_WRITE_SIZE + 123);
	const vector<data_t> shorter(bytes.begin(), bytes.begin() + 1000);
	const auto local = TestCreatePath("copied_source.bin");
	const auto local_short = TestCreatePath("copied_short.bin");
	const auto local_copy = TestCreatePath("copied_target.bin");
	const auto local_moved = TestCreatePath("moved_target.bin");
	const auto empty = TestCreatePath("copied_empty.bin");
	const auto empty_copy = TestCreatePath("copied_empty_target.bin");
	WriteWholeFile(fs, local, bytes);
	WriteWholeFile(fs, local_short, shorter);
	fs.OpenFileWriter(empty)->Close();

	fs.CopyFile(local, "memory://copies/a");
	REQUIRE(ReadWholeFile(fs, local) == bytes);
	REQUIRE(ReadWholeFile(fs, "memory://copies/a") == bytes);
	fs.CopyFile("memory://copies/a", local_copy);
	REQUIRE(fs.FileExists("memory://copies/a"));
	REQUIRE(ReadWholeFile(fs, local_copy) == bytes);
	fs.CopyFile(local_short, local_copy);
	REQUIRE(ReadWholeFile(fs, local_copy) == shorter);
	fs.CopyFile(empty, empty_copy);
	REQUIRE(fs.FileExists(empty_copy));
	REQUIRE(ReadWholeFile(fs, empty_copy).empty());

	fs.MoveFile(local, local_moved);
	REQUIRE(!fs.FileExists(local));
	fs.MoveFile(local_moved, "memory://moves/a");
	REQUIRE(!fs.FileExists(local_moved));
	REQUIRE(ReadWholeFile(fs, "memory://moves/a") == bytes);
	fs.MoveFile("memory://moves/a", "memory://moves/b");
	REQUIRE(!fs.FileExists("memory://moves/a"));
	fs.MoveFile("memory://moves/b", local_moved);
	REQUIRE(!fs.FileExists("memory://moves/b"));
	REQUIRE(ReadWholeFile(fs, local_moved) == bytes);
	for (const auto &path : {local_short, local_copy, local_moved, empty, empty_copy}) {
		fs.RemoveFile(path);
	}
}

TEST_CASE("A copy that fails leaves no file at its target", "[file_system]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto source_fs = make_uniq<SourceFileSystem>();
	auto &source = *source_fs;
	fs.RegisterSubSystem(std::move(source_fs));
	AppendPattern(source.files["source://a"], 3 * BufferedFileWriter::DIRECT_WRITE_SIZE);
	source.fail_at = BufferedFileWriter::DIRECT_WRITE_SIZE;
	const auto local = TestCreatePath("failed_copy.bin");
	for (const auto &target : {local, string("memory://failed/a")}) {
		INFO(target);
		WriteWholeFile(fs, target, {1, 2, 3});
		REQUIRE_THROWS_MATCHES(fs.CopyFile("source://a", target), std::exception,
		                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Input/output error")));
		REQUIRE(!fs.FileExists(target));
	}

	const auto directory = TestCreatePath("failed_copy_directory");
	fs.CreateDirectory(directory);
	REQUIRE_THROWS(fs.CopyFile(directory, local));
	REQUIRE(!fs.FileExists(local));
	fs.RemoveDirectory(directory);
}

TEST_CASE("A move between file systems goes through the file system of its source", "[file_system]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto source_fs = make_uniq<SourceFileSystem>();
	auto &source = *source_fs;
	fs.RegisterSubSystem(std::move(source_fs));
	vector<data_t> bytes;
	AppendPattern(bytes, 1000);
	source.files["source://a"] = bytes;
	const auto local = TestCreatePath("moved_from_source.bin");
	fs.TryRemoveFile(local);

	source.refuse_moves = true;
	REQUIRE_THROWS_MATCHES(fs.MoveFile("source://a", local), std::exception,
	                       ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("cannot move")));
	REQUIRE(source.moves == 1);
	REQUIRE(source.opens == 0);
	REQUIRE(fs.FileExists("source://a"));
	REQUIRE(!fs.FileExists(local));

	source.refuse_moves = false;
	fs.MoveFile("source://a", local);
	REQUIRE(source.moves == 2);
	REQUIRE(source.opens == 1);
	REQUIRE(!fs.FileExists("source://a"));
	REQUIRE(ReadWholeFile(fs, local) == bytes);
	fs.RemoveFile(local);
}

TEST_CASE("A copy or a move of a file onto itself is refused before anything is opened, and leaves the file",
          "[file_system]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto source_fs = make_uniq<SourceFileSystem>();
	auto &source_files = *source_fs;
	fs.RegisterSubSystem(std::move(source_fs));
	vector<data_t> bytes;
	AppendPattern(bytes, 1000);
	source_files.files["source://a"] = bytes;
	REQUIRE_THROWS_MATCHES(fs.CopyFile("source://a", "source://a"), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("are the same file")));
	REQUIRE_THROWS_MATCHES(fs.MoveFile("source://a", "source://a"), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("are the same file")));
	REQUIRE(source_files.moves == 1);
	REQUIRE(source_files.opens == 0);
	REQUIRE(source_files.files.at("source://a") == bytes);

	const auto path = TestCreatePath("same_file.bin");
	WriteWholeFile(fs, path, bytes);
	WriteWholeFile(fs, "memory://same/a", bytes);
	vector<pair<string, string>> pairs {
	    {path, path}, {"memory://same/a", "memory://same/a"}, {"memory://same/a", "memory://same/a/"}};
#ifdef TEST_HAVE_SYMLINK
	const auto hard_link = TestCreatePath("same_file_hard_link.bin");
	const auto symbolic_link = TestCreatePath("same_file_symbolic_link.bin");
	fs.TryRemoveFile(hard_link);
	fs.TryRemoveFile(symbolic_link);
	REQUIRE(link(path.c_str(), hard_link.c_str()) == 0);
	TestCreateSymlink(symbolic_link, "same_file.bin", false);
	pairs.emplace_back(path, hard_link);
	pairs.emplace_back(hard_link, path);
	pairs.emplace_back(path, symbolic_link);
	pairs.emplace_back(symbolic_link, path);
#endif
	for (const auto &[source, target] : pairs) {
		INFO(source << " -> " << target);
		REQUIRE_THROWS_MATCHES(fs.CopyFile(source, target), std::exception,
		                       ExceptionMatches(ExceptionType::IO, Catch::Contains("are the same file")));
		REQUIRE_THROWS_MATCHES(fs.MoveFile(source, target), std::exception,
		                       ExceptionMatches(ExceptionType::IO, Catch::Contains("are the same file")));
		REQUIRE(ReadWholeFile(fs, source) == bytes);
		REQUIRE(ReadWholeFile(fs, target) == bytes);
	}
#ifdef TEST_HAVE_SYMLINK
	struct stat status;
	REQUIRE(lstat(symbolic_link.c_str(), &status) == 0);
	REQUIRE(S_ISLNK(status.st_mode));
	fs.RemoveFile(symbolic_link);
	fs.RemoveFile(hard_link);
#endif
	fs.RemoveFile(path);
}

#ifdef TEST_HAVE_SYMLINK
TEST_CASE("A writer through a symbolic link writes the file the link points to, and the link stays", "[file_system]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto target = TestCreatePath("link_target.bin");
	const auto link_path = TestCreatePath("link_to_target.bin");
	const auto source = TestCreatePath("link_source.bin");
	fs.TryRemoveFile(link_path);
	WriteWholeFile(fs, target, {1, 2, 3});
	TestCreateSymlink(link_path, "link_target.bin", false);
	const auto is_link = [&]() {
		struct stat status;
		return lstat(link_path.c_str(), &status) == 0 && S_ISLNK(status.st_mode);
	};

	vector<data_t> bytes;
	AppendPattern(bytes, 2 * BufferedFileWriter::DIRECT_WRITE_SIZE + 5);
	WriteWholeFile(fs, link_path, bytes);
	REQUIRE(is_link());
	REQUIRE(ReadWholeFile(fs, target) == bytes);

	const vector<data_t> copied(bytes.begin(), bytes.begin() + 1000);
	WriteWholeFile(fs, source, copied);
	fs.CopyFile(source, link_path);
	REQUIRE(is_link());
	REQUIRE(ReadWholeFile(fs, target) == copied);

	fs.OpenFileWriter(link_path)->Abort();
	REQUIRE(is_link());
	REQUIRE(fs.FileExists(target));
	for (const auto &path : {link_path, target, source}) {
		fs.RemoveFile(path);
	}
}

TEST_CASE("A device as a copy target is written in place and stays", "[file_system]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	vector<data_t> bytes;
	AppendPattern(bytes, 3 * BufferedFileWriter::DIRECT_WRITE_SIZE + 123);
	const auto source = TestCreatePath("copied_to_device.bin");
	WriteWholeFile(fs, source, bytes);
	WriteWholeFile(fs, "memory://device/a", bytes);
	const auto is_device = []() {
		struct stat status;
		return stat("/dev/null", &status) == 0 && S_ISCHR(status.st_mode);
	};
	for (const auto &path : {source, string("memory://device/a")}) {
		INFO(path);
		fs.CopyFile(path, "/dev/null");
		REQUIRE(is_device());
	}
	fs.OpenFileWriter("/dev/null")->Abort();
	REQUIRE(is_device());
	fs.RemoveFile(source);
}
#endif

TEST_CASE("A gzip or zstd file written through the file system in writes of any size reads back whole",
          "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &fs = FileSystem::GetFileSystem(*con.context);
	string data;
	for (idx_t i = 0; data.size() < 3 * CompressedFile::PIECE_BYTES; i++) {
		data += to_string(i * 7919 % 1000003) + "\n";
	}
	const idx_t writes[] = {CompressedFile::PIECE_BYTES, 10, CompressedFile::PIECE_BYTES + 5, 3};
	for (const string extension : {".gz", ".zst"}) {
		CAPTURE(extension);
		const auto path = TestCreatePath("written_in_pieces" + extension);
		{
			auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW |
			                                    FileCompressionType::AUTO_DETECT);
			idx_t offset = 0;
			for (auto size : writes) {
				fs.Write(*handle, &data[offset], NumericCast<int64_t>(size));
				offset += size;
			}
			fs.Write(*handle, &data[offset], NumericCast<int64_t>(data.size() - offset));
			handle->Close();
		}
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileCompressionType::AUTO_DETECT);
		string read(data.size() + 1, '\0');
		idx_t total = 0;
		while (true) {
			const auto got = fs.Read(*handle, &read[total], NumericCast<int64_t>(read.size() - total));
			if (got <= 0) {
				break;
			}
			total += NumericCast<idx_t>(got);
		}
		read.resize(total);
		REQUIRE(read == data);
	}
}
