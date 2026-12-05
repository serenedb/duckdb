#include "catch.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"

using namespace duckdb;

TEST_CASE("Adding a string over the maximum string size fails before its length is narrowed", "[string]") {
	Vector vector(LogicalType::VARCHAR);
	const char data[] = "x";
	const idx_t size = string_t::MAX_STRING_SIZE + 1;
	REQUIRE_THROWS_MATCHES(
	    StringVector::AddString(vector, data, size), std::exception,
	    ExceptionMatches(ExceptionType::OBJECT_SIZE, Catch::Contains("Cannot create a string of size")));
	REQUIRE_THROWS_MATCHES(
	    StringVector::AddStringOrBlob(vector, data, size), std::exception,
	    ExceptionMatches(ExceptionType::OBJECT_SIZE, Catch::Contains("Cannot create a string of size")));
	REQUIRE_THROWS_MATCHES(
	    StringVector::AddString(vector, std::string_view(data, size)), std::exception,
	    ExceptionMatches(ExceptionType::OBJECT_SIZE, Catch::Contains("Cannot create a string of size")));
	REQUIRE_THROWS_MATCHES(
	    string_t::Safe({data, size}), std::exception,
	    ExceptionMatches(ExceptionType::OBJECT_SIZE, Catch::Contains("Cannot create a string of size")));
	REQUIRE(StringVector::AddString(vector, data, 1).GetString() == "x");
	REQUIRE(string_t::Safe(data).GetString() == "x");
}
