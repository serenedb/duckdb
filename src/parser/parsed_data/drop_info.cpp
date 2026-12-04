#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/macro_function.hpp"
#include "duckdb/parser/parsed_data/extra_drop_info.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"

namespace duckdb {

DropInfo::DropInfo() : ParseInfo(TYPE), cascade(false) {
}

DropInfo::DropInfo(const DropInfo &info)
    : ParseInfo(info.info_type), RoutineReference(info), type(info.type), if_not_found(info.if_not_found),
      cascade(info.cascade), allow_drop_internal(info.allow_drop_internal), is_procedure(info.is_procedure),
      is_routine(info.is_routine), is_macro(info.is_macro), objects(info.objects),
      extra_drop_info(info.extra_drop_info ? info.extra_drop_info->Copy() : nullptr),
      qualified_name(info.qualified_name) {
}

DatabaseModificationType DropInfo::GetModifications() const {
	if (type == CatalogType::TABLE_ENTRY || type == CatalogType::INDEX_ENTRY || cascade) {
		return DatabaseModificationType::DROP_CATALOG_ENTRY;
	}
	// the other entries have no table storage, and a schema is only dropped without CASCADE when it is empty
	return DatabaseModificationType();
}

unique_ptr<DropInfo> DropInfo::Copy() const {
	return make_uniq<DropInfo>(*this);
}

static string ObjectToSQL(const QualifiedName &name, const vector<LogicalType> &func_parameters, bool has_func_args) {
	auto result = name.ToString(QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA);
	if (has_func_args) {
		result += "(" + MacroFunction::ParameterTypesToString(func_parameters) + ")";
	}
	return result;
}

string DropInfo::ToString() const {
	string result = "";
	if (type == CatalogType::PREPARED_STATEMENT) {
		if (extra_drop_info) {
			result += "DISCARD ";
			result += EnumUtil::ToString(extra_drop_info->Cast<ExtraDropDiscardInfo>().target);
		} else if (GetQualifiedName().Name().empty()) {
			result += "DEALLOCATE ALL";
		} else {
			result += "DEALLOCATE PREPARE ";
			result += SQLIdentifier(GetQualifiedName().Name());
		}
	} else {
		result += "DROP";
		if (is_routine) {
			result += " ROUTINE";
		} else if (is_procedure) {
			result += " PROCEDURE";
		} else if (type == CatalogType::MACRO_ENTRY && !is_macro) {
			result += " FUNCTION";
		} else {
			result += " " + ParseInfo::TypeToString(type);
		}
		if (if_not_found == OnEntryNotFound::RETURN_NULL) {
			result += " IF EXISTS";
		}
		vector<string> targets;
		for (auto &object : objects) {
			targets.push_back(ObjectToSQL(object.name, object.func_parameters, object.has_func_args));
		}
		if (objects.empty()) {
			targets.push_back(ObjectToSQL(qualified_name, func_parameters, has_func_args));
		}
		result += " " + StringUtil::Join(targets, ", ");
		if (type == CatalogType::TRIGGER_ENTRY && extra_drop_info) {
			auto &trigger_info = extra_drop_info->Cast<ExtraDropTriggerInfo>();
			if (trigger_info.base_table) {
				result += " ON ";
				result += trigger_info.base_table->Cast<BaseTableRef>().ToString();
			}
		}
		if (type == CatalogType::SECRET_ENTRY && extra_drop_info) {
			// Preserve the `FROM <storage>` storage specifier so `DROP SECRET <name> FROM <storage>` round-trips.
			auto &secret_info = extra_drop_info->Cast<ExtraDropSecretInfo>();
			if (!secret_info.secret_storage.empty()) {
				result += " FROM " + SQLIdentifier(secret_info.secret_storage);
			}
		}
		if (cascade) {
			result += " CASCADE";
		}
	}
	result += ";";
	return result;
}

} // namespace duckdb
