#include "catch.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

using namespace duckdb;

static void ScalarNoMatch(optional_ptr<ClientContext> context, const FunctionSet<ScalarFunction> &functions,
                          const vector<LogicalType> &arguments,
                          const vector<pair<Identifier, LogicalType>> &named_arguments) {
}

static void TableNoMatch(optional_ptr<ClientContext> context, const FunctionSet<TableFunction> &functions,
                         const vector<LogicalType> &arguments,
                         const vector<pair<Identifier, LogicalType>> &named_arguments) {
}

TEST_CASE("A copy of a function's create info keeps the error of a call no overload accepts", "[api][function_set]") {
	ScalarFunctionSet scalars("scalar_no_match");
	scalars.AddFunction(ScalarFunction({LogicalType::INTEGER}, LogicalType::INTEGER, nullptr));
	scalars.no_match_error = ScalarNoMatch;
	CreateScalarFunctionInfo scalar_info(std::move(scalars));
	REQUIRE((scalar_info.Copy()->Cast<CreateScalarFunctionInfo>().functions.no_match_error == ScalarNoMatch));

	TableFunctionSet tables("table_no_match");
	tables.AddFunction(TableFunction({LogicalType::INTEGER}, nullptr));
	tables.no_match_error = TableNoMatch;
	CreateTableFunctionInfo table_info(std::move(tables));
	REQUIRE((table_info.Copy()->Cast<CreateTableFunctionInfo>().functions.no_match_error == TableNoMatch));
}
