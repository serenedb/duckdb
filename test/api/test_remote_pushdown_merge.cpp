#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_roles.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/chrono.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! The query nodes pushed into the remote catalog
vector<string> pushed_nodes;
//! The local expressions the remote catalog was asked to accept
vector<string> checked_expressions;

//! A local catalog that accepts query node pushdown, rejects MAP values, and answers every pushed node with
//! a single "pushed" row
class TestPushdownCatalog : public DuckCatalog {
public:
	explicit TestPushdownCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;
	using DuckCatalog::SupportsPushdown;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	bool SupportsPushdown(const ParsedExpression &expression) override {
		auto sql = expression.ToString();
		checked_expressions.push_back(sql);
		return !StringUtil::Contains(StringUtil::Lower(sql), "map");
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		pushed_nodes.push_back(node->ToString());
		auto result = make_uniq<SelectNode>();
		result->select_list.push_back(ConstantExpression::String("pushed"));
		result->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(result);
		return make_uniq<SubqueryRef>(std::move(select));
	}
};

class TestRemoteQueryCatalog : public TestPushdownCatalog {
public:
	explicit TestRemoteQueryCatalog(AttachedDatabase &db) : TestPushdownCatalog(db) {
	}

	using TestPushdownCatalog::SupportsPushdown;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::EXECUTE_STATEMENT || TestPushdownCatalog::Supports(capability);
	}

	bool SupportsPushdown(const SQLStatement &) override {
		return true;
	}

	bool SupportsInsertOverwrite() const override {
		return true;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &, unique_ptr<QueryNode> node) override {
		pushed_nodes.push_back(node->ToString());
		return RemoteCall();
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &, unique_ptr<SQLStatement> statement) override {
		pushed_nodes.push_back(statement->ToString());
		return RemoteCall();
	}

private:
	static unique_ptr<TableRef> RemoteCall() {
		auto call = make_uniq<TableFunctionRef>();
		call->function = make_uniq<FunctionExpression>("test_remote_query", vector<unique_ptr<ParsedExpression>>());
		return std::move(call);
	}
};

struct RemoteQueryState : public GlobalTableFunctionState {
	bool done = false;
};

void RegisterRemoteQuery(DuckDB &db) {
	TableFunction function(
	    "test_remote_query", {},
	    [](ClientContext &, TableFunctionInput &input, DataChunk &output) {
		    auto &state = input.global_state->Cast<RemoteQueryState>();
		    if (!state.done) {
			    output.data[0].Append(Value("pushed"));
		    }
		    output.SetChildCardinality(state.done ? 0 : 1);
		    state.done = true;
	    },
	    [](ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
	       vector<Identifier> &names) -> unique_ptr<FunctionData> {
		    return_types.push_back(LogicalType::VARCHAR);
		    names.emplace_back("answer");
		    return make_uniq<TableFunctionData>();
	    },
	    [](ClientContext &, TableFunctionInitInput &) -> unique_ptr<GlobalTableFunctionState> {
		    return make_uniq<RemoteQueryState>();
	    });
	function.required_capability = RoleCapability::Superuser;
	ExtensionLoader loader(*db.instance, "test_remote_query");
	loader.RegisterFunction(std::move(function));
}

template <class CATALOG>
struct TestPushdownStorageExtension : StorageExtension {
	TestPushdownStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, CATALOG>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

string GenerateValuesQuery(idx_t rows) {
	string sql = "SELECT count(*) FROM (VALUES ";
	for (idx_t i = 0; i < rows; i++) {
		if (i > 0) {
			sql += ", ";
		}
		auto row = to_string(i);
		sql += "(" + row + ", NULL, 'v-" + row + "')";
	}
	sql += ") v(a, b, c)";
	return sql;
}

double PrepareSeconds(Connection &con, const string &sql) {
	auto start = steady_clock::now();
	auto prepared = con.Prepare(sql);
	auto end = steady_clock::now();
	REQUIRE(!prepared->HasError());
	return duration_cast<duration<double>>(end - start).count();
}

} // namespace

TEST_CASE("Every VALUES cell and select list entry is checked by the remote catalog", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown",
	                           make_shared_ptr<TestPushdownStorageExtension<TestPushdownCatalog>>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));

	// a MAP constant in any row of a VALUES list blocks pushdown
	pushed_nodes.clear();
	auto result =
	    con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, NULL), (2, NULL), (3, NULL), (4, MAP {1: 2})) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {20}));
	result = con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, MAP {1: 2}), (2, NULL), (3, NULL), (4, NULL)) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {20}));
	REQUIRE(pushed_nodes.empty());

	// without it the query is pushed, and every cell was offered to the remote catalog
	checked_expressions.clear();
	result = con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, NULL), (2, NULL), (3, NULL), (4, 5)) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	for (auto &cell : {"1", "2", "3", "4", "5"}) {
		REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), cell) == 1);
	}
	REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), "NULL") == 3);

	// the same holds for constants in a select list followed by a remote subquery
	pushed_nodes.clear();
	result = con.Query("SELECT 1, 2, MAP {1: 2}, (SELECT count(*) FROM s.tbl)");
	REQUIRE(CHECK_COLUMN(result, 3, {5}));
	REQUIRE(pushed_nodes.empty());

	pushed_nodes.clear();
	result = con.Query("SELECT 1, 2, 3, (SELECT count(*) FROM s.tbl)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);

	// multi-row INSERT ... VALUES into a remote table
	pushed_nodes.clear();
	checked_expressions.clear();
	result = con.Query("INSERT INTO s.tbl VALUES (1), (2), (3), (4)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	for (auto &cell : {"1", "2", "3", "4"}) {
		REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), cell) == 1);
	}

	pushed_nodes.clear();
	REQUIRE_NO_FAIL(con.Query("DETACH s"));
	result = con.Query("SELECT count(*) FROM (VALUES (1), (2)) t(x)");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(pushed_nodes.empty());
}

TEST_CASE("Planning a long VALUES list with a remote catalog attached is linear", "[api][.]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown",
	                           make_shared_ptr<TestPushdownStorageExtension<TestPushdownCatalog>>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	auto sql = GenerateValuesQuery(50000);
	auto local_time = PrepareSeconds(con, sql);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	auto remote_time = PrepareSeconds(con, sql);
	// the pushdown analysis must not dominate planning
	REQUIRE(remote_time < local_time * 3 + 1);
}

TEST_CASE("A statement is pushed into a remote catalog only for a role that may run it", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_remote",
	                           make_shared_ptr<TestPushdownStorageExtension<TestRemoteQueryCatalog>>());
	UseTestRoles(config);
	DuckDB db(nullptr, &config);
	PublishTestRoles(db);
	RegisterRemoteQuery(db);
	Connection con(db);

	ActAs(con, TEST_ADMIN);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_remote)"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	for (auto table : {"granted", "by_column", "hidden"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE s." + string(table) + "(i INTEGER, j INTEGER)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO s." + string(table) + " VALUES (1, 2)"));
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("GRANT SELECT, INSERT ON s.granted TO reader"));
	REQUIRE_NO_FAIL(con.Query("GRANT SELECT (i) ON s.by_column TO reader"));
	REQUIRE_NO_FAIL(con.Query("GRANT INSERT ON t TO reader"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));

	auto require_pushed = [&](const string &sql) {
		INFO(sql);
		pushed_nodes.clear();
		auto result = con.Query(sql);
		REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
		REQUIRE(pushed_nodes.size() == 1);
	};
	auto require_denied = [&](const string &sql, const string &message) {
		INFO(sql);
		pushed_nodes.clear();
		auto result = con.Query(sql);
		REQUIRE_FAIL(result);
		REQUIRE_THAT(result->GetError(), Catch::Matchers::Contains(message));
		REQUIRE(pushed_nodes.empty());
	};
	require_pushed("SELECT count(*) FROM s.hidden");
	require_pushed("CREATE TABLE s.made(i INTEGER)");
	require_pushed("DROP TABLE s.hidden");

	ActAs(con, TEST_READER);
	require_pushed("SELECT count(*) FROM s.granted");
	require_pushed("SELECT max(i) FROM s.by_column");
	require_pushed("SELECT a.i FROM s.granted a JOIN s.by_column b ON a.i = b.i");
	require_pushed("INSERT INTO s.granted SELECT i, i FROM s.by_column");
	REQUIRE_NO_FAIL(con.Query("PREPARE p AS SELECT count(*) FROM s.granted"));
	auto executed = con.Query("EXECUTE p");
	REQUIRE(CHECK_COLUMN(executed, 0, {"pushed"}));

	require_denied("SELECT count(*) FROM s.hidden", "permission denied for table hidden");
	require_denied("SELECT max(j) FROM s.by_column", "permission denied for table by_column");
	require_denied("SELECT count(*) FROM s.granted JOIN s.hidden USING (i)", "permission denied for table hidden");
	require_denied("SELECT (SELECT count(*) FROM s.hidden) FROM s.granted", "permission denied for table hidden");
	require_denied("INSERT INTO s.granted SELECT * FROM s.hidden", "permission denied for table hidden");
	require_denied("INSERT INTO t SELECT i FROM s.hidden", "permission denied for table hidden");
	require_denied("INSERT OVERWRITE s.granted VALUES (3, 4)", "permission denied for table granted");
	require_denied("DELETE FROM s.granted", "permission denied for table granted");
	require_denied("UPDATE s.granted SET i = 1", "permission denied for table granted");
	require_denied("CREATE TABLE s.made(i INTEGER)", "permission denied for schema main");
	require_denied("DROP TABLE s.granted", "must be owner of table granted");
	require_denied("ALTER TABLE s.granted ADD COLUMN k INTEGER", "must be owner of table granted");
	require_denied("EXPLAIN SELECT count(*) FROM s.hidden", "permission denied for table hidden");

	require_denied("SELECT * FROM test_remote_query()", "permission denied for function test_remote_query");
	require_denied("SELECT * FROM s.granted, test_remote_query()", "permission denied for function test_remote_query");
}
