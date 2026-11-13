#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

constexpr const char *DEFERRED_INDEX_TYPE = "TEST_DEFERRED_INDEX";

void RegisterDeferredIndexType(DuckDB &db) {
	auto index_type = ART::GetARTIndexType();
	index_type.name = DEFERRED_INDEX_TYPE;
	index_type.defer_implicit_bind = true;
	DBConfig::GetConfig(*db.instance).GetIndexTypes().RegisterIndexType(index_type);
}

void CreateTable(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(k INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (1), (2)"));
}

void CreateDeferredIndex(Connection &con) {
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("CREATE UNIQUE INDEX t_idx ON t USING %s (k)", DEFERRED_INDEX_TYPE)));
}

void StoreDeferredIndex(const string &database_path, DBConfig &config) {
	DuckDB db(database_path, &config);
	RegisterDeferredIndexType(db);
	Connection con(db);
	CreateTable(con);
	CreateDeferredIndex(con);
}

void BindDeferredIndexes(Connection &con, const string &table_name) {
	con.context->RunFunctionInTransaction([&]() {
		auto &table = Catalog::GetEntry<TableCatalogEntry>(*con.context, QualifiedName::Parse(table_name));
		table.GetStorage().GetDataTableInfo()->BindIndexes(*con.context, string(DEFERRED_INDEX_TYPE));
	});
}

void RequireUniqueIndexKept(Connection &con, const string &table_name) {
	auto result = con.Query(StringUtil::Format("INSERT INTO %s VALUES (2)", table_name));
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "violates unique constraint"));
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("INSERT INTO %s VALUES (3)", table_name)));
}

} // namespace

TEST_CASE("A deferred index renamed before its explicit bind binds its renamed definition", "[index][storage]") {
	auto config = GetTestConfig();
	auto database_path = TestCreatePath("deferred_index_rename");
	DeleteDatabase(database_path);
	StoreDeferredIndex(database_path, *config);
	{
		DuckDB db(database_path, config.get());
		RegisterDeferredIndexType(db);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("ALTER TABLE t RENAME k TO v"));
		REQUIRE_NO_FAIL(con.Query("ALTER TABLE t RENAME TO u"));
		BindDeferredIndexes(con, "u");
		RequireUniqueIndexKept(con, "u");
	}
	DeleteDatabase(database_path);
}

TEST_CASE("A deferred index binds as the transaction binding it sees the table", "[index][storage]") {
	auto config = GetTestConfig();
	auto database_path = TestCreatePath("deferred_index_concurrent_rename");
	DeleteDatabase(database_path);
	StoreDeferredIndex(database_path, *config);
	{
		DuckDB db(database_path, config.get());
		RegisterDeferredIndexType(db);
		Connection renaming(db);
		Connection binding(db);
		REQUIRE_NO_FAIL(renaming.Query("BEGIN"));
		REQUIRE_NO_FAIL(renaming.Query("ALTER TABLE t RENAME TO u"));
		BindDeferredIndexes(binding, "t");
		RequireUniqueIndexKept(binding, "t");
		REQUIRE_NO_FAIL(renaming.Query("ROLLBACK"));
	}
	DeleteDatabase(database_path);
}

TEST_CASE("A deferred index replayed from the write-ahead log binds the definition its rename gave it",
          "[index][storage][wal]") {
	auto config = GetTestConfig();
	config->options.checkpoint_wal_size = idx_t(-1);
	config->SetOption(CheckpointOnShutdownSetting::SettingIndex, Value::BOOLEAN(false));

	auto database_path = TestCreatePath("deferred_index_rename_wal");
	DeleteDatabase(database_path);
	{
		DuckDB db(database_path, config.get());
		RegisterDeferredIndexType(db);
		Connection con(db);
		CreateTable(con);
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		CreateDeferredIndex(con);
		REQUIRE_NO_FAIL(con.Query("ALTER TABLE t RENAME k TO v"));
		REQUIRE_NO_FAIL(con.Query("COMMIT"));
	}
	{
		DuckDB db(database_path, config.get());
		RegisterDeferredIndexType(db);
		Connection con(db);
		BindDeferredIndexes(con, "t");
		RequireUniqueIndexKept(con, "t");
	}
	DeleteDatabase(database_path);
}
