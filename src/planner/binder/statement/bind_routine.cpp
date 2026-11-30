#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/permissions.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/parse_info.hpp"
#include "duckdb/planner/binder.hpp"

#include <absl/algorithm/container.h>

namespace duckdb {

optional_ptr<CatalogEntry> Binder::BindRoutine(const QualifiedName &name, RoutineReference &routine, AclMode use,
                                               OnEntryNotFound if_not_found, CatalogType type, bool every_overload,
                                               bool named_by_statement) {
	for (auto &parameter : routine.func_parameters) {
		BindLogicalType(parameter);
	}
	auto &routine_name = name.Name().GetIdentifierName();
	optional_ptr<CatalogEntry> entry;
	for (auto kind : {CatalogType::MACRO_ENTRY, CatalogType::TABLE_MACRO_ENTRY, CatalogType::PRAGMA_FUNCTION_ENTRY}) {
		if (type == CatalogType::MACRO_ENTRY || kind == type) {
			entry =
			    entry_retriever.GetEntry(AclMode::NoRights, EntryLookupInfo(kind, name), OnEntryNotFound::RETURN_NULL);
		}
		if (entry) {
			break;
		}
	}
	optional_ptr<MacroCatalogEntry> macro;
	if (entry && (entry->type == CatalogType::MACRO_ENTRY || entry->type == CatalogType::TABLE_MACRO_ENTRY)) {
		macro = entry->Cast<MacroCatalogEntry>();
	}
	optional_ptr<MacroFunction> overload;
	if (macro && !macro->internal && !every_overload) {
		if (routine.has_func_args) {
			auto found = absl::c_find_if(macro->macros, [&](const unique_ptr<MacroFunction> &candidate) {
				return candidate->HasParameterTypes(routine.func_parameters) &&
				       entry_retriever.ShowsOverload(*macro, *candidate);
			});
			if (found != macro->macros.end()) {
				overload = found->get();
			}
		} else if (macro->macros.size() > 1) {
			const auto kind =
			    StringUtil::Lower(ParseInfo::RoutineKeyword(routine.include_functions, routine.include_procedures));
			auto extra_info = Exception::InitializeExtraInfo("AMBIGUOUS_FUNCTION", optional_idx());
			extra_info["hint"] = StringUtil::Format("Specify the argument list to select the %s unambiguously.", kind);
			throw CatalogException(extra_info, StringUtil::Format("%s name \"%s\" is not unique", kind, routine_name));
		} else {
			overload = macro->macros[0].get();
		}
		if (!overload) {
			entry = nullptr;
		}
	}
	if (!entry) {
		if (if_not_found == OnEntryNotFound::RETURN_NULL) {
			return nullptr;
		}
		const auto noun = routine.include_functions ? "function" : "procedure";
		auto extra_info = Exception::InitializeExtraInfo("MISSING_ENTRY", optional_idx());
		extra_info["type"] = CatalogTypeToString(CatalogType::MACRO_ENTRY);
		throw CatalogException(extra_info,
		                       routine.has_func_args
		                           ? StringUtil::Format("%s %s(%s) does not exist", noun, routine_name,
		                                                MacroFunction::ParameterTypesToString(routine.func_parameters))
		                           : StringUtil::Format("could not find a %s named \"%s\"", noun, routine_name));
	}
	const bool procedure = overload ? overload->is_procedure : macro && macro->is_procedure;
	const bool kinds_differ = entry->ParentCatalog().Compatibility() == SqlCompatibility::POSTGRES;
	if (kinds_differ && (procedure ? !routine.include_procedures : !routine.include_functions)) {
		throw CatalogException(Exception::InitializeExtraInfo("WRONG_OBJECT_TYPE", optional_idx()),
		                       StringUtil::Format("%s(%s) is not a %s", entry->name.GetIdentifierName(),
		                                          MacroFunction::ParameterTypesToString(
		                                              overload ? overload->ParameterTypes() : routine.func_parameters),
		                                          procedure ? "function" : "procedure"));
	}
	const StatementNaming naming {!routine.include_procedures  ? "function"
	                              : !routine.include_functions ? "procedure"
	                                                           : "routine",
	                              name.Path()};
	const auto statement_naming = named_by_statement ? &naming : nullptr;
	if (!macro) {
		Check(context, CheckAs(), *entry, use).Require(statement_naming);
		return entry;
	}
	if (overload) {
		routine.overload_oid = macro->OverloadOid(*overload);
	}
	for (auto &candidate : macro->macros) {
		if (!overload || candidate.get() == overload.get()) {
			Check(context, CheckAs(), macro->OverloadTarget(*candidate), use).Require(statement_naming);
		}
	}
	return entry;
}

} // namespace duckdb
