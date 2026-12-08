#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/default/default_schemas.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/permissions.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/parser/qualified_name.hpp"

#include <absl/algorithm/container.h>
#include <absl/strings/ascii.h>
#include <algorithm>

namespace duckdb {

CatalogSearchEntry::CatalogSearchEntry(Identifier catalog_p, Identifier schema_p, bool default_schema_precedence_p)
    : catalog(std::move(catalog_p)), schema(std::move(schema_p)),
      default_schema_precedence(default_schema_precedence_p) {
}

CatalogSearchEntry CatalogSearchEntry::FromSchemaPath(Identifier catalog, vector<Identifier> schema_path,
                                                      bool default_schema_precedence) {
	D_ASSERT(!schema_path.empty());
	auto schema = std::move(schema_path.back());
	schema_path.pop_back();
	CatalogSearchEntry result(std::move(catalog), std::move(schema), default_schema_precedence);
	result.parent_schemas = std::move(schema_path);
	return result;
}

vector<Identifier> CatalogSearchEntry::GetSchemaPath() const {
	auto result = parent_schemas;
	result.push_back(schema);
	return result;
}

string CatalogSearchEntry::GetSchemaName() const {
	return IsNested() ? QualifiedName::FromPath(GetSchemaPath()).ToString() : schema.GetIdentifierName();
}

string CatalogSearchEntry::SchemaToString() const {
	string result;
	for (auto &parent : parent_schemas) {
		result += WriteOptionallyQuoted(parent) + ".";
	}
	return result + WriteOptionallyQuoted(schema);
}

string CatalogSearchEntry::ToString() const {
	string result;
	if (!catalog.empty()) {
		result = WriteOptionallyQuoted(catalog) + ".";
	}
	return result + SchemaToString();
}

bool CatalogSearchEntry::operator==(const CatalogSearchEntry &other) const {
	const auto same_name = [](const Identifier &left, const Identifier &right) {
		return left.GetIdentifierName() == right.GetIdentifierName();
	};
	return default_schema_precedence == other.default_schema_precedence && same_name(catalog, other.catalog) &&
	       same_name(schema, other.schema) && absl::c_equal(parent_schemas, other.parent_schemas, same_name);
}

string CatalogSearchEntry::WriteOptionallyQuoted(const Identifier &input_p) {
	auto &input = input_p.GetIdentifierName();
	// PG-compliant: always quote the "$user" placeholder so it is visually
	// distinct from a schema literally named $user.
	if (input == "$user") {
		return "\"$user\"";
	}
	// PG-compliant: leave unquoted only if the identifier is either a run of digits
	// or a lower-case identifier [a-z_][a-z0-9_]*. Anything else (uppercase,
	// leading digit followed by letters, `.`, `,`, `"`, `$`, spaces, ...)
	// needs quoting.
	bool needs_quote = input.empty();
	if (!needs_quote) {
		const bool all_digits = std::all_of(input.begin(), input.end(), [](char c) { return c >= '0' && c <= '9'; });
		if (!all_digits) {
			char first = input.front();
			if (!((first >= 'a' && first <= 'z') || first == '_')) {
				needs_quote = true;
			} else {
				for (idx_t i = 1; i < input.size() && !needs_quote; i++) {
					char c = input[i];
					if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
						needs_quote = true;
					}
				}
			}
		}
	}
	if (needs_quote) {
		return SQLQuotedIdentifier::ToString(input);
	}
	return input;
}

string CatalogSearchEntry::ListToString(const vector<CatalogSearchEntry> &input) {
	string result;
	for (auto &entry : input) {
		if (!result.empty()) {
			result += ", ";
		}
		result += entry.ToString();
	}
	return result;
}

CatalogSearchEntry CatalogSearchEntry::ParseInternal(const string &input, idx_t &idx) {
	vector<Identifier> components;
	string entry;
	idx_t quoted_size = 0;
	bool finished = false;
normal:
	idx = input.size() - absl::StripLeadingAsciiWhitespace(std::string_view(input).substr(idx)).size();
	for (; idx < input.size();) {
		if (input[idx] == '"') {
			string quoted;
			if (!StringUtil::TryParseQuotedString(input, idx, quoted)) {
				throw ParserException("Unterminated quote in qualified name!");
			}
			entry += quoted;
			quoted_size = entry.size();
		} else if (input[idx] == '.') {
			goto separator;
		} else if (input[idx] == ',') {
			finished = true;
			goto separator;
		} else {
			entry += input[idx++];
		}
	}
	finished = true;
	goto separator;
separator:
	entry.resize(quoted_size + absl::StripTrailingAsciiWhitespace(std::string_view(entry).substr(quoted_size)).size());
	if (entry.empty()) {
		throw ParserException("Unexpected dot - empty CatalogSearchEntry");
	}
	components.emplace_back(std::move(entry));
	entry = "";
	quoted_size = 0;
	idx++;
	if (finished) {
		goto final;
	}
	goto normal;
final:
	if (components.size() == 1) {
		return CatalogSearchEntry(Identifier(), std::move(components[0]));
	}
	auto catalog = std::move(components[0]);
	components.erase(components.begin());
	return FromSchemaPath(std::move(catalog), std::move(components));
}

CatalogSearchEntry CatalogSearchEntry::Parse(const string &input) {
	idx_t pos = 0;
	auto result = ParseInternal(input, pos);
	if (pos < input.size()) {
		throw ParserException("Failed to convert entry \"%s\" to CatalogSearchEntry - expected a single entry", input);
	}
	return result;
}

vector<CatalogSearchEntry> CatalogSearchEntry::ParseList(const string &input) {
	idx_t pos = 0;
	vector<CatalogSearchEntry> result;
	while (pos < input.size()) {
		auto entry = ParseInternal(input, pos);
		result.push_back(entry);
	}
	return result;
}

CatalogSearchPath::CatalogSearchPath(ClientContext &context_p, vector<CatalogSearchEntry> entries,
                                     bool session_objects_p)
    : context(context_p), session_objects(session_objects_p) {
	SetPathsInternal(std::move(entries));
}

shared_ptr<CatalogSearchPath> CatalogSearchPath::ForTable(ClientContext &context, const SchemaCatalogEntry &schema) {
	// pg_catalog, the table's schema, the database's default schema, any schema of the table's database and the
	// built-in schemas of the system catalog
	auto &catalog = schema.ParentCatalog();
	auto &catalog_name = catalog.GetName();
	auto default_schema = catalog.GetDefaultSchema();
	D_ASSERT(default_schema);
	auto result = make_shared_ptr<CatalogSearchPath>(context, vector<CatalogSearchEntry>());

	vector<CatalogSearchEntry> paths;
	paths.emplace_back(catalog_name, "pg_catalog");
	paths.push_back(CatalogSearchEntry::FromSchemaPath(catalog_name, schema.GetSchemaPath()));
	if (paths.back().IsNested() || schema.name != *default_schema) {
		paths.emplace_back(catalog_name, *default_schema);
	}
	// a schema-qualified name without a database resolves in the table's database
	paths.emplace_back(catalog_name, INVALID_SCHEMA);
	if (result->system_by_name) {
		paths.emplace_back(SYSTEM_CATALOG, DEFAULT_SCHEMA);
		paths.emplace_back(SYSTEM_CATALOG, "pg_catalog");
		for (auto &extension_schema : ExtensionCallbackManager::Get(context).GetExtensionSchemas()) {
			paths.emplace_back(Identifier(SYSTEM_CATALOG), Identifier(extension_schema));
		}
	}

	result->paths = std::move(paths);
	// built-ins first, so an object created later in the table's schema can't shadow one
	result->builtins_first_order = true;
	return result;
}

CatalogSearchPath::CatalogSearchPath(ClientContext &context_p)
    : CatalogSearchPath(context_p, {CatalogSearchEntry(Identifier::InvalidCatalog(), Identifier::DefaultSchema())}) {
	default_paths = set_paths;
}

bool CatalogSearchPath::operator==(const CatalogSearchPath &other) const {
	return session_objects == other.session_objects && temporary_first == other.temporary_first &&
	       builtins_first_order == other.builtins_first_order && postgres_mode == other.postgres_mode &&
	       paths == other.paths;
}

void CatalogSearchPath::Reset() {
	// Restore to the connection-level defaults.
	SetPathsInternal(default_paths);
	context.BumpBindingGeneration();
}

void CatalogSearchPath::SetDefaultPaths(vector<CatalogSearchEntry> new_defaults) {
	for (auto &entry : new_defaults) {
		if (entry.GetSchema().empty()) {
			throw InternalException("SetDefaultPaths requires a schema in every entry");
		}
	}
	default_paths = std::move(new_defaults);
}

void CatalogSearchPath::RefreshSetPaths() {
	SetPathsInternal(set_paths);
	context.BumpBindingGeneration();
}

void CatalogSearchPath::RestoreSetPaths(vector<CatalogSearchEntry> paths) {
	SetPathsInternal(std::move(paths));
	context.BumpBindingGeneration();
}

string CatalogSearchPath::GetSetName(CatalogSetPathType set_type) {
	switch (set_type) {
	case CatalogSetPathType::SET_SCHEMA:
		return "SET schema";
	case CatalogSetPathType::SET_SCHEMAS:
		return "SET search_path";
	default:
		throw InternalException("Unrecognized CatalogSetPathType");
	}
}

void CatalogSearchPath::Set(vector<CatalogSearchEntry> new_paths, CatalogSetPathType set_type) {
	if (set_type == CatalogSetPathType::SET_SCHEMA && new_paths.size() != 1) {
		throw CatalogException("%s can set only 1 schema. This has %d", GetSetName(set_type), new_paths.size());
	}
	CatalogEntryRetriever retriever(context);
	const auto shown_catalog = [&](const Identifier &name) -> optional_ptr<Catalog> {
		auto catalog = Catalog::GetCatalogEntry(retriever, name);
		return catalog && retriever.Shows(catalog->GetAttached()) ? catalog : nullptr;
	};
	for (idx_t path_idx = 0; path_idx < new_paths.size(); path_idx++) {
		auto &path = new_paths[path_idx];
		if (set_type == CatalogSetPathType::SET_DIRECTLY) {
			if (path.GetCatalog().empty() || path.GetSchema().empty()) {
				throw InternalException("SET_WITHOUT_VERIFICATION requires a fully qualified set path");
			}
			continue;
		}
		auto catalog_name = path.GetCatalog();
		auto schema_path = path.GetSchemaPath();
		if (!catalog_name.empty() && !shown_catalog(catalog_name)) {
			schema_path.insert(schema_path.begin(), catalog_name);
			catalog_name = Identifier();
		}
		auto lookup_catalog = catalog_name.empty() ? GetDefaultCatalog(schema_path[0]) : catalog_name;
		if (lookup_catalog.empty()) {
			lookup_catalog = DatabaseManager::TryGetDefaultDatabase(context);
		}
		optional_ptr<SchemaCatalogEntry> schema_entry;
		if (!lookup_catalog.empty()) {
			schema_entry =
			    Catalog::FindSchema(retriever, lookup_catalog, schema_path, OnEntryNotFound::RETURN_NULL).schema;
		}
		if (schema_entry) {
			if (catalog_name.empty()) {
				catalog_name = GetDefault().GetCatalog();
				// Keep shorthand only when the new default catalog still resolves it to the same schema.
				auto default_catalog = path_idx == 0 || new_paths[0].GetCatalog().empty()
				                           ? DatabaseManager::TryGetDefaultDatabase(context)
				                           : new_paths[0].GetCatalog();
				auto &resolved_catalog = schema_entry->ParentCatalog();
				if (!resolved_catalog.IsSystemCatalog() &&
				    (!catalog_name.empty() ||
				     !DatabaseManager::Get(context).SameName(resolved_catalog.GetName(), default_catalog))) {
					catalog_name = resolved_catalog.GetName();
				}
			}
			path = CatalogSearchEntry::FromSchemaPath(std::move(catalog_name), std::move(schema_path),
			                                          path.DefaultSchemaPrecedence());
			continue;
		}
		// only schema supplied - check if this is a catalog instead
		if (path.GetCatalog().empty()) {
			auto catalog = path.GetSchema() == "$user" ? nullptr : shown_catalog(path.GetSchema());
			const bool schema_only = set_type == CatalogSetPathType::SET_SCHEMAS && catalog &&
			                         (catalog->Compatibility() == SqlCompatibility::POSTGRES ||
			                          catalog->GetAttached().ForeignServer().IsValid());
			if (catalog && !schema_only) {
				auto default_schema = catalog->GetDefaultSchema();
				if (default_schema) {
					auto schema = catalog->GetSchema(NoCheck, context, *default_schema, OnEntryNotFound::RETURN_NULL);
					if (schema) {
						path.SetCatalog(path.GetSchema());
						path.SetSchema(schema->name);
						continue;
					}
				}
			}
			// PG-compliant: silently accept unknown schemas in the search path. Default the catalog to
			// the current DB; later lookups against the missing schema will just be skipped during
			// search-path resolution. SET schema / USE name a single target, which PostgreSQL has no
			// equivalent of, so those keep DuckDB's check that the target exists.
			if (set_type == CatalogSetPathType::SET_SCHEMA) {
				throw CatalogException("%s: No catalog + schema named \"%s\" found.", GetSetName(set_type),
				                       path.ToString());
			}
			path.SetCatalog(GetDefault().GetCatalog());
			continue;
		}
		// Explicit catalog.schema. A valid catalog with an unknown schema is
		// PG-compliant (the entry is just skipped at lookup). Only reject when
		// the catalog itself doesn't exist.
		if (set_type != CatalogSetPathType::SET_SCHEMA && !catalog_name.empty()) {
			continue;
		}
		throw CatalogException("%s: No catalog + schema named \"%s\" found.", GetSetName(set_type), path.ToString());
	}
	if (set_type == CatalogSetPathType::SET_SCHEMA) {
		auto &db_manager = DatabaseManager::Get(context);
		if (db_manager.IsReservedName(new_paths[0].GetCatalog())) {
			throw CatalogException("%s cannot be set to internal schema %s", GetSetName(set_type),
			                       new_paths[0].GetCatalog());
		}
		auto has_system_schemas = [&](const Identifier &name) {
			auto database = db_manager.GetDatabase(context, name);
			return database && database->GetCatalog().Compatibility() == SqlCompatibility::POSTGRES;
		};
		if (!has_system_schemas(new_paths[0].GetCatalog())) {
			for (auto &home : default_paths) {
				if (has_system_schemas(home.GetCatalog())) {
					new_paths.emplace_back(home.GetCatalog(), "pg_catalog");
					break;
				}
			}
		}
	}
	SetPathsInternal(std::move(new_paths));
	context.BumpBindingGeneration();
}

void CatalogSearchPath::Set(CatalogSearchEntry new_value, CatalogSetPathType set_type) {
	vector<CatalogSearchEntry> new_paths {std::move(new_value)};
	Set(std::move(new_paths), set_type);
}

static bool IsUserSchema(const CatalogSearchEntry &entry) {
	return !entry.IsNested() && entry.GetSchema() == "$user";
}

// Resolves the literal "$user" placeholder to the current session user.
// Returns nothing when the entry has no schema, or when it is "$user" but no
// session user is set — caller should skip such entries.
static optional<CatalogSearchEntry> ResolveEntry(ClientContext &context, const CatalogSearchEntry &entry) {
	if (entry.GetSchema().empty()) {
		return nullopt;
	}
	if (!IsUserSchema(entry)) {
		return entry;
	}
	if (context.session_user.empty()) {
		return nullopt;
	}
	return CatalogSearchEntry(entry.GetCatalog(), Identifier(context.session_user));
}

static bool NamesSchema(ClientContext &context, const CatalogSearchEntry &entry, const Identifier &schema) {
	if (schema.empty() || entry.IsNested()) {
		return false;
	}
	return IsUserSchema(entry) ? schema == context.session_user : schema == entry.GetSchema();
}

static bool NamesPgCatalog(const CatalogSearchEntry &path) {
	return !path.IsNested() && path.GetSchema() == "pg_catalog";
}

bool CatalogSearchPath::IsBuiltinPath(const CatalogSearchEntry &path) const {
	return (system_by_name && path.GetCatalog() == SYSTEM_CATALOG) || NamesPgCatalog(path);
}

template <class F>
void CatalogSearchPath::ForEachInLookupOrder(F &&visit) const {
	if (!builtins_first_order) {
		for (auto &path : paths) {
			visit(path);
		}
		return;
	}
	const idx_t first = temporary_first ? 1 : 0;
	if (temporary_first) {
		visit(paths[0]);
	}
	for (idx_t i = first; i < paths.size(); i++) {
		if (IsBuiltinPath(paths[i])) {
			visit(paths[i]);
		}
	}
	for (idx_t i = first; i < paths.size(); i++) {
		if (!IsBuiltinPath(paths[i])) {
			visit(paths[i]);
		}
	}
}

vector<CatalogSearchEntry> CatalogSearchPath::Get() const {
	vector<CatalogSearchEntry> res;
	res.reserve(paths.size());
	ForEachInLookupOrder([&](const CatalogSearchEntry &path) {
		if (auto entry = ResolveEntry(context, path)) {
			res.push_back(std::move(*entry));
		}
	});
	return res;
}

vector<CatalogSearchEntry> CatalogSearchPath::GetResolvedSetPaths() const {
	vector<CatalogSearchEntry> res;
	res.reserve(set_paths.size());
	for (auto &path : set_paths) {
		if (auto entry = ResolveEntry(context, path)) {
			res.push_back(std::move(*entry));
		}
	}
	return res;
}

string CatalogSearchPath::SettingValue() const {
	auto &databases = DatabaseManager::Get(context);
	auto current_catalog = DatabaseManager::TryGetDefaultDatabase(context);
	vector<CatalogSearchEntry> shown;
	shown.reserve(set_paths.size());
	for (auto &entry : set_paths) {
		if (!entry.GetCatalog().empty() && !databases.SameName(entry.GetCatalog(), current_catalog)) {
			continue;
		}
		shown.push_back(CatalogSearchEntry::FromSchemaPath(Identifier(), entry.GetSchemaPath()));
	}
	return CatalogSearchEntry::ListToString(shown);
}

static optional<Identifier> FindDefaultSchema(ClientContext &context, const vector<CatalogSearchEntry> &paths,
                                              const Identifier &catalog) {
	auto &databases = DatabaseManager::Get(context);
	for (auto &path : paths) {
		if (path.GetCatalog() == TEMP_CATALOG || path.IsNested()) {
			continue;
		}
		if (databases.SameName(path.GetCatalog(), catalog)) {
			if (auto entry = ResolveEntry(context, path)) {
				return entry->GetSchema();
			}
		}
	}
	return nullopt;
}

Identifier CatalogSearchPath::GetDefaultSchema(const Identifier &catalog) const {
	auto schema = FindDefaultSchema(context, paths, catalog);
	return schema ? std::move(*schema) : Identifier(DEFAULT_SCHEMA);
}

optional<Identifier> CatalogSearchPath::GetDefaultSchema(ClientContext &context, const Identifier &catalog) const {
	if (auto schema = FindDefaultSchema(context, paths, catalog)) {
		return schema;
	}
	auto catalog_entry = Catalog::GetCatalogEntry(context, catalog);
	if (catalog_entry) {
		return catalog_entry->GetDefaultSchema();
	}
	return Identifier(DEFAULT_SCHEMA);
}

Identifier CatalogSearchPath::GetDefaultCatalog(const Identifier &schema) const {
	if (DefaultSchemaGenerator::IsDefaultSchema(schema)) {
		// Check attached catalogs first -- they may override system schemas
		// (e.g. SereneDB serves its own pg_catalog/information_schema)
		auto &db_manager = DatabaseManager::Get(context);
		for (auto &path : paths) {
			if (path.GetCatalog().empty() || db_manager.IsReservedName(path.GetCatalog())) {
				continue;
			}
			if (Catalog::GetSchema(NoCheck, context, path.GetCatalog(), schema, OnEntryNotFound::RETURN_NULL)) {
				return path.GetCatalog();
			}
		}
		if (!Catalog::GetSystemCatalog(context).IsDuckCatalog()) {
			return Identifier::InvalidCatalog();
		}
		return Identifier::SystemCatalog();
	}
	for (auto &path : paths) {
		if (path.GetCatalog() == TEMP_CATALOG) {
			continue;
		}
		if (NamesSchema(context, path, schema)) {
			return path.GetCatalog();
		}
	}
	return Identifier::InvalidCatalog();
}

Identifier CatalogSearchPath::ResolveCatalog(const Identifier &schema) const {
	auto catalog = schema.empty() ? Identifier::InvalidCatalog() : GetDefaultCatalog(schema);
	if (IsInvalidCatalog(catalog)) {
		catalog = GetDefault().GetCatalog();
	}
	if (IsInvalidCatalog(catalog)) {
		catalog = DatabaseManager::GetDefaultDatabase(context);
	}
	return catalog;
}

vector<Identifier> CatalogSearchPath::GetCatalogsForSchema(const Identifier &schema) const {
	vector<Identifier> catalogs;
	if (DefaultSchemaGenerator::IsDefaultSchema(schema)) {
		// Check attached catalogs first, system catalog as fallback.
		// This lets attached catalogs (e.g. SereneDB) serve pg_catalog/information_schema
		// while keeping DuckDB's versions accessible via explicit system.pg_catalog.*
		auto &db_manager = DatabaseManager::Get(context);
		for (auto &path : paths) {
			if (path.GetCatalog().empty() || db_manager.IsReservedName(path.GetCatalog())) {
				continue;
			}
			catalogs.emplace_back(path.GetCatalog());
		}
		if (Catalog::GetSystemCatalog(context).IsDuckCatalog()) {
			catalogs.push_back(Identifier::SystemCatalog());
		}
	} else {
		catalogs.reserve(paths.size());
		for (auto &path : paths) {
			if (path.GetSchema().empty() || NamesSchema(context, path, schema)) {
				catalogs.push_back(path.GetCatalog());
			}
		}
	}
	return catalogs;
}

vector<Identifier> CatalogSearchPath::GetSchemasForCatalog(const Identifier &catalog) const {
	auto &databases = DatabaseManager::Get(context);
	vector<Identifier> schemas;
	schemas.reserve(paths.size());
	for (auto &path : paths) {
		if (path.IsNested() || !databases.SameName(path.GetCatalog(), catalog)) {
			continue;
		}
		if (auto entry = ResolveEntry(context, path)) {
			schemas.push_back(entry->GetSchema());
		}
	}
	return schemas;
}

vector<CatalogSearchEntry> CatalogSearchPath::GetEntriesForCatalog(const Identifier &catalog) const {
	auto &databases = DatabaseManager::Get(context);
	vector<CatalogSearchEntry> entries;
	for (auto &path : paths) {
		if (!databases.SameName(path.GetCatalog(), catalog)) {
			continue;
		}
		if (auto entry = ResolveEntry(context, path)) {
			entries.push_back(std::move(*entry));
		}
	}
	return entries;
}

vector<CatalogSearchEntry> CatalogSearchPath::GetImplicitSearchCatalogs() const {
	// Get the implicit entries that were not already resolved by the precedence flag.
	vector<CatalogSearchEntry> catalogs;
	for (auto &path : paths) {
		if (path.GetSchema().empty() && !path.GetCatalog().empty() && !path.DefaultSchemaPrecedence()) {
			catalogs.push_back(path);
		}
	}
	return catalogs;
}

vector<CatalogSearchEntry> CatalogSearchPath::GetWithPrecedenceSchemas(ClientContext &context) const {
	vector<CatalogSearchEntry> res;
	ForEachInLookupOrder([&](const CatalogSearchEntry &path) {
		// Resolve implicit entries with default_schema_precedence to the catalog's default schema.
		if (!path.GetSchema().empty()) {
			if (auto entry = ResolveEntry(context, path)) {
				res.push_back(std::move(*entry));
			}
			return;
		}
		if (path.GetCatalog().empty() || !path.DefaultSchemaPrecedence()) {
			return;
		}
		auto catalog_entry = Catalog::GetCatalogEntry(context, path.GetCatalog());
		if (!catalog_entry) {
			return;
		}
		auto default_schema = catalog_entry->GetDefaultSchema();
		if (default_schema) {
			res.emplace_back(path.GetCatalog(), *default_schema);
		}
	});
	return res;
}

const CatalogSearchEntry &CatalogSearchPath::GetDefault() const {
	for (idx_t i = temporary_first ? 1 : 0; i < paths.size(); i++) {
		if (paths[i].GetCatalog() != TEMP_CATALOG) {
			return paths[i];
		}
	}
	throw InternalException("a search path has no default entry");
}

CatalogSearchEntry CatalogSearchPath::GetResolvedDefault() const {
	const idx_t first = temporary_first ? 1 : 0;
	D_ASSERT(paths.size() >= set_paths.size() + first + 1);
	// No user-set entries -> no default schema (PG: current_schema is NULL,
	// CREATE without schema prefix errors with "no schema has been selected").
	if (set_paths.empty()) {
		return CatalogSearchEntry(Identifier(), Identifier());
	}
	// Walk the user-set range and return the first entry whose schema resolves
	// AND actually exists in the target catalog. PG falls through to the next
	// search_path entry when "$user" doesn't match a real schema.
	auto user_end = first + set_paths.size();
	const bool can_check_existence = context.transaction.HasActiveTransaction();
	bool skipped_unusable = false;
	for (idx_t i = first; i < user_end; i++) {
		if (paths[i].GetCatalog() == TEMP_CATALOG) {
			continue;
		}
		auto entry = ResolveEntry(context, paths[i]);
		if (!entry) {
			continue;
		}
		if (!can_check_existence) {
			return std::move(*entry);
		}
		auto schema = GetSchema(*entry);
		if (!schema) {
			continue;
		}
		if (Check<AclMode::Usage>(context, Role(context), *schema)) {
			return std::move(*entry);
		}
		skipped_unusable = true;
	}
	if (skipped_unusable) {
		return CatalogSearchEntry(Identifier(), Identifier());
	}
	return GetDefault();
}

static Identifier TemporarySchema(ClientContext &context) {
	if (context.client_data && context.client_data->temporary_objects) {
		if (auto schema = context.client_data->temporary_objects->GetCatalog().GetDefaultSchema()) {
			return *schema;
		}
	}
	return Identifier::DefaultSchema();
}

static bool PostgresDatabase(ClientContext &context, const Identifier &name) {
	if (context.transaction.HasActiveTransaction()) {
		if (auto database = MetaTransaction::Get(context).GetReferencedDatabase(name)) {
			return database->GetCatalog().Compatibility() == SqlCompatibility::POSTGRES;
		}
	}
	auto database = DatabaseManager::Get(context).GetDatabase(name);
	return database && database->GetCatalog().Compatibility() == SqlCompatibility::POSTGRES;
}

void CatalogSearchPath::SetPathsInternal(vector<CatalogSearchEntry> new_paths) {
	this->set_paths = std::move(new_paths);
	paths.clear();
	paths.reserve(set_paths.size() + 5);
	const auto temporary = TemporarySchema(context);
	const auto names_temporary = [&](const CatalogSearchEntry &path) {
		return session_objects && (path.GetCatalog() == TEMP_CATALOG ||
		                           (temporary != DEFAULT_SCHEMA && !path.IsNested() && path.GetSchema() == temporary));
	};
	temporary_first = session_objects && absl::c_none_of(set_paths, names_temporary);
	if (temporary_first) {
		paths.emplace_back(TEMP_CATALOG, temporary);
	}
	for (auto &path : set_paths) {
		if (names_temporary(path)) {
			paths.emplace_back(TEMP_CATALOG, temporary);
		} else {
			paths.push_back(path);
		}
	}
	system_by_name = Catalog::GetSystemCatalog(context).GetAttached().IsFoundByName();
	if (!system_by_name) {
		paths.emplace_back(INVALID_CATALOG, "pg_catalog");
	} else {
		paths.emplace_back(INVALID_CATALOG, DEFAULT_SCHEMA);
		paths.emplace_back(SYSTEM_CATALOG, DEFAULT_SCHEMA);
		paths.emplace_back(INVALID_CATALOG, "pg_catalog");
		paths.emplace_back(SYSTEM_CATALOG, "pg_catalog");
		// set extension schemas on the search path, if any
		for (auto &schema : ExtensionCallbackManager::Get(context).GetExtensionSchemas()) {
			paths.emplace_back(Identifier(SYSTEM_CATALOG), Identifier(schema));
		}
	}
	if (context.client_data) {
		auto &session_path = *context.client_data->catalog_search_path;
		auto &default_catalog = GetDefault().GetCatalog();
		const bool pg_catalog_named = absl::c_any_of(set_paths, NamesPgCatalog);
		if (&session_path == this) {
			postgres_mode = PostgresDatabase(context, DatabaseManager::TryGetDefaultDatabase(context));
		} else if (IsInvalidCatalog(default_catalog)) {
			postgres_mode = session_path.postgres_mode;
		} else if (!pg_catalog_named) {
			postgres_mode = PostgresDatabase(context, default_catalog);
		}
		builtins_first_order = postgres_mode && !pg_catalog_named;
	}
}

optional_ptr<SchemaCatalogEntry> CatalogSearchPath::GetSchema(const CatalogSearchEntry &entry) const {
	auto schema_path = entry.GetSchemaPath();
	auto schema = Catalog::GetSchema(NoCheck, context, entry.GetCatalog(), schema_path, OnEntryNotFound::RETURN_NULL);
	if (!schema && system_by_name && DefaultSchemaGenerator::IsDefaultSchema(schema_path[0])) {
		schema = Catalog::GetSchema(NoCheck, context, Identifier::SystemCatalog(), schema_path,
		                            OnEntryNotFound::RETURN_NULL);
	}
	return schema;
}

bool CatalogSearchPath::SchemaInSearchPath(ClientContext &context, const Identifier &catalog_name,
                                           const Identifier &schema_name) const {
	CatalogEntryRetriever retriever(context);
	auto &databases = DatabaseManager::Get(context);
	for (auto &path : paths) {
		const bool schema_matches =
		    path.IsNested() ? schema_name == path.GetSchemaName() : NamesSchema(context, path, schema_name);
		if (!schema_matches) {
			continue;
		}
		const auto path_catalog =
		    IsInvalidCatalog(path.GetCatalog()) ? DatabaseManager::TryGetDefaultDatabase(context) : path.GetCatalog();
		if (!databases.SameName(path_catalog, catalog_name)) {
			continue;
		}
		// PG-compliant: silently-accepted invalid entries (set via SET
		// search_path = 'nonexistent') are effectively ignored — confirm the
		// schema actually exists before reporting it as in the path.
		auto schema_path = path.IsNested() ? path.GetSchemaPath() : vector<Identifier> {schema_name};
		auto schema = GetSchema(CatalogSearchEntry::FromSchemaPath(catalog_name, std::move(schema_path)));
		if (schema && retriever.Shows(schema->ParentCatalog().GetAttached()) && retriever.Shows(*schema)) {
			return true;
		}
	}
	return false;
}

} // namespace duckdb
