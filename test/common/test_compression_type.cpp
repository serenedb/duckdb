////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2026 SereneDB GmbH, Berlin, Germany
///
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is SereneDB GmbH, Berlin, Germany
////////////////////////////////////////////////////////////////////////////////

#include "catch.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/enums/compression_type.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/parser.hpp"

namespace duckdb {

static string PrintStatement(const string &sql) {
	auto parser = Parser::GetBuiltinParser();
	parser.ParseQuery(sql);
	REQUIRE(parser.statements.size() == 1);
	return parser.statements[0]->ToString();
}

TEST_CASE("IsSereneDBCompressionType holds exactly the columnstore codec ids", "[compression]") {
	const auto first = static_cast<uint8_t>(CompressionType::COMPRESSION_DICT_LZ4);
	const auto count = static_cast<uint8_t>(CompressionType::COMPRESSION_SERENEDB_COUNT);
	REQUIRE_FALSE(IsSereneDBCompressionType(static_cast<CompressionType>(first - 1)));
	REQUIRE(IsSereneDBCompressionType(CompressionType::COMPRESSION_DICT_LZ4));
	REQUIRE(IsSereneDBCompressionType(static_cast<CompressionType>(count - 1)));
	REQUIRE_FALSE(IsSereneDBCompressionType(CompressionType::COMPRESSION_SERENEDB_COUNT));
}

TEST_CASE("The columnstore codecs' names parse back to their ids", "[compression]") {
	const auto first = static_cast<uint8_t>(CompressionType::COMPRESSION_DICT_LZ4);
	const auto count = static_cast<uint8_t>(CompressionType::COMPRESSION_SERENEDB_COUNT);
	for (auto id = first; id < count; id++) {
		const auto type = static_cast<CompressionType>(id);
		CAPTURE(CompressionTypeToString(type));
		REQUIRE(EnumUtil::FromString<CompressionType>(CompressionTypeToString(type)) == type);
	}
}

TEST_CASE("Statements print a column's codec with its level", "[compression]") {
	const duckdb::vector<string> statements {
	    "CREATE TABLE t (c VARCHAR USING COMPRESSION zstd(compression_level = 3))",
	    "ALTER TABLE t ADD COLUMN c VARCHAR USING COMPRESSION zstd(compression_level = 3)",
	    "ALTER TABLE t ALTER COLUMN c SET COMPRESSION zstd(compression_level = 3)"};
	for (auto &statement : statements) {
		CAPTURE(statement);
		const auto printed = PrintStatement(statement);
		CAPTURE(printed);
		REQUIRE(StringUtil::Contains(printed, "COMPRESSION ZSTD(compression_level = 3)"));
		REQUIRE(PrintStatement(printed) == printed);
	}
	const auto printed = PrintStatement("ALTER TABLE t ALTER COLUMN c SET COMPRESSION DEFAULT");
	REQUIRE(StringUtil::Contains(printed, "SET COMPRESSION DEFAULT"));
	REQUIRE(PrintStatement(printed) == printed);
}

} // namespace duckdb
