#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

class FailingCatalog : public DuckCatalog {
public:
	FailingCatalog(AttachedDatabase &db, ExceptionType error) : DuckCatalog(db), error(error) {
	}

	void ScanSchemas(ClientContext &, std::function<void(SchemaCatalogEntry &)>) override {
		if (error == ExceptionType::INVALID) {
			throw std::logic_error("schemas can't be read");
		}
		throw Exception(error, "schemas can't be read");
	}

private:
	const ExceptionType error;
};

struct FailingStorageExtension : StorageExtension {
	FailingStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			const auto error = Exception::StringToExceptionType(info.path);
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, FailingCatalog>(db, error);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("A listing skips a catalog that can't be read and fails with any other error", "[api]") {
	const auto list_tables = [](ExceptionType error, bool skips) {
		DBConfig config;
		StorageExtension::Register(config, "failing", make_shared_ptr<FailingStorageExtension>());
		DuckDB db(nullptr, &config);
		Connection con(db);
		const auto path = Exception::ExceptionTypeToString(error);
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS failing (TYPE failing)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(i INT)"));
		auto result = con.Query("SELECT table_name FROM duckdb_tables()");
		if (skips) {
			REQUIRE(CHECK_COLUMN(result, 0, {"t"}));
		} else {
			REQUIRE_FAIL(result);
			REQUIRE(result->GetErrorType() == error);
		}
	};
	for (auto error : {ExceptionType::IO, ExceptionType::HTTP, ExceptionType::NETWORK, ExceptionType::CONNECTION,
	                   ExceptionType::PERMISSION, ExceptionType::INVALID_CONFIGURATION, ExceptionType::CATALOG,
	                   ExceptionType::BINDER}) {
		list_tables(error, true);
	}
	for (auto error : {ExceptionType::INVALID, ExceptionType::NULL_POINTER, ExceptionType::TRANSACTION,
	                   ExceptionType::INTERNAL, ExceptionType::FATAL, ExceptionType::OUT_OF_MEMORY}) {
		list_tables(error, false);
	}
}
