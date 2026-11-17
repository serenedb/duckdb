#include "duckdb/parser/parsed_data/alter_scalar_function_info.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// AlterScalarFunctionInfo
//===--------------------------------------------------------------------===//
AlterScalarFunctionInfo::AlterScalarFunctionInfo(AlterScalarFunctionType type, const AlterEntryData &data)
    : AlterInfo(AlterType::ALTER_SCALAR_FUNCTION, data.GetQualifiedName(), data.if_not_found),
      alter_scalar_function_type(type) {
}
AlterScalarFunctionInfo::~AlterScalarFunctionInfo() {
}

CatalogType AlterScalarFunctionInfo::GetCatalogType() const {
	return CatalogType::SCALAR_FUNCTION_ENTRY;
}

//===--------------------------------------------------------------------===//
// AddScalarFunctionOverloadInfo
//===--------------------------------------------------------------------===//
AddScalarFunctionOverloadInfo::AddScalarFunctionOverloadInfo(const AlterEntryData &data,
                                                             unique_ptr<CreateScalarFunctionInfo> new_overloads_p)
    : AlterScalarFunctionInfo(AlterScalarFunctionType::ADD_FUNCTION_OVERLOADS, data),
      new_overloads(std::move(new_overloads_p)) {
	this->allow_internal = true;
}

AddScalarFunctionOverloadInfo::~AddScalarFunctionOverloadInfo() {
}

unique_ptr<AlterInfo> AddScalarFunctionOverloadInfo::Copy() const {
	return make_uniq_base<AlterInfo, AddScalarFunctionOverloadInfo>(
	    GetAlterEntryData(), unique_ptr_cast<CreateInfo, CreateScalarFunctionInfo>(new_overloads->Copy()));
}

string AddScalarFunctionOverloadInfo::ToString() const {
	throw NotImplementedException("NOT PARSABLE CURRENTLY");
}

//===--------------------------------------------------------------------===//
// RenameScalarFunctionInfo
//===--------------------------------------------------------------------===//
RenameScalarFunctionInfo::RenameScalarFunctionInfo()
    : AlterScalarFunctionInfo(AlterScalarFunctionType::RENAME_SCALAR_FUNCTION, AlterEntryData()) {
}

RenameScalarFunctionInfo::RenameScalarFunctionInfo(const AlterEntryData &data, Identifier new_name_p)
    : AlterScalarFunctionInfo(AlterScalarFunctionType::RENAME_SCALAR_FUNCTION, data), new_name(std::move(new_name_p)) {
}

RenameScalarFunctionInfo::~RenameScalarFunctionInfo() {
}

CatalogType RenameScalarFunctionInfo::GetCatalogType() const {
	return entry_catalog_type;
}

vector<CatalogType> RenameScalarFunctionInfo::GetEntryLookupTypes() const {
	return {CatalogType::MACRO_ENTRY, CatalogType::TABLE_MACRO_ENTRY};
}

void RenameScalarFunctionInfo::SetResolvedEntryType(CatalogType type) {
	entry_catalog_type = type;
}

unique_ptr<AlterInfo> RenameScalarFunctionInfo::Copy() const {
	auto result = make_uniq<RenameScalarFunctionInfo>(GetAlterEntryData(), new_name);
	result->entry_catalog_type = entry_catalog_type;
	return std::move(result);
}

string RenameScalarFunctionInfo::ToString() const {
	string result = "ALTER FUNCTION ";
	if (if_not_found == OnEntryNotFound::RETURN_NULL) {
		result += "IF EXISTS ";
	}
	result += GetQualifiedName().ToString(QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA);
	return result + " RENAME TO " + SQLIdentifier(new_name) + ";";
}

} // namespace duckdb
