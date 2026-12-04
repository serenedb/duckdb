#include "duckdb/main/statement_identity.hpp"

#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"

namespace duckdb {

idx_t StatementIdentity::ActingRole(const ClientContext &context) {
	auto scope = context.access_scope;
	return scope && scope->role && !scope->role->IsSystem() ? scope->role->role : context.security.current_role_id;
}

void StatementIdentity::ActAs(ClientContext &context, idx_t role) {
	auto &security = context.security;
	if (security.current_role_id == role) {
		return;
	}
	security.SetCurrentRole(context, role);
	if (security.snapshot) {
		context.session_user = string(security.snapshot->NameOf(role));
	}
}

StatementIdentity::StatementIdentity(const ClientContext &context) : role(ActingRole(context)) {
	auto names = context.access_scope ? context.access_scope->names : nullptr;
	auto &path = names ? names->GetSearchPath() : *ClientData::Get(context).catalog_search_path;
	search_path = path.GetSetPaths();
	session_objects = path.FindsSessionObjects();
	if (!names) {
		return;
	}
	const auto database = names->DefaultCatalog();
	for (auto &entry : search_path) {
		if (IsInvalidCatalog(entry.GetCatalog())) {
			entry.SetCatalog(database);
		}
	}
}

shared_ptr<const StatementIdentity> StatementIdentity::OfScope(const ClientContext &context) {
	auto scope = context.access_scope;
	if (!scope) {
		return nullptr;
	}
	auto &session_path = *ClientData::Get(context).catalog_search_path;
	if (ActingRole(context) == context.security.current_role_id &&
	    (!scope->names || &scope->names->GetSearchPath() == &session_path)) {
		return nullptr;
	}
	return make_shared_ptr<StatementIdentity>(context);
}

void StatementIdentity::Assume(ClientContext &inner) const {
	ActAs(inner, role);
	ClientData::Get(inner).catalog_search_path = make_uniq<CatalogSearchPath>(inner, search_path, session_objects);
}

bool StatementIdentity::operator==(const StatementIdentity &other) const {
	return role == other.role && session_objects == other.session_objects && search_path == other.search_path;
}

void StatementIdentity::Serialize(Serializer &serializer) const {
	vector<vector<Identifier>> paths;
	for (auto &entry : search_path) {
		auto path = entry.GetSchemaPath();
		path.insert(path.begin(), entry.GetCatalog());
		paths.push_back(std::move(path));
	}
	serializer.WriteProperty(100, "role", role);
	serializer.WriteProperty(101, "search_path", paths);
	serializer.WriteProperty(102, "session_objects", session_objects);
}

shared_ptr<StatementIdentity> StatementIdentity::Deserialize(Deserializer &deserializer) {
	auto result = shared_ptr<StatementIdentity>(new StatementIdentity());
	deserializer.ReadProperty(100, "role", result->role);
	for (auto &path : deserializer.ReadProperty<vector<vector<Identifier>>>(101, "search_path")) {
		auto catalog = std::move(path.front());
		path.erase(path.begin());
		result->search_path.push_back(CatalogSearchEntry::FromSchemaPath(std::move(catalog), std::move(path)));
	}
	deserializer.ReadProperty(102, "session_objects", result->session_objects);
	return result;
}

} // namespace duckdb
