#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/catalog/permissions.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/parse_info.hpp"
#include "duckdb/planner/binder.hpp"

#include <absl/algorithm/container.h>

namespace duckdb {

template <class T>
static bool AnyTakes(const FunctionSet<T> &functions, const vector<LogicalType> &types) {
	return absl::c_any_of(functions.functions, [&](const shared_ptr<const T> &function) {
		vector<LogicalType> parameters;
		for (auto &parameter : function->GetSignature().GetParameters()) {
			if (!parameter.IsVariadic()) {
				parameters.push_back(parameter.GetType());
			}
		}
		return parameters == types;
	});
}

static bool TakesParameterTypes(const CatalogEntry &entry, const vector<LogicalType> &types) {
	switch (entry.type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
		return AnyTakes(entry.Cast<ScalarFunctionCatalogEntry>().functions, types);
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
		return AnyTakes(entry.Cast<AggregateFunctionCatalogEntry>().functions, types);
	case CatalogType::TABLE_FUNCTION_ENTRY:
		return AnyTakes(entry.Cast<TableFunctionCatalogEntry>().functions, types);
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		return absl::c_any_of(entry.Cast<MacroCatalogEntry>().macros,
		                      [&](const unique_ptr<MacroFunction> &macro) { return macro->HasParameterTypes(types); });
	default:
		return false;
	}
}

optional_ptr<CatalogEntry> Binder::BindRoutine(const QualifiedName &name, RoutineReference &routine, AclMode use,
                                               OnEntryNotFound if_not_found, CatalogType type, bool every_overload,
                                               bool named_by_statement) {
	auto &routine_name = name.Name().GetIdentifierName();
	const auto throw_not_unique = [&]() {
		const auto kind =
		    StringUtil::Lower(ParseInfo::RoutineKeyword(routine.include_functions, routine.include_procedures));
		auto extra_info = Exception::InitializeExtraInfo("AMBIGUOUS_FUNCTION", QueryLocation());
		extra_info["hint"] = StringUtil::Format("Specify the argument list to select the %s unambiguously.", kind);
		throw CatalogException(extra_info, StringUtil::Format("%s name \"%s\" is not unique", kind, routine_name));
	};
	optional_ptr<CatalogEntry> entry;
	optional_ptr<CatalogEntry> shadowed;
	for (auto kind : {CatalogType::MACRO_ENTRY, CatalogType::TABLE_MACRO_ENTRY, CatalogType::PRAGMA_FUNCTION_ENTRY}) {
		if (type == CatalogType::MACRO_ENTRY || kind == type) {
			auto found =
			    entry_retriever.Find(AclMode::NoRights, EntryLookupInfo(kind, name), OnEntryNotFound::RETURN_NULL);
			entry = found.entry;
			shadowed = found.shadowed;
		}
		if (entry) {
			break;
		}
	}
	const bool postgres = !entry || entry->ParentCatalog().Compatibility() == SqlCompatibility::POSTGRES;
	auto type_binder = shared_from_this();
	if (!postgres && !routine.func_parameters.empty()) {
		type_binder = Binder::CreateBinder(context, *this);
		type_binder->SetSearchPath(entry->ParentCatalog(),
		                           entry->ParentSchemaPath(entry->ParentCatalog().GetCatalogTransaction(context)));
	}
	for (auto &parameter : routine.func_parameters) {
		type_binder->BindLogicalType(parameter);
	}
	if (shadowed && !routine.has_func_args) {
		throw_not_unique();
	}
	if (shadowed && !TakesParameterTypes(*entry, routine.func_parameters) &&
	    TakesParameterTypes(*shadowed, routine.func_parameters)) {
		entry = shadowed;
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
			} else {
				entry = nullptr;
			}
		} else if (macro->macros.size() == 1) {
			overload = macro->macros[0].get();
		} else if (postgres) {
			throw_not_unique();
		}
	}
	if (!entry) {
		if (if_not_found == OnEntryNotFound::RETURN_NULL) {
			return nullptr;
		}
		if (macro && !postgres) {
			throw CatalogException("Function %s has no overload with signature (%s)", macro->name,
			                       MacroFunction::ParameterTypesToString(routine.func_parameters));
		}
		const auto noun = routine.include_functions ? "function" : "procedure";
		auto extra_info = Exception::InitializeExtraInfo("MISSING_ENTRY", QueryLocation());
		extra_info["type"] = CatalogTypeToString(CatalogType::MACRO_ENTRY);
		throw CatalogException(extra_info,
		                       routine.has_func_args
		                           ? StringUtil::Format("%s %s(%s) does not exist", noun, routine_name,
		                                                MacroFunction::ParameterTypesToString(routine.func_parameters))
		                           : StringUtil::Format("could not find a %s named \"%s\"", noun, routine_name));
	}
	const bool procedure = overload ? overload->is_procedure : macro && macro->is_procedure;
	if (postgres && (procedure ? !routine.include_procedures : !routine.include_functions)) {
		throw CatalogException(Exception::InitializeExtraInfo("WRONG_OBJECT_TYPE", QueryLocation()),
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
