#include "catch.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_tablespace_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"

namespace duckdb {

namespace {

unique_ptr<SQLStatement> ParseOwnerStatement(const string &query) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(query);
	REQUIRE(parser.statements.size() == 1);
	return std::move(parser.statements[0]);
}

string SubscriptionOwner(const string &role) {
	auto statement = ParseOwnerStatement("ALTER SUBSCRIPTION sub OWNER TO " + role);
	return statement->Cast<AlterStatement>().info->Cast<AlterPermissionsInfo>().new_owner.ToString();
}

string TablespaceOwner(const string &role) {
	auto statement = ParseOwnerStatement("CREATE TABLESPACE ts OWNER " + role + " LOCATION '/tmp'");
	return statement->Cast<CreateStatement>().info->Cast<CreateTablespaceInfo>().owner.ToString();
}

string TableOwner(const string &role) {
	auto statement = ParseOwnerStatement("ALTER TABLE tbl OWNER TO " + role);
	return statement->Cast<AlterStatement>().info->Cast<AlterPermissionsInfo>().new_owner.ToString();
}

} // namespace

TEST_CASE("An owner is the role named as written, or a role keyword", "[parser]") {
	for (auto owner : {SubscriptionOwner, TablespaceOwner, TableOwner}) {
		REQUIRE(owner("reporter") == "reporter");
		REQUIRE(owner("\"Reporter\"") == "Reporter");
		REQUIRE(owner("admin") == "\"admin\"");
		REQUIRE(owner("current_user") == "CURRENT_USER");
		REQUIRE(owner("SESSION_USER") == "SESSION_USER");
		REQUIRE(owner("current_role") == "CURRENT_ROLE");
		REQUIRE(owner("\"CURRENT_USER\"") == "\"CURRENT_USER\"");
		REQUIRE(owner("\"session_user\"") == "\"session_user\"");
	}
}

TEST_CASE("A connection limit is any integer literal", "[parser]") {
	const auto limit = [](const string &literal) {
		auto statement = ParseOwnerStatement("ALTER ROLE reporter CONNECTION LIMIT " + literal);
		return statement->Cast<AlterStatement>().info->Cast<AlterRoleInfo>().conn_limit;
	};
	for (auto &literal : {"16", "1_6", "0x10", "0o20", "0b10000"}) {
		REQUIRE(limit(literal) == 16);
	}
	REQUIRE(limit("-1") == -1);
	REQUIRE_THROWS_WITH(limit("-2"), Catch::Contains("invalid connection limit"));
	REQUIRE_THROWS_WITH(limit("1.5"), Catch::Contains("invalid connection limit"));
}

TEST_CASE("Default privileges name each schema with its path", "[parser]") {
	const string query = "ALTER DEFAULT PRIVILEGES IN SCHEMA a.b, \"x.y\" GRANT SELECT ON TABLES TO reporter;";
	const auto text = ParseOwnerStatement(query)->ToString();
	REQUIRE(text == query);
	REQUIRE(ParseOwnerStatement(text)->ToString() == query);
}

} // namespace duckdb
