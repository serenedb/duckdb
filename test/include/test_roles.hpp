//===----------------------------------------------------------------------===//
//                         DuckDB
//
// test_roles.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_entry/database_entry.hpp"
#include "duckdb/catalog/catalog_entry/role_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/catalog/role_graph.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_database_info.hpp"
#include "duckdb/parser/parsed_data/create_role_info.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

namespace duckdb {

struct TestRole {
	idx_t oid;
	const char *name;
	RoleOption options;
	RoleCapability capability = RoleCapability::None;
};

inline constexpr TestRole TEST_ADMIN {BOOTSTRAP_ROLE_OID, "admin", RoleOption::Superuser | RoleOption::Login};
inline constexpr TestRole TEST_READER {BOOTSTRAP_ROLE_OID + 16, "reader", RoleOption::Login};
inline constexpr TestRole TEST_WRITER {BOOTSTRAP_ROLE_OID + 17, "writer", RoleOption::Login};
inline constexpr TestRole TEST_LOADER {BOOTSTRAP_ROLE_OID + 18, "loader", RoleOption::Login,
                                       RoleCapability::ReadServerFiles};
inline constexpr TestRole TEST_ROLES[] = {TEST_ADMIN, TEST_READER, TEST_WRITER, TEST_LOADER};

class TestSystemCatalog : public DuckCatalog {
public:
	explicit TestSystemCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, CatalogType type,
	                                       const Identifier &name) override {
		if (type == CatalogType::ROLE_ENTRY) {
			for (auto &role : TEST_ROLES) {
				if (name == role.name) {
					return GetRole(role);
				}
			}
			return nullptr;
		}
		if (type != CatalogType::DATABASE_ENTRY) {
			return DuckCatalog::LookupEntry(transaction, type, name);
		}
		lock_guard<mutex> guard(entries_lock);
		auto &database = databases[name];
		if (!database) {
			CreateDatabaseInfo info;
			info.SetName(name);
			info.permissions.owner = TEST_ADMIN.oid;
			info.permissions.acl = {{.grantee = ACL_ID_PUBLIC, .grantor = TEST_ADMIN.oid, .privs = AclMode::Connect}};
			database = make_uniq<DatabaseEntry>(*this, info);
		}
		return database.get();
	}

	optional_ptr<CatalogEntry> LookupOwner(CatalogTransaction transaction, idx_t oid) override {
		for (auto &role : TEST_ROLES) {
			if (role.oid == oid) {
				return GetRole(role);
			}
		}
		return DuckCatalog::LookupOwner(transaction, oid);
	}

private:
	optional_ptr<CatalogEntry> GetRole(const TestRole &role) {
		lock_guard<mutex> guard(entries_lock);
		auto &entry = roles[role.oid];
		if (!entry) {
			CreateRoleInfo info;
			info.SetName(Identifier(role.name));
			info.oid = role.oid;
			info.options = role.options;
			entry = make_uniq<RoleEntry>(*this, info);
		}
		return entry.get();
	}

	mutex entries_lock;
	identifier_map_t<unique_ptr<DatabaseEntry>> databases;
	unordered_map<idx_t, unique_ptr<RoleEntry>> roles;
};

inline void UseTestRoles(DBConfig &config) {
	config.create_internal_catalog = [](AttachedDatabase &db) {
		InternalCatalog result;
		if (db.IsSystem()) {
			result.catalog = make_uniq<TestSystemCatalog>(db);
		}
		return result;
	};
}

inline void PublishTestRoles(DuckDB &db) {
	unordered_map<idx_t, SecuritySnapshot::Node> nodes;
	for (auto &role : TEST_ROLES) {
		vector<Membership> member_of;
		if (role.capability != RoleCapability::None) {
			const auto predefined = PredefinedRoleOid(role.capability);
			nodes[predefined].name = "predefined_" + to_string(predefined);
			member_of.push_back(Membership {.role = predefined, .grantor = TEST_ADMIN.oid});
		}
		nodes[role.oid] = SecuritySnapshot::Node {role.name, role.options, std::move(member_of)};
	}
	db.instance->PublishSecurity(
	    make_shared_ptr<const SecuritySnapshot>(std::move(nodes), unordered_map<string, idx_t>()), 1);
}

inline void ActAs(Connection &con, const TestRole &role) {
	con.context->security.SetCurrentRole(*con.context, role.oid);
}

} // namespace duckdb
