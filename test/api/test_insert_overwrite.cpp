#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

unique_ptr<InsertQueryNode> ParseInsert(const string &sql) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	REQUIRE(parser.statements.size() == 1);
	return std::move(parser.statements[0]->Cast<InsertStatement>().node);
}

class OverwriteTestCatalog : public DuckCatalog {
public:
	OverwriteTestCatalog(AttachedDatabase &db, bool supports_overwrite)
	    : DuckCatalog(db), supports_overwrite(supports_overwrite) {
	}

	using DuckCatalog::RemoteExecute;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	bool SupportsInsertOverwrite() const override {
		return supports_overwrite;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		auto result = make_uniq<ExpressionListRef>();
		result->alias = "remote_result";
		result->values.emplace_back();
		result->values.back().push_back(ConstantExpression::String(node->ToString()));
		return std::move(result);
	}

private:
	bool supports_overwrite;
};

} // namespace

TEST_CASE("INSERT OVERWRITE is printed as it was parsed", "[api][parser]") {
	vector<pair<string, string>> statements {
	    {"INSERT OVERWRITE t VALUES (1, 2)", "INSERT OVERWRITE t (VALUES (1, 2))"},
	    {"INSERT OVERWRITE TABLE s.t BY POSITION SELECT 1", "INSERT OVERWRITE s.t SELECT 1"},
	    {"INSERT OVERWRITE t PARTITION (p) BY NAME SELECT 1 AS a",
	     "INSERT OVERWRITE t PARTITION (p) BY NAME SELECT 1 AS a"},
	    {R"(INSERT OVERWRITE t PARTITION (p = 1 + 1, "Two Words" = 'x', "select") (a, "b c") SELECT 1, 2)",
	     R"(INSERT OVERWRITE t PARTITION (p = (1 + 1), "Two Words" = 'x', "select") (a, "b c") SELECT 1, 2)"},
	};
	for (auto &entry : statements) {
		INFO(entry.first);
		auto original = ParseInsert(entry.first);
		auto printed = original->ToString();
		REQUIRE(printed == entry.second);
		REQUIRE(ParseInsert(printed)->Equals(original.get()));
	}
}

TEST_CASE("INSERT OVERWRITE is copied, compared and serialized with its PARTITION clause", "[api][parser]") {
	auto original =
	    ParseInsert("WITH src AS (SELECT 1 AS a) INSERT OVERWRITE t PARTITION (p = 1, q) (a) SELECT a FROM src");
	REQUIRE(original->overwrite);
	REQUIRE(original->partition_entries.size() == 2);
	REQUIRE(ParseInsert(original->ToString())->Equals(original.get()));

	auto copy = original->Copy();
	REQUIRE(copy->Equals(original.get()));
	REQUIRE(copy->Cast<InsertQueryNode>().partition_entries[0].value.get() !=
	        original->partition_entries[0].value.get());

	{
		Allocator allocator;
		MemoryStream stream(allocator);
		SerializationOptions options;
		options.storage_compatibility = StorageCompatibility::SereneDBLatest();
		BinarySerializer::Serialize(*original, stream, options);
		stream.Rewind();
		REQUIRE(BinaryDeserializer::Deserialize<QueryNode>(stream)->Equals(original.get()));
	}
	for (auto compatibility : {StorageCompatibility::DuckDBDefault(), StorageCompatibility::DuckDBLatest()}) {
		Allocator allocator;
		MemoryStream stream(allocator);
		SerializationOptions options;
		options.storage_compatibility = compatibility;
		REQUIRE_THROWS_WITH(
		    BinarySerializer::Serialize(*original, stream, options),
		    Catch::Matchers::Contains("Cannot write overwrite to a database file with DuckDB storage version"));
	}

	for (auto sql : {"INSERT INTO t (a) SELECT a FROM src", "INSERT OVERWRITE t (a) SELECT a FROM src",
	                 "INSERT OVERWRITE t PARTITION (p = 1) (a) SELECT a FROM src",
	                 "INSERT OVERWRITE t PARTITION (p = 2, q) (a) SELECT a FROM src",
	                 "INSERT OVERWRITE t PARTITION (p, q) (a) SELECT a FROM src",
	                 "INSERT OVERWRITE t PARTITION (p = 1, r) (a) SELECT a FROM src"}) {
		INFO(sql);
		REQUIRE_FALSE(original->Equals(ParseInsert(string("WITH src AS (SELECT 1 AS a) ") + sql).get()));
	}
}

TEST_CASE("INSERT OVERWRITE is refused as the body of a CTE that was not parsed", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(a INTEGER)"));
	auto statements = con.ExtractStatements("WITH written AS (INSERT INTO t VALUES (1)) SELECT 1");
	REQUIRE(statements.size() == 1);
	auto &cte = *statements[0]->Cast<SelectStatement>().node->cte_map.map["written"];
	cte.query_node->Cast<InsertQueryNode>().overwrite = true;
	auto result = con.Query(std::move(statements[0]));
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "INSERT OVERWRITE cannot be used in a WITH clause"));
	result = con.Query("SELECT count(*) FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {0}));
}

TEST_CASE("INSERT OVERWRITE is sent to a remote catalog that supports it, and only to one", "[api]") {
	DBConfig config;
	auto storage = make_shared_ptr<StorageExtension>();
	storage->attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &name,
	                     AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
		info.path = IN_MEMORY_PATH;
		return make_uniq<OverwriteTestCatalog>(db, name == "overwriting");
	};
	storage->create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
	                                         Catalog &) -> unique_ptr<TransactionManager> {
		return make_uniq<DuckTransactionManager>(db);
	};
	StorageExtension::Register(config, "test_overwrite", std::move(storage));
	DuckDB db(nullptr, &config);
	Connection con(db);
	for (string name : {"overwriting", "plain"}) {
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + name + "' AS " + name + " (TYPE test_overwrite)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + ".t (a INTEGER, p INTEGER)"));
	}

	auto result = con.Query("INSERT OVERWRITE overwriting.t PARTITION (p = 1) BY NAME SELECT 42 AS a");
	REQUIRE_NO_FAIL(*result);
	auto received = ParseInsert(result->Fetch()->GetValue(0, 0).GetValue<string>());
	REQUIRE(received->Equals(ParseInsert("INSERT OVERWRITE t PARTITION (p = 1) BY NAME SELECT 42 AS a").get()));

	for (string sql : {"INSERT OVERWRITE plain.t VALUES (1, 2)", "INSERT OVERWRITE plain.t PARTITION (p = 1) SELECT 1",
	                   "EXPLAIN INSERT OVERWRITE plain.t VALUES (1, 2)",
	                   "PREPARE overwrite_t AS INSERT OVERWRITE plain.t VALUES (1, 2)"}) {
		INFO(sql);
		result = con.Query(sql);
		REQUIRE_FAIL(result);
		REQUIRE(StringUtil::Contains(result->GetError(),
		                             "INSERT OVERWRITE is not supported for tables of database \"plain\""));
	}
	result = con.Query("INSERT INTO plain.t VALUES (1, 2)");
	REQUIRE_NO_FAIL(*result);
	received = ParseInsert(result->Fetch()->GetValue(0, 0).GetValue<string>());
	REQUIRE(received->Equals(ParseInsert("INSERT INTO t VALUES (1, 2)").get()));
}
