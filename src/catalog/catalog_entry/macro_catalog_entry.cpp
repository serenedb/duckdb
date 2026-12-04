#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_macro_catalog_entry.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/common/fault_points.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/alter_macro_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/storage/storage_info.hpp"
#include "duckdb/storage/storage_manager.hpp"

#include <absl/algorithm/container.h>

namespace duckdb {

MacroCatalogEntry::MacroCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateMacroInfo &info)
    : FunctionEntry(
          (info.macros[0]->type == MacroType::SCALAR_MACRO ? CatalogType::MACRO_ENTRY : CatalogType::TABLE_MACRO_ENTRY),
          catalog, schema, info),
      macros(std::move(info.macros)), is_procedure(info.is_procedure) {
	this->temporary = info.temporary;
	this->internal = info.internal;
	this->extension_name = info.extension_name;
	this->dependencies = info.dependencies;
	this->comment = info.comment;
	this->tags = info.tags;
	this->permissions = info.permissions;
	if (catalog.IsSystemCatalog()) {
		return;
	}
	auto &manager = catalog.GetDatabase().GetDatabaseManager();
	bool entry_oid_taken = false;
	for (auto &macro : macros) {
		if (macro->oid) {
			manager.ClaimOid(macro->oid);
		} else if (entry_oid_taken && !info.oid) {
			macro->oid = manager.NextOid();
		} else {
			entry_oid_taken = true;
		}
	}
}

idx_t MacroCatalogEntry::OverloadOid(const MacroFunction &overload) const {
	return overload.oid ? overload.oid : oid;
}

const Permissions &MacroCatalogEntry::OverloadPermissions(const MacroFunction &overload) const {
	return overload.permissions.owner ? overload.permissions : permissions;
}

PrivilegeTarget MacroCatalogEntry::OverloadTarget(const MacroFunction &overload) const {
	return PrivilegeTarget::Overload(*this, OverloadPermissions(overload), OverloadOid(overload));
}

const Value &MacroCatalogEntry::OverloadComment(const MacroFunction &overload) const {
	return overload.oid ? overload.comment : comment;
}

optional_ptr<MacroFunction> MacroCatalogEntry::FindOverload(idx_t overload_oid) const {
	auto overload = absl::c_find_if(
	    macros, [&](const unique_ptr<MacroFunction> &macro) { return OverloadOid(*macro) == overload_oid; });
	return overload == macros.end() ? nullptr : overload->get();
}

vector<idx_t> MacroCatalogEntry::GetSubObjectOids() const {
	vector<idx_t> oids;
	for (auto &macro : macros) {
		if (macro->oid) {
			oids.push_back(macro->oid);
		}
	}
	return oids;
}

unique_ptr<MacroCatalogEntry> MacroCatalogEntry::Create(Catalog &catalog, SchemaCatalogEntry &schema,
                                                        CreateMacroInfo &info) {
	if (info.type == CatalogType::TABLE_MACRO_ENTRY) {
		return make_uniq<TableMacroCatalogEntry>(catalog, schema, info);
	}
	return make_uniq<ScalarMacroCatalogEntry>(catalog, schema, info);
}

ScalarMacroCatalogEntry::ScalarMacroCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateMacroInfo &info)
    : MacroCatalogEntry(catalog, schema, info) {
}

unique_ptr<CatalogEntry> ScalarMacroCatalogEntry::Copy(ClientContext &context) const {
	auto info_copy = GetInfo();
	auto &cast_info = info_copy->Cast<CreateMacroInfo>();
	auto result = make_uniq<ScalarMacroCatalogEntry>(catalog, ParentSchema(context), cast_info);
	return std::move(result);
}

TableMacroCatalogEntry::TableMacroCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateMacroInfo &info)
    : MacroCatalogEntry(catalog, schema, info) {
}

unique_ptr<CatalogEntry> TableMacroCatalogEntry::Copy(ClientContext &context) const {
	auto info_copy = GetInfo();
	auto &cast_info = info_copy->Cast<CreateMacroInfo>();
	auto result = make_uniq<TableMacroCatalogEntry>(catalog, ParentSchema(context), cast_info);
	return std::move(result);
}

unique_ptr<CreateInfo> MacroCatalogEntry::GetInfo() const {
	auto info = make_uniq<CreateMacroInfo>(type);
	info->SetQualifiedName(GetQualifiedName(name));
	for (auto &function : macros) {
		info->macros.push_back(function->Copy());
	}
	info->is_procedure = is_procedure;
	info->extension_name = extension_name;
	info->dependencies = dependencies;
	info->comment = comment;
	info->tags = tags;
	info->permissions = permissions;
	return std::move(info);
}

optional_idx MacroCatalogEntry::FindMember(const vector<LogicalType> &signature) const {
	// the signature names a declared overload exactly: a type matches an equal declared type and
	// ANY matches an untyped slot, which the create-time conflict rules keep unique
	for (idx_t i = 0; i < macros.size(); i++) {
		if (macros[i]->HasParameterTypes(signature)) {
			return i;
		}
	}
	return optional_idx();
}

string MacroCatalogEntry::ToSQL() const {
	auto create_info = GetInfo();
	create_info->StripCatalogQualification();
	return create_info->ToString();
}

bool MacroCatalogEntry::InvalidatesDependents(const CatalogEntry &previous) const {
	return previous.type == type && previous.Cast<MacroCatalogEntry>().macros.size() > macros.size();
}

unique_ptr<CatalogEntry> MacroCatalogEntry::RemoveOverload(CatalogTransaction transaction,
                                                           const AlterMacroInfo &macro_info) {
	if (macro_info.alter_macro_type != AlterMacroType::REMOVE_OVERLOAD) {
		throw InternalException("Unsupported ALTER MACRO type");
	}
	auto &remove_info = macro_info.Cast<RemoveMacroOverloadInfo>();
	// releases before v2.1.0 do not know the ALTER_MACRO WAL record, like the RETURNS declarations
	auto &attached = ParentCatalog().GetAttached();
	if (!temporary && attached.HasStorageManager() && !attached.IsTemporary()) {
		auto &storage_manager = attached.GetStorageManager();
		// a committed record replays regardless of the version in the file header
		if (storage_manager.IsLoaded() && !storage_manager.InMemory() &&
		    storage_manager.GetStorageVersion() < StorageVersion::V2_1_0) {
			string msg = "Dropping a single overload is only supported for storage versions v2.1.0 and higher.\n";
			msg += "Use an in-memory database, ATTACH with (STORAGE_VERSION v2.1.0), or a TEMP macro";
			throw CatalogException(msg);
		}
	}
	auto member_idx = FindMember(remove_info.signature);
	if (!member_idx.IsValid()) {
		if (remove_info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			// IF EXISTS at member granularity: nothing to drop, siblings are unaffected
			return nullptr;
		}
		throw CatalogException("Function %s has no overload with signature (%s)", name,
		                       MacroFunction::ParameterTypesToString(remove_info.signature));
	}
	if (macros.size() == 1) {
		// an alter keeps the entry, like ALTER TABLE DROP COLUMN cannot drop the last column
		throw CatalogException("Cannot drop the last overload of %s: drop the macro itself instead", name);
	}
	auto new_info_base = GetInfo();
	auto &new_info = new_info_base->Cast<CreateMacroInfo>();
	new_info.macros.erase(new_info.macros.begin() + NumericCast<int64_t>(member_idx.GetIndex()));
	new_info.temporary = temporary;
	// the entry keeps its registered dependencies: AlterObject carries them over when the alter brings no new list
	auto function = MacroCatalogEntry::Create(ParentCatalog(), ParentSchema(transaction), new_info);
	function->internal = internal;
	return std::move(function);
}

unique_ptr<CatalogEntry> MacroCatalogEntry::AlterEntry(CatalogTransaction transaction, AlterInfo &info) {
	auto alter_overload = [&](idx_t overload_oid, auto &&alter) {
		auto altered = GetInfo();
		auto &altered_macros = altered->Cast<CreateMacroInfo>().macros;
		auto target = absl::c_find_if(altered_macros, [&](const unique_ptr<MacroFunction> &macro) {
			return OverloadOid(*macro) == overload_oid;
		});
		if (target == altered_macros.end()) {
			throw CatalogException("function with OID %llu does not exist", overload_oid);
		}
		alter(**target);
		return Create(catalog, ParentSchema(transaction), altered->Cast<CreateMacroInfo>());
	};
	if (info.type == AlterType::ALTER_PERMISSIONS && info.Cast<AlterPermissionsInfo>().overload_oid) {
		auto &grant = info.Cast<AlterPermissionsInfo>();
		return alter_overload(grant.overload_oid, [&](MacroFunction &overload) {
			if (!overload.permissions.owner) {
				overload.permissions = permissions;
			}
			grant.ApplyTo(overload.permissions, type, nullptr);
		});
	}
	if (info.type == AlterType::SET_COMMENT && info.Cast<SetCommentInfo>().overload_oid &&
	    info.Cast<SetCommentInfo>().overload_oid != oid) {
		auto &comment_info = info.Cast<SetCommentInfo>();
		return alter_overload(comment_info.overload_oid,
		                      [&](MacroFunction &overload) { overload.comment = comment_info.comment_value; });
	}
	if (info.type == AlterType::ALTER_MACRO) {
		return RemoveOverload(transaction, info.Cast<AlterMacroInfo>());
	}
	if (info.type != AlterType::REPLACE_DEFINITION) {
		return CatalogEntry::AlterEntry(transaction, info);
	}
	auto &definition = info.Cast<ReplaceDefinitionInfo>().definition->Cast<CreateMacroInfo>();
	definition.permissions = permissions;
	const auto entry_overload =
	    absl::c_find_if(macros, [](const unique_ptr<MacroFunction> &macro) { return !macro->oid; });
	for (auto &function : definition.macros) {
		if (function->oid && info.bind_mode == AlterBindMode::SKIP_BINDING) {
			continue;
		}
		auto existing = absl::c_find_if(macros, [&](const unique_ptr<MacroFunction> &macro) {
			return macro->HasParameterTypes(function->ParameterTypes());
		});
		if (existing != macros.end()) {
			if ((*existing)->is_procedure != function->is_procedure) {
				auto extra_info = Exception::InitializeExtraInfo("WRONG_OBJECT_TYPE", QueryLocation());
				extra_info["detail"] = StringUtil::Format("\"%s\" is a %s.", name.GetIdentifierName(),
				                                          (*existing)->is_procedure ? "procedure" : "function");
				throw CatalogException(extra_info, "cannot change routine kind");
			}
			function->permissions = (*existing)->permissions;
			if ((*existing)->oid || existing == entry_overload) {
				function->oid = (*existing)->oid;
				function->comment = (*existing)->comment;
				continue;
			}
			function->comment = comment;
		}
		if (function->oid || catalog.IsSystemCatalog() || info.bind_mode == AlterBindMode::SKIP_BINDING) {
			continue;
		}
		SDB_IF_FAILURE("overload_oid_unassigned") {
			continue;
		}
		function->oid = catalog.GetDatabase().GetDatabaseManager().NextOid();
	}
	auto replaced = definition.Copy();
	auto &replaced_macro = replaced->Cast<CreateMacroInfo>();
	replaced_macro.oid = oid;
	replaced_macro.comment = comment;
	replaced_macro.tags = tags;
	return Create(catalog, ParentSchema(transaction), replaced_macro);
}

} // namespace duckdb
