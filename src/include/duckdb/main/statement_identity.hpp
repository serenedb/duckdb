//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/main/statement_identity.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/shared_ptr.hpp"

namespace duckdb {
class ClientContext;
class Deserializer;
class Serializer;

struct StatementIdentity {
	DUCKDB_API explicit StatementIdentity(const ClientContext &context);

	DUCKDB_API static shared_ptr<const StatementIdentity> OfScope(const ClientContext &context);
	DUCKDB_API static idx_t ActingRole(const ClientContext &context);
	DUCKDB_API static void ActAs(ClientContext &context, idx_t role);

	DUCKDB_API void Assume(ClientContext &inner) const;
	DUCKDB_API bool operator==(const StatementIdentity &other) const;

	DUCKDB_API void Serialize(Serializer &serializer) const;
	DUCKDB_API static shared_ptr<StatementIdentity> Deserialize(Deserializer &deserializer);

	idx_t role = DConstants::INVALID_INDEX;
	vector<CatalogSearchEntry> search_path;
	bool session_objects = true;

private:
	StatementIdentity() = default;
};

} // namespace duckdb
