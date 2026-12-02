//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/main/database_file_system.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/http/http_util.hpp"

namespace duckdb {
class DatabaseInstance;

//! Remote files being written, and the bytes written to them so far
struct PendingUploads {
	idx_t files = 0;
	idx_t bytes = 0;
};

//! The file system of a database: bound to the database-wide context
class DatabaseFileSystem : public FileSystem {
public:
	//! Without [checks_access_p], for the files the database keeps itself, which enable_external_access does not
	//! restrict
	DatabaseFileSystem(DatabaseInstance &db_p, bool checks_access_p)
	    : db(db_p), context(db_p.GetContext()), checks_access(checks_access_p) {
	}

	//! A file on an object store or a web server, which is read through the external file cache
	static bool IsRemote(std::string_view path);

	//! A remote file opens in the external file cache, without asking the store for its metadata when the cache knows
	//! a fresh version of it
	shared_ptr<InputFile> OpenBlockFile(const string &path) override;
	//! With the external file cache enabled, a remote file is uploaded through a writer that keeps the blocks it fills
	//! in the cache for the file's readers
	unique_ptr<FileWriter> OpenFileWriter(const string &path) override;
	//! The remote files written through such writers whose upload has not completed
	static PendingUploads GetPendingUploads();

private:
	VirtualFileSystem &GetFileSystem() const override {
		return VirtualFileSystem::Get(db);
	}
	Context &GetContext() const override {
		return context;
	}
	bool ChecksAccess() const override {
		return checks_access;
	}
	//! Writing, moving or removing a remote file, or removing a directory it is in, drops its blocks from the cache
	void FileChanged(const string &path) override;
	void DirectoryRemoved(const string &directory) override;

	DatabaseInstance &db;
	Context &context;
	const bool checks_access;
};

//! The local file system of a database: bound to the database-wide context
class LocalDatabaseFileSystem : public FileSystem {
public:
	explicit LocalDatabaseFileSystem(DatabaseInstance &db_p);

private:
	VirtualFileSystem &GetFileSystem() const override;
	Context &GetContext() const override {
		return context;
	}
	//! Every path is local: the default file system if it is local, otherwise the owned local file system
	optional_ptr<BaseFileSystem> GetFixedFileSystem() const override;

	VirtualFileSystem &file_system;
	//! Only set if the default file system is not local
	unique_ptr<BaseFileSystem> owned_file_system;
	Context &context;
};

} // namespace duckdb
