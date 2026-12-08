#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_roles.hpp"
#include "duckdb/catalog/permissions.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

using namespace duckdb;

namespace {

struct TestValueData : public TableFunctionData {
	explicit TestValueData(string value_p) : value(std::move(value_p)) {
	}

	string value;
};

struct TestValueState : public GlobalTableFunctionState {
	explicit TestValueState(string value_p) : value(std::move(value_p)) {
	}

	string value;
	bool done = false;
};

void ScanTestValue(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<TestValueState>();
	if (!state.done) {
		output.data[0].Append(Value(state.value));
	}
	output.SetChildCardinality(state.done ? 0 : 1);
	state.done = true;
}

void BindTestValue(vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("value");
}

unique_ptr<FunctionData> ActingRoleBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                        vector<Identifier> &names) {
	BindTestValue(return_types, names);
	return make_uniq<TestValueData>(string());
}

unique_ptr<GlobalTableFunctionState> ActingRoleInit(ClientContext &context, TableFunctionInitInput &input) {
	const auto role = Role(context, input.bound_role).role;
	return make_uniq<TestValueState>(string(context.security.snapshot->NameOf(role)));
}

unique_ptr<FunctionData> SQLInBindBind(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	BindTestValue(return_types, names);
	auto con = Connection::CreateInTransaction(context);
	auto result = con.Query(StringValue::Get(input.inputs[0]));
	if (result->HasError()) {
		result->ThrowError();
	}
	return make_uniq<TestValueData>(result->Collection().GetValue(0, 0).ToString());
}

unique_ptr<GlobalTableFunctionState> SQLInBindInit(ClientContext &, TableFunctionInitInput &input) {
	return make_uniq<TestValueState>(input.bind_data->Cast<TestValueData>().value);
}

string VisibleCredentials(ClientContext &context, const string &path) {
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	const bool secret = SecretManager::Get(context).LookupSecret(transaction, path, "http").HasMatch();
	Value token;
	const bool setting = context.GetContext().TryGetCurrentSetting(Identifier("test_token"), token);
	return string(secret ? "secret" : "-") + " " + (setting ? "setting" : "-");
}

unique_ptr<FunctionData> CredentialsBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	BindTestValue(return_types, names);
	const auto path = StringValue::Get(input.inputs[0]);
	context.CheckFileAccess(path, RoleCapability::ReadServerFiles);
	return make_uniq<TestValueData>(VisibleCredentials(context, path));
}

unique_ptr<GlobalTableFunctionState> CredentialsInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<TestValueState>(input.bind_data->Cast<TestValueData>().value + ", " +
	                                 VisibleCredentials(context, "/files/data.csv"));
}

unique_ptr<DuckDB> RoleDatabase() {
	DBConfig config;
	UseTestRoles(config);
	config.credential_settings.insert(Identifier("test_token"));
	auto db = make_uniq<DuckDB>(nullptr, &config);
	PublishTestRoles(*db);
	ExtensionLoader loader(*db->instance, "test_roles");
	loader.RegisterFunction(TableFunction("acting_role", {}, ScanTestValue, ActingRoleBind, ActingRoleInit));
	loader.RegisterFunction(
	    TableFunction("sql_in_bind", {LogicalType::VARCHAR}, ScanTestValue, SQLInBindBind, SQLInBindInit));
	loader.RegisterFunction(
	    TableFunction("visible_credentials", {LogicalType::VARCHAR}, ScanTestValue, CredentialsBind, CredentialsInit));
	return db;
}

void RequireValue(Connection &con, const string &query, const Value &expected) {
	INFO(query);
	auto result = con.Query(query);
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {expected}));
}

void RequireDenied(Connection &con, const string &query, const string &message) {
	INFO(query);
	auto result = con.Query(query);
	REQUIRE_FAIL(result);
	REQUIRE_THAT(result->GetError(), Catch::Matchers::Contains(message));
}

} // namespace

TEST_CASE("The body of a SECURITY DEFINER function acts as its owner with its own search path", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection reader(*db);
	ActAs(admin, TEST_ADMIN);
	REQUIRE_NO_FAIL(admin.Query("CREATE SCHEMA evil AUTHORIZATION reader"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE log(i INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE FUNCTION helper(i INTEGER) RETURNS VARCHAR LANGUAGE sql RETURN 'definer'"));
	REQUIRE_NO_FAIL(admin.Query("CREATE FUNCTION acting() RETURNS SETOF VARCHAR LANGUAGE sql SECURITY DEFINER "
	                            "AS 'SELECT * FROM acting_role()'"));
	ActAs(reader, TEST_READER);
	REQUIRE_NO_FAIL(
	    reader.Query("CREATE FUNCTION evil.helper(i INTEGER) RETURNS VARCHAR LANGUAGE sql RETURN 'caller'"));
	REQUIRE_NO_FAIL(reader.Query("USE evil"));

	SECTION("table functions") {
		RequireValue(reader, "SELECT * FROM acting_role()", "reader");
		RequireValue(reader, "SELECT * FROM main.acting()", "admin");
		RequireValue(reader, "SELECT (SELECT max(value) FROM acting_role()) || ' ' || (SELECT * FROM main.acting())",
		             "reader admin");
	}
	SECTION("the RETURNING list of a statement in the body") {
		REQUIRE_NO_FAIL(admin.Query("CREATE FUNCTION add_entry(x INTEGER) RETURNS SETOF VARCHAR LANGUAGE sql "
		                            "SECURITY DEFINER SET search_path TO 'main' "
		                            "AS 'INSERT INTO log VALUES (x) RETURNING helper(i)'"));
		RequireValue(reader, "SELECT helper(1)", "caller");
		RequireValue(reader, "SELECT * FROM main.add_entry(1)", "definer");
		RequireDenied(reader, "INSERT INTO main.log VALUES (1)", "Table with name log does not exist");
		REQUIRE_NO_FAIL(admin.Query("CREATE TABLE statements(i INTEGER)"));
		REQUIRE_NO_FAIL(admin.Query("CREATE TRIGGER count_statements AFTER INSERT ON log FOR EACH STATEMENT "
		                            "INSERT INTO statements VALUES (1)"));
		RequireValue(reader, "SELECT * FROM main.add_entry(2)", "definer");
		RequireValue(admin, "SELECT count(*) FROM log", Value::BIGINT(2));
		RequireValue(admin, "SELECT count(*) FROM statements", Value::BIGINT(1));
	}
	SECTION("queries on connections that a function opens") {
		REQUIRE_NO_FAIL(admin.Query("INSERT INTO log VALUES (1)"));
		REQUIRE_NO_FAIL(admin.Query("CREATE FUNCTION count_log() RETURNS SETOF VARCHAR LANGUAGE sql "
		                            "SECURITY DEFINER SET search_path TO 'main' "
		                            "AS 'SELECT * FROM sql_in_bind(''SELECT count(*) FROM log'')'"));
		RequireDenied(reader, "SELECT * FROM sql_in_bind('SELECT count(*) FROM main.log')",
		              "Table with name log does not exist");
		RequireValue(reader, "SELECT * FROM sql_in_bind('SELECT helper(1)')", "caller");
		RequireValue(reader, "SELECT * FROM main.count_log()", "1");
		if (db->ExtensionIsLoaded("json")) {
			const string query = "SELECT * FROM json_execute_serialized_sql("
			                     "json_serialize_sql('SELECT count(*) FROM main.log'))";
			RequireDenied(reader, query, "Table with name log does not exist");
			RequireValue(admin, query, Value::BIGINT(1));
		}
	}
}

TEST_CASE("EXPLAIN (SQL) shows no body that a role may not see", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection reader(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(reader, TEST_READER);
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE numbers(i INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE FUNCTION masked(x INTEGER) RETURNS VARCHAR LANGUAGE sql SECURITY DEFINER "
	                            "RETURN CASE WHEN x = 42 THEN 'secret' ELSE 'none' END"));
	REQUIRE_NO_FAIL(admin.Query("CREATE SECURE VIEW masked_numbers AS SELECT masked(i) AS m FROM numbers"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON numbers TO reader"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON masked_numbers TO reader"));

	const auto explained = [](Connection &con, const string &query) {
		INFO(query);
		auto result = con.Query("EXPLAIN (SQL) " + query);
		REQUIRE_NO_FAIL(*result);
		return result->Collection().GetValue(result->ColumnCount() - 1, 0).ToString();
	};
	REQUIRE_NO_FAIL(reader.Query("SELECT masked(i) FROM numbers"));
	RequireDenied(reader, "EXPLAIN (SQL) SELECT masked(i) FROM numbers", "it calls a SECURITY DEFINER function");
	REQUIRE_THAT(explained(admin, "SELECT masked(i) FROM numbers"), Catch::Matchers::Contains("secret"));
	for (auto con : {&admin, &reader}) {
		const auto sql = explained(*con, "SELECT m FROM masked_numbers");
		REQUIRE_THAT(sql, Catch::Matchers::Contains("masked_numbers"));
		REQUIRE_THAT(sql, !Catch::Matchers::Contains("secret"));
	}
	RequireDenied(reader, "EXPLAIN (SQL) SELECT m, masked(1) FROM masked_numbers",
	              "it calls a SECURITY DEFINER function");
}

TEST_CASE("Files are read and written by roles that may do it", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection reader(*db);
	Connection loader(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(reader, TEST_READER);
	ActAs(loader, TEST_LOADER);
	const auto path = TestCreatePath("test_roles_read.csv");
	const auto written = TestCreatePath("test_roles_written.csv");
	REQUIRE_NO_FAIL(admin.Query("COPY (SELECT 42 AS i) TO '" + path + "' (HEADER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE SCHEMA own AUTHORIZATION reader"));
	REQUIRE_NO_FAIL(admin.Query("CREATE VIEW file_view AS SELECT i FROM read_csv('" + path + "')"));
	REQUIRE_NO_FAIL(admin.Query("CREATE FUNCTION read_file() RETURNS SETOF BIGINT LANGUAGE sql SECURITY DEFINER "
	                            "AS 'SELECT i FROM read_csv(''" +
	                            path + "'')'"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON file_view TO reader"));
	REQUIRE_NO_FAIL(reader.Query("CREATE TABLE own.copied(i BIGINT)"));

	const auto denied = "permission denied to access";
	for (auto &query :
	     {"SELECT * FROM read_csv('" + path + "')", "SELECT * FROM read_csv(['" + path + "'])",
	      "SELECT * FROM read_csv('" + TestCreatePath("test_roles_rea?.csv") + "')", "SELECT * FROM '" + path + "'",
	      "SELECT * FROM sniff_csv('" + path + "')", "SELECT * FROM read_text('" + path + "')",
	      "SELECT * FROM glob('" + path + "')", "COPY own.copied FROM '" + path + "'",
	      "COPY own.copied TO '" + written + "'", "EXPLAIN SELECT * FROM read_csv('" + path + "')"}) {
		RequireDenied(reader, query, denied);
	}
	RequireValue(reader, "SELECT * FROM file_view", Value::BIGINT(42));
	RequireValue(reader, "SELECT * FROM read_file()", Value::BIGINT(42));
	REQUIRE_NO_FAIL(reader.Query("PREPARE from_view AS SELECT i + $1 FROM file_view"));
	RequireValue(reader, "EXECUTE from_view(1)", Value::BIGINT(43));
	RequireValue(reader, "EXECUTE from_view(2)", Value::BIGINT(44));
	RequireDenied(reader, "SELECT * FROM file_view, read_csv('" + path + "')", denied);

	RequireValue(loader, "SELECT i FROM read_csv('" + path + "')", Value::BIGINT(42));
	RequireValue(loader, "SELECT i FROM '" + path + "'", Value::BIGINT(42));
	RequireDenied(loader, "COPY (SELECT 1) TO '" + written + "'", denied);
	RequireDenied(loader, "SELECT * FROM file_view", "Table with name file_view does not exist");
}

TEST_CASE("Secrets and credential settings are used for superusers only", "[api][roles]") {
	auto db = RoleDatabase();
	DBConfig::GetConfig(*db->instance)
	    .AddExtensionOption(Identifier("test_token"), "A token", LogicalType::VARCHAR, Value());
	Connection admin(*db);
	Connection reader(*db);
	Connection loader(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(reader, TEST_READER);
	ActAs(loader, TEST_LOADER);
	REQUIRE_NO_FAIL(admin.Query("CREATE SECRET files (TYPE http, SCOPE '/files')"));
	REQUIRE_NO_FAIL(admin.Query("SET GLOBAL test_token = 'key'"));
	REQUIRE_NO_FAIL(admin.Query("CREATE VIEW credentials AS SELECT * FROM visible_credentials('/files/data.csv')"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON credentials TO reader"));

	const string query = "SELECT * FROM visible_credentials('/files/data.csv')";
	RequireValue(admin, query, "secret setting, secret setting");
	RequireValue(loader, query, "- -, - -");
	RequireDenied(reader, query, "permission denied to access");
	RequireValue(reader, "SELECT * FROM credentials", "secret setting, secret setting");
	RequireDenied(reader, "CREATE SECRET own (TYPE http)", "permission denied");
	RequireDenied(loader, "DROP SECRET files", "permission denied");
}

TEST_CASE("The filter query of a file acts as the role that the scan was bound for", "[api][roles]") {
	auto db = RoleDatabase();
	if (!db->ExtensionIsLoaded("parquet")) {
		return;
	}
	Connection admin(*db);
	Connection loader(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(loader, TEST_LOADER);
	const auto path = TestCreatePath("test_roles_filtered.parquet");
	const auto scan = "read_parquet([{'filename': '" + path +
	                  "', 'filter_query': 'SELECT row_start, row_end, NULL::BIT FROM kept'}])";
	REQUIRE_NO_FAIL(admin.Query("COPY (SELECT i AS a FROM range(10) t(i)) TO '" + path + "' (FORMAT parquet)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE kept(row_start BIGINT, row_end BIGINT)"));
	REQUIRE_NO_FAIL(admin.Query("INSERT INTO kept VALUES (2, 5)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE VIEW filtered AS SELECT a FROM " + scan));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON filtered TO loader"));
	REQUIRE_NO_FAIL(admin.Query("CREATE SCHEMA own AUTHORIZATION loader"));
	REQUIRE_NO_FAIL(loader.Query("USE own"));

	RequireDenied(loader, "SELECT count(*) FROM " + StringUtil::Replace(scan, "kept", "main.kept"),
	              "Table with name kept does not exist");
	RequireValue(loader, "SELECT sum(a)::BIGINT FROM main.filtered", Value::BIGINT(9));
	RequireValue(loader, "WITH f AS (SELECT a FROM main.filtered) SELECT count(*) FROM f x, f y", Value::BIGINT(9));
	RequireDenied(loader, "SELECT (SELECT count(a) FROM main.filtered), (SELECT max(a) FROM " + scan + ")", "kept");
	REQUIRE_NO_FAIL(loader.Query("CREATE TABLE kept AS SELECT 0::BIGINT AS row_start, 1::BIGINT AS row_end"));
	RequireValue(loader, "SELECT (SELECT count(a) FROM main.filtered) * 10 + (SELECT count(a) FROM " + scan + ")",
	             Value::BIGINT(31));
}

TEST_CASE("A prepared statement is checked for the role that executes it", "[api][roles]") {
	auto db = RoleDatabase();
	Connection con(*db);
	ActAs(con, TEST_ADMIN);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE numbers AS SELECT 42 AS i"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE granted AS SELECT 43 AS i"));
	REQUIRE_NO_FAIL(con.Query("GRANT SELECT ON granted TO reader"));
	REQUIRE_NO_FAIL(con.Query("PREPARE p AS SELECT i FROM numbers"));
	RequireValue(con, "EXECUTE p", 42);
	auto prepared = con.Prepare("SELECT i FROM numbers");
	auto granted = con.Prepare("SELECT i FROM granted");
	REQUIRE(!prepared->HasError());

	ActAs(con, TEST_READER);
	RequireDenied(con, "EXECUTE p", "Table with name numbers does not exist");
	auto result = prepared->Execute();
	REQUIRE_FAIL(result);
	REQUIRE_THAT(result->GetError(), Catch::Matchers::Contains("Table with name numbers does not exist"));
	result = granted->Execute();
	REQUIRE(CHECK_COLUMN(result, 0, {43}));

	ActAs(con, TEST_ADMIN);
	RequireValue(con, "EXECUTE p", 42);
	REQUIRE_NO_FAIL(con.Query("REVOKE SELECT ON granted FROM reader"));
	ActAs(con, TEST_READER);
	result = granted->Execute();
	REQUIRE_FAIL(result);
	REQUIRE_THAT(result->GetError(), Catch::Matchers::Contains("Table with name granted does not exist"));
}

TEST_CASE("COPY FROM DATABASE keeps owners and privileges", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection reader(*db);
	Connection writer(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(reader, TEST_READER);
	ActAs(writer, TEST_WRITER);
	REQUIRE_NO_FAIL(admin.Query("ATTACH ':memory:' AS source"));
	REQUIRE_NO_FAIL(admin.Query("ATTACH ':memory:' AS target"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE source.numbers(i INTEGER, j INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("INSERT INTO source.numbers VALUES (42, 43)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE VIEW source.doubled AS SELECT i * 2 AS i FROM numbers"));
	REQUIRE_NO_FAIL(admin.Query("ALTER TABLE source.numbers OWNER TO writer"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT (i) ON source.numbers TO reader"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON source.doubled TO reader"));

	RequireDenied(writer, "COPY FROM DATABASE source TO target", "permission denied");
	REQUIRE_NO_FAIL(admin.Query("COPY FROM DATABASE source TO target"));
	for (auto &database : {"source", "target"}) {
		const string name = database;
		RequireValue(reader, "SELECT i FROM " + name + ".numbers", 42);
		RequireDenied(reader, "SELECT j FROM " + name + ".numbers", "permission denied for table numbers");
		RequireValue(writer, "SELECT j FROM " + name + ".numbers", 43);
		RequireValue(reader, "SELECT i FROM " + name + ".doubled", 84);
		RequireDenied(writer, "SELECT i FROM " + name + ".doubled", "Table with name doubled does not exist");
		RequireDenied(reader, "DROP TABLE " + name + ".numbers", "must be owner of table numbers");
	}
	REQUIRE_NO_FAIL(writer.Query("DROP TABLE target.numbers CASCADE"));
}

TEST_CASE("Only the defaults that a statement evaluates need privileges for their functions", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection writer(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(writer, TEST_WRITER);
	REQUIRE_NO_FAIL(admin.Query("CREATE FUNCTION seven() RETURNS INTEGER LANGUAGE sql RETURN 7"));
	REQUIRE_NO_FAIL(admin.Query("REVOKE EXECUTE ON FUNCTION seven() FROM PUBLIC"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE defaulted(a INTEGER DEFAULT seven(), b INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT, INSERT, UPDATE ON defaulted TO writer"));

	const string merge = "MERGE INTO defaulted USING (SELECT 3 AS x, 4 AS y) s ON defaulted.a = s.x ";
	const auto denied = "permission denied for function seven";
	REQUIRE_NO_FAIL(writer.Query("INSERT INTO defaulted VALUES (1, 1)"));
	RequireDenied(writer, "INSERT INTO defaulted(b) VALUES (1)", denied);
	REQUIRE_NO_FAIL(writer.Query("UPDATE defaulted SET b = 2"));
	RequireDenied(writer, "UPDATE defaulted SET a = DEFAULT", denied);
	REQUIRE_NO_FAIL(writer.Query(merge + "WHEN NOT MATCHED THEN INSERT (b, a) VALUES (s.y, s.x)"));
	REQUIRE_NO_FAIL(writer.Query(merge + "WHEN MATCHED THEN UPDATE SET b = s.y + 1"));
	RequireDenied(writer, merge + "WHEN MATCHED THEN UPDATE SET a = DEFAULT", denied);
	RequireDenied(writer, merge + "WHEN NOT MATCHED THEN INSERT (b) VALUES (s.y)", denied);
	RequireDenied(writer, merge + "WHEN NOT MATCHED THEN INSERT VALUES (DEFAULT, s.y)", denied);

	REQUIRE_NO_FAIL(admin.Query("GRANT EXECUTE ON FUNCTION seven() TO writer"));
	REQUIRE_NO_FAIL(writer.Query(merge + "WHEN MATCHED THEN UPDATE SET a = DEFAULT"));
	auto result = writer.Query("SELECT a, b FROM defaulted ORDER BY a");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 7}));
	REQUIRE(CHECK_COLUMN(result, 1, {2, 5}));
}

TEST_CASE("ON CONFLICT needs privileges for what it reads and updates", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection writer(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(writer, TEST_WRITER);
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE counters(id INTEGER PRIMARY KEY, hits INTEGER, note VARCHAR)"));
	REQUIRE_NO_FAIL(admin.Query("GRANT INSERT ON counters TO writer"));

	const string insert = "INSERT INTO counters VALUES (1, 1, 'first') ON CONFLICT (id) ";
	const auto denied = "permission denied for table counters";
	RequireDenied(writer, insert + "DO NOTHING", denied);
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT (id), UPDATE (hits) ON counters TO writer"));
	REQUIRE_NO_FAIL(writer.Query(insert + "DO NOTHING"));
	REQUIRE_NO_FAIL(writer.Query(insert + "DO UPDATE SET hits = 2"));
	RequireDenied(writer, insert + "DO UPDATE SET hits = counters.hits + 1", denied);
	RequireDenied(writer, insert + "DO UPDATE SET hits = excluded.hits + 1", denied);
	RequireDenied(writer, insert + "DO UPDATE SET hits = (SELECT excluded.hits)", denied);
	RequireDenied(writer, insert + "DO UPDATE SET hits = 3 WHERE excluded.note = 'first'", denied);
	RequireDenied(writer, insert + "DO UPDATE SET note = 'second'", denied);
	RequireDenied(writer, "INSERT OR REPLACE INTO counters VALUES (1, 4, 'second')", denied);
	REQUIRE_NO_FAIL(writer.Query("INSERT OR REPLACE INTO counters(id, hits) VALUES (1, 4)"));

	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT (hits) ON counters TO writer"));
	REQUIRE_NO_FAIL(writer.Query(insert + "DO UPDATE SET hits = counters.hits + excluded.hits"));
	auto result = admin.Query("SELECT hits, note FROM counters");
	REQUIRE(CHECK_COLUMN(result, 0, {5}));
	REQUIRE(CHECK_COLUMN(result, 1, {"first"}));
}

TEST_CASE("A body resolves the types its options name through its own path, as the role it acts as", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection reader(*db);
	Connection loader(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(reader, TEST_READER);
	ActAs(loader, TEST_LOADER);
	const auto path = TestCreatePath("test_roles_moods.csv");
	const auto scan = [&](const string &type) {
		return "read_csv('" + path + "', types = {'m': '" + type + "'})";
	};
	const auto definer = [](const string &name, const string &body) {
		return "CREATE FUNCTION " + name +
		       "() RETURNS SETOF VARCHAR LANGUAGE sql SECURITY DEFINER SET search_path TO 'hidden' AS '" +
		       StringUtil::Replace(body, "'", "''") + "'";
	};
	REQUIRE_NO_FAIL(admin.Query("COPY (SELECT 'happy' AS m) TO '" + path + "' (HEADER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE SCHEMA hidden"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TYPE hidden.mood AS ENUM ('sad', 'happy')"));
	REQUIRE_NO_FAIL(admin.Query("REVOKE USAGE ON TYPE hidden.mood FROM PUBLIC"));

	REQUIRE_NO_FAIL(admin.Query(definer("read_moods", "SELECT m::VARCHAR FROM " + scan("mood"))));
	RequireValue(reader, "SELECT * FROM read_moods()", "happy");
	RequireDenied(loader, "SELECT * FROM " + scan("hidden.mood"), "Type with name mood does not exist");
	if (db->ExtensionIsLoaded("json")) {
		const auto transform = [](const string &type) {
			return "SELECT (json_transform('{\"m\": \"happy\"}', '{\"m\": \"" + type + "\"}')).m::VARCHAR";
		};
		REQUIRE_NO_FAIL(admin.Query(definer("transform_mood", transform("mood"))));
		RequireValue(reader, "SELECT * FROM transform_mood()", "happy");
		RequireDenied(reader, transform("hidden.mood"), "Type with name mood does not exist");
	}

	REQUIRE_NO_FAIL(admin.Query("CREATE VIEW hidden.moods AS SELECT m::VARCHAR AS m FROM " + scan("mood")));
	REQUIRE_NO_FAIL(admin.Query("CREATE VIEW moods AS SELECT m FROM hidden.moods"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON moods TO reader"));
	RequireValue(reader, "SELECT m FROM moods", "happy");
}

TEST_CASE("A missing entry suggests only names that the role may see", "[api][roles]") {
	auto db = RoleDatabase();
	Connection admin(*db);
	Connection reader(*db);
	ActAs(admin, TEST_ADMIN);
	ActAs(reader, TEST_READER);
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE granted(i INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE secretive(i INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE SCHEMA private"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE private.tucked(i INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TYPE private.mood AS ENUM ('happy')"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON granted TO reader"));

	const auto missing = [&](const string &query, const string &unseen) {
		INFO(query);
		auto result = reader.Query(query);
		REQUIRE_FAIL(result);
		REQUIRE_THAT(result->GetError(), Catch::Matchers::Contains("does not exist"));
		REQUIRE_THAT(result->GetError(), !Catch::Matchers::Contains(unseen));
	};
	missing("SELECT * FROM secretiv", "secretive");
	missing("SELECT * FROM tucked", "private");
	missing("SELECT 'happy'::mood", "private");

	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON secretive TO reader"));
	REQUIRE_NO_FAIL(admin.Query("GRANT SELECT ON private.tucked TO reader"));
	RequireDenied(reader, "SELECT * FROM secretiv", "Did you mean \"secretive\"");
	missing("SELECT * FROM tucked", "private");
	missing("SELECT 'happy'::mood", "private");

	REQUIRE_NO_FAIL(admin.Query("CREATE SCHEMA own AUTHORIZATION reader"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TABLE own.tucked(i INTEGER)"));
	REQUIRE_NO_FAIL(admin.Query("CREATE TYPE own.mood AS ENUM ('happy')"));
	RequireDenied(reader, "SELECT * FROM tucked", "Did you mean \"own.tucked\"");
	RequireDenied(reader, "SELECT 'happy'::mood", "Did you mean \"own.mood\"");
}
