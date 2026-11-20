#include "duckdb/parser/parsed_data/alter_info.hpp"

#include "duckdb/catalog/dependency_list.hpp"

#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/common/sql_identifier.hpp"

namespace duckdb {

string RenameEntryToString(CatalogType entry_type, const string &target, OnEntryNotFound if_not_found,
                           const Identifier &new_name) {
	string result = "ALTER " + ParseInfo::TypeToString(entry_type) + " ";
	if (if_not_found == OnEntryNotFound::RETURN_NULL) {
		result += "IF EXISTS ";
	}
	result += target + " RENAME TO " + SQLIdentifier(new_name) + ";";
	return result;
}

AlterInfo::AlterInfo(AlterType type, QualifiedName name_p, OnEntryNotFound if_not_found)
    : ParseInfo(TYPE), type(type), if_not_found(if_not_found), allow_internal(false),
      qualified_name(std::move(name_p)) {
}

AlterInfo::AlterInfo(AlterType type) : ParseInfo(TYPE), type(type) {
}

AlterInfo::~AlterInfo() {
}

vector<reference<LogicalType>> AlterInfo::GetTypesToBind() {
	return {};
}

vector<CatalogType> AlterInfo::GetEntryLookupTypes() const {
	return {GetCatalogType()};
}

void AlterInfo::SetResolvedEntryType(CatalogType type) {
}

AlterEntryData AlterInfo::GetAlterEntryData() const {
	return AlterEntryData(GetQualifiedName(), if_not_found);
}

DatabaseModificationType AlterInfo::GetModifications() const {
	if (type == AlterType::ALTER_INDEX) {
		return DatabaseModificationType::ALTER_TABLE;
	}
	if (type != AlterType::ALTER_TABLE) {
		return DatabaseModificationType();
	}
	switch (Cast<AlterTableInfo>().alter_table_type) {
	case AlterTableType::RENAME_COLUMN:
	case AlterTableType::RENAME_TABLE:
	case AlterTableType::SET_DEFAULT:
	case AlterTableType::SET_COLUMN_COMPRESSION:
	case AlterTableType::DROP_NOT_NULL:
	case AlterTableType::SET_COLUMN_COMMENT:
	case AlterTableType::RENAME_CONSTRAINT:
	case AlterTableType::SET_TRIGGER_FIRING:
		// the new version of the table keeps the storage of the old one
		return DatabaseModificationType();
	default:
		return DatabaseModificationType::ALTER_TABLE;
	}
}

bool AlterInfo::IsAddUniqueConstraint() const {
	if (type != AlterType::ALTER_TABLE) {
		return false;
	}

	auto &table_info = Cast<AlterTableInfo>();
	if (table_info.alter_table_type != AlterTableType::ADD_CONSTRAINT) {
		return false;
	}

	auto &constraint_info = table_info.Cast<AddConstraintInfo>();
	return constraint_info.constraint->type == ConstraintType::UNIQUE;
}

bool AlterInfo::IsAddPrimaryKey() const {
	if (!IsAddUniqueConstraint()) {
		return false;
	}

	auto &table_info = Cast<AlterTableInfo>();
	auto &constraint_info = table_info.Cast<AddConstraintInfo>();
	return constraint_info.constraint->Cast<UniqueConstraint>().IsPrimaryKey();
}

} // namespace duckdb
