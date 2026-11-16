#include "duckdb/parser/parsed_data/create_database_info.hpp"

#include <algorithm>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

CreateDatabaseInfo::CreateDatabaseInfo() : CreateInfo(CatalogType::DATABASE_ENTRY, Identifier::InvalidSchema()) {
}

unique_ptr<CreateInfo> CreateDatabaseInfo::Copy() const {
	auto result = make_uniq<CreateDatabaseInfo>();
	CopyProperties(*result);
	result->options = options;
	return std::move(result);
}

string CreateDatabaseInfo::ToString() const {
	string result = GetCreatePrefix("DATABASE") + SQLIdentifier::ToString(GetQualifiedName().Name());
	if (!options.empty()) {
		vector<string> options_sql;
		for (auto &option : options) {
			options_sql.push_back(StringUtil::Upper(option.first) + " = " + option.second.ToSQLString());
		}
		std::sort(options_sql.begin(), options_sql.end());
		result += " WITH (" + StringUtil::Join(options_sql, ", ") + ")";
	}
	return result + ";";
}

} // namespace duckdb
