#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/planner/legacy_case.hpp"

#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/coordinate_system_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/copy_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_index_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/pragma_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/window_function_catalog_entry.hpp"
#include "duckdb/catalog/default/default_coordinate_systems.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/catalog/default/default_table_functions.hpp"
#include "duckdb/catalog/default/default_types.hpp"
#include "duckdb/catalog/default/default_views.hpp"
#include "duckdb/catalog/dependency_list.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/parsed_data/alter_macro_info.hpp"
#include "duckdb/parser/parsed_data/alter_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_copy_function_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_sequence_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/parser/parsed_data/create_window_function_info.hpp"

#include <absl/algorithm/container.h>

namespace duckdb {

static void FindForeignKeyInformation(CatalogTransaction transaction, TableCatalogEntry &table,
                                      AlterForeignKeyType alter_fk_type,
                                      vector<unique_ptr<AlterForeignKeyInfo>> &fk_arrays,
                                      optional_ptr<const Constraint> dropped = nullptr) {
	auto &constraints = table.GetConstraints();
	auto &name = table.name;
	for (idx_t i = 0; i < constraints.size(); i++) {
		auto &cond = constraints[i];
		if (cond->type != ConstraintType::FOREIGN_KEY || (dropped && dropped.get() != cond.get())) {
			continue;
		}
		auto &fk = cond->Cast<ForeignKeyConstraint>();
		if (fk.info.type == ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE) {
			// the referenced table lives in the same (possibly nested) schema as this table
			AlterEntryData alter_data(QualifiedName::FromCatalogSchema(table.ParentCatalog().GetName(),
			                                                           table.ParentSchemaPath(transaction),
			                                                           fk.info.table),
			                          OnEntryNotFound::THROW_EXCEPTION);
			fk_arrays.push_back(make_uniq<AlterForeignKeyInfo>(std::move(alter_data), name, fk.pk_columns,
			                                                   fk.fk_columns, fk.info.pk_keys, fk.info.fk_keys,
			                                                   alter_fk_type));
		}
	}
}

static void VerifyNotReferencedByForeignKey(TableCatalogEntry &table) {
	for (auto &constraint : table.GetConstraints()) {
		if (constraint->type != ConstraintType::FOREIGN_KEY) {
			continue;
		}
		auto &fk = constraint->Cast<ForeignKeyConstraint>();
		if (fk.info.type == ForeignKeyType::FK_TYPE_PRIMARY_KEY_TABLE) {
			throw CatalogException("Could not drop the table because this table is main key table of the table %s",
			                       fk.info.table);
		}
	}
}

DuckSchemaSets::DuckSchemaSets(Catalog &catalog, DuckSchemaEntry &schema)
    : schemas(catalog),
      tables(catalog, catalog.IsSystemCatalog() ? make_uniq<DefaultViewGenerator>(catalog, schema) : nullptr),
      indexes(catalog),
      table_functions(catalog,
                      catalog.IsSystemCatalog() ? make_uniq<DefaultTableFunctionGenerator>(catalog, schema) : nullptr),
      copy_functions(catalog), pragma_functions(catalog),
      functions(catalog, catalog.IsSystemCatalog() ? make_uniq<DefaultFunctionGenerator>(catalog, schema) : nullptr),
      sequences(catalog), types(catalog, schema.internal ? make_uniq<DefaultTypeGenerator>(catalog, schema) : nullptr),
      coordinate_systems(
          catalog, catalog.IsSystemCatalog() ? make_uniq<DefaultCoordinateSystemGenerator>(catalog, schema) : nullptr) {
}

DuckSchemaEntry::DuckSchemaEntry(Catalog &catalog, CreateSchemaInfo &info,
                                 optional_ptr<SchemaCatalogEntry> parent_schema_p,
                                 shared_ptr<SchemaInfo> inherited_info, shared_ptr<DuckSchemaSets> inherited_sets)
    : SchemaCatalogEntry(catalog, info, parent_schema_p, std::move(inherited_info)), sets(std::move(inherited_sets)) {
	if (!sets) {
		sets = make_shared_ptr<DuckSchemaSets>(catalog, *this);
	}
}

unique_ptr<CatalogEntry> DuckSchemaEntry::Copy(ClientContext &context) const {
	auto info_copy = GetInfo();
	auto &cast_info = info_copy->Cast<CreateSchemaInfo>();
	return make_uniq<DuckSchemaEntry>(catalog, cast_info, nullptr, schema_info, sets);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateSchema(CatalogTransaction transaction, CreateSchemaInfo &info) {
	LogicalDependencyList dependencies;
	dependencies.AddDependency(*this);
	auto entry = make_uniq<DuckSchemaEntry>(catalog, info, *this);
	auto result = entry.get();
	if (!GetCatalogSet(CatalogType::SCHEMA_ENTRY)
	         .CreateEntry(transaction, info.SchemaName(), std::move(entry), dependencies)) {
		return nullptr;
	}
	return result;
}

optional_ptr<CatalogEntry> DuckSchemaEntry::AddEntryInternal(CatalogTransaction transaction,
                                                             unique_ptr<StandardEntry> entry,
                                                             OnCreateConflict on_conflict,
                                                             LogicalDependencyList dependencies) {
	auto entry_name = entry->name;
	auto entry_type = entry->type;
	auto result = entry.get();

	if (transaction.context) {
		auto &meta = MetaTransaction::Get(transaction.GetContext());
		auto modified_database = meta.ModifiedDatabase();
		auto &db = ParentCatalog().GetAttached();
		if (!db.IsTemporary() && !db.IsSystem()) {
			auto db_transaction = meta.TryGetTransaction(db);
			if (!modified_database || !db_transaction || db_transaction->IsReadOnly()) {
				throw InternalException(
				    "DuckSchemaEntry::AddEntryInternal called but this database is not marked as modified");
			}
		}
	}
	// first find the set for this entry
	auto &set = GetCatalogSet(entry_type);
	dependencies.AddDependency(*this);
	if (on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		auto old_entry = set.GetEntry(transaction, entry_name);
		if (old_entry) {
			return nullptr;
		}
	}

	if (on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		// CREATE OR REPLACE: first try to drop the entry
		auto old_entry = set.GetEntry(transaction, entry_name);
		if (old_entry) {
			if (dependencies.Contains(*old_entry)) {
				throw CatalogException("CREATE OR REPLACE is not allowed to depend on itself");
			}
			if (old_entry->type != entry_type) {
				throw CatalogException("Existing object %s is of type %s, trying to replace with type %s", entry_name,
				                       CatalogTypeToString(old_entry->type), CatalogTypeToString(entry_type));
			}
			(void)DropEntryInternal(transaction, *old_entry, entry_name, false, entry->internal);
		}
	}
	auto &dependency_manager = *catalog.GetDependencyManager();
	LogicalDependencyList resolved;
	for (auto dependency : entry->dependencies.Set()) {
		if (!dependency.oid && dependency.catalog == catalog.GetName()) {
			if (auto subject = dependency_manager.LookupEntry(transaction, dependency)) {
				dependency.oid = subject->oid;
			}
		}
		resolved.AddDependency(dependency);
	}
	entry->dependencies = std::move(resolved);
	// now try to add the entry
	if (!set.CreateEntry(transaction, entry_name, std::move(entry), dependencies)) {
		// entry already exists!
		if (on_conflict == OnCreateConflict::ERROR_ON_CONFLICT) {
			auto existing_entry = set.GetEntry(transaction, entry_name);
			auto existing_type = existing_entry ? existing_entry->type : entry_type;
			throw CatalogException::EntryAlreadyExists(existing_type, entry_name);
		}
		if (on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
			// the entry was created after it was dropped: by a concurrent statement of this transaction
			throw TransactionException("Catalog write-write conflict on create or replace of %s", entry_name);
		}
		return nullptr;
	}
	for (auto &dependency : dependencies.Set()) {
		if (!dependency.owned_by) {
			continue;
		}
		auto owned = dependency_manager.LookupEntry(transaction, dependency);
		if (!owned) {
			throw CatalogException::MissingEntry(dependency.entry.type, dependency.entry.name, string());
		}
		dependency_manager.AddOwnership(transaction, *result, *owned);
	}
	return result;
}

bool DuckSchemaEntry::DropEntryInternal(CatalogTransaction transaction, CatalogEntry &entry, const Identifier &name,
                                        bool cascade, bool allow_drop_internal) {
	if (entry.type == CatalogType::TABLE_ENTRY) {
		VerifyNotReferencedByForeignKey(entry.Cast<TableCatalogEntry>());
	}
	return GetCatalogSet(entry.type).DropEntry(transaction, name, cascade, allow_drop_internal);
}

void DuckSchemaEntry::RemoveForeignKeyReferences(CatalogTransaction transaction, TableCatalogEntry &table) {
	vector<unique_ptr<AlterForeignKeyInfo>> fk_arrays;
	FindForeignKeyInformation(transaction, table, AlterForeignKeyType::AFT_DELETE, fk_arrays);
	for (auto &fk_info : fk_arrays) {
		Alter(transaction, *fk_info);
	}
}

struct SerialSequence {
	reference<SequenceCatalogEntry> sequence;
	Identifier column;
};

static vector<SerialSequence> CreateSerialSequences(CatalogTransaction transaction, DuckSchemaEntry &schema,
                                                    BoundCreateTableInfo &info) {
	vector<SerialSequence> created;
	auto &table = info.Base();
	if (info.serial_sequences.empty()) {
		return created;
	}
	for (auto &serial : info.serial_sequences) {
		CreateSequenceInfo sequence_info;
		sequence_info.SetQualifiedName(schema.GetQualifiedName(serial.name));
		sequence_info.temporary = table.temporary;
		sequence_info.max_value =
		    Value::MaximumValue(table.columns.GetColumn(serial.column).Type()).GetValue<int64_t>();
		sequence_info.permissions = std::move(serial.permissions);
		auto &sequence = schema.CreateSequence(transaction, sequence_info)->Cast<SequenceCatalogEntry>();
		created.push_back(SerialSequence {sequence, serial.column});
		LogicalDependency dependency(sequence);
		dependency.owned_by = true;
		table.dependencies.AddDependency(dependency);
	}
	return created;
}

static bool SkipsTakenName(DuckSchemaEntry &schema, CatalogTransaction transaction, CatalogType type,
                           OnCreateConflict on_conflict, const Identifier &name) {
	return on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT &&
	       schema.GetCatalogSet(type).GetEntry(transaction, name);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) {
	if (SkipsTakenName(*this, transaction, CatalogType::TABLE_ENTRY, info.Base().on_conflict,
	                   info.Base().GetTableName())) {
		return nullptr;
	}
	auto serial_sequences = CreateSerialSequences(transaction, *this, info);
	auto table = make_uniq<DuckTableEntry>(catalog, *this, info);
	for (auto &serial : serial_sequences) {
		const auto column = table->GetColumn(serial.column).CatalogOid();
		if (column) {
			serial.sequence.get().owner_column = column;
		}
	}
	auto &dependencies = info.Base().dependencies;

	vector<unique_ptr<AlterForeignKeyInfo>> fk_arrays;
	FindForeignKeyInformation(transaction, *table, AlterForeignKeyType::AFT_ADD, fk_arrays);
	for (idx_t i = 0; i < fk_arrays.size(); i++) {
		auto &fk_info = *fk_arrays[i];
		auto &set = GetCatalogSet(CatalogType::TABLE_ENTRY);
		dependencies.AddDependency(*set.GetEntry(transaction, fk_info.GetQualifiedName().Name()));
	}
	for (auto &dep : dependencies.Set()) {
		table->dependencies.AddDependency(dep);
	}

	auto entry = AddEntryInternal(transaction, std::move(table), info.Base().on_conflict, dependencies);
	if (!entry) {
		return nullptr;
	}

	// add a foreign key constraint in main key table if there is a foreign key constraint
	for (auto &fk_info : fk_arrays) {
		Alter(transaction, *fk_info);
	}

	return entry;
}

static bool AlterExistingEntry(DuckSchemaEntry &schema, CatalogTransaction transaction, CreateInfo &info,
                               const Identifier &name) {
	if (info.on_conflict != OnCreateConflict::ALTER_ON_CONFLICT) {
		return false;
	}
	auto current_entry = schema.GetCatalogSet(info.type).GetEntry(transaction, name);
	if (!current_entry) {
		return false;
	}
	if (current_entry->type != info.type) {
		throw CatalogException("Existing object %s is of type %s, trying to replace with type %s", name,
		                       CatalogTypeToString(current_entry->type), CatalogTypeToString(info.type));
	}
	info.dependencies.AddDependency(schema);
	auto alter_info = info.GetAlterInfo();
	schema.Alter(transaction, *alter_info);
	return true;
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) {
	if (AlterExistingEntry(*this, transaction, info, info.GetFunctionName())) {
		return nullptr;
	}
	unique_ptr<StandardEntry> function;
	switch (info.type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
		function = make_uniq_base<StandardEntry, ScalarFunctionCatalogEntry>(catalog, *this,
		                                                                     info.Cast<CreateScalarFunctionInfo>());
		break;
	case CatalogType::TABLE_FUNCTION_ENTRY:
		function = make_uniq_base<StandardEntry, TableFunctionCatalogEntry>(catalog, *this,
		                                                                    info.Cast<CreateTableFunctionInfo>());
		break;
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		LegacyCase::Normalize(catalog, info);
		function = MacroCatalogEntry::Create(catalog, *this, info.Cast<CreateMacroInfo>());
		break;
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
		D_ASSERT(info.type == CatalogType::AGGREGATE_FUNCTION_ENTRY);
		// create an aggregate function
		function = make_uniq_base<StandardEntry, AggregateFunctionCatalogEntry>(
		    catalog, *this, info.Cast<CreateAggregateFunctionInfo>());
		break;
	case CatalogType::WINDOW_FUNCTION_ENTRY:
		D_ASSERT(info.type == CatalogType::WINDOW_FUNCTION_ENTRY);
		// create a window function
		function = make_uniq_base<StandardEntry, WindowFunctionCatalogEntry>(catalog, *this,
		                                                                     info.Cast<CreateWindowFunctionInfo>());
		break;
	default:
		throw InternalException("Unknown function type \"%s\"", CatalogTypeToString(info.type));
	}
	function->internal = info.internal;
	return AddEntry(transaction, std::move(function), info.on_conflict);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::AddEntry(CatalogTransaction transaction, unique_ptr<StandardEntry> entry,
                                                     OnCreateConflict on_conflict) {
	LogicalDependencyList dependencies = entry->dependencies;
	return AddEntryInternal(transaction, std::move(entry), on_conflict, dependencies);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) {
	auto sequence = make_uniq<SequenceCatalogEntry>(catalog, *this, info);
	auto result = AddEntry(transaction, std::move(sequence), info.on_conflict);
	if (result && !info.owned_by.empty()) {
		const bool drops_column = info.serial && catalog.Compatibility() != SqlCompatibility::POSTGRES;
		const auto owner_end = drops_column ? info.owned_by.end() - 1 : info.owned_by.end();
		ChangeOwnershipInfo ownership(CatalogType::SEQUENCE_ENTRY,
		                              AlterEntryData(GetQualifiedName(result->name), OnEntryNotFound::THROW_EXCEPTION),
		                              Identifier(), *(owner_end - 1));
		ownership.owner_path.assign(info.owned_by.begin(), owner_end);
		Alter(transaction, ownership);
	}
	return result;
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateType(CatalogTransaction transaction, CreateTypeInfo &info) {
	if (SkipsTakenName(*this, transaction, CatalogType::TYPE_ENTRY, info.on_conflict, info.GetQualifiedName().Name())) {
		return nullptr;
	}
	auto type_entry = make_uniq<TypeCatalogEntry>(catalog, *this, info);
	return AddEntry(transaction, std::move(type_entry), info.on_conflict);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateView(CatalogTransaction transaction, CreateViewInfo &info) {
	// Catalog API callers can install a parsed view without going through the CREATE binder.
	LegacyCase::Normalize(catalog, info);
	if (AlterExistingEntry(*this, transaction, info, info.GetViewName())) {
		return nullptr;
	}
	auto view = make_uniq<ViewCatalogEntry>(catalog, *this, info);
	return AddEntry(transaction, std::move(view), info.on_conflict);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
                                                        TableCatalogEntry &table) {
	if (!info.tablespace.empty()) {
		throw CatalogException("TABLESPACE is not supported for indexes in a %s catalog", catalog.GetCatalogType());
	}
	if (SkipsTakenName(*this, transaction, CatalogType::INDEX_ENTRY, info.on_conflict, info.GetIndexName())) {
		return nullptr;
	}
	info.table_oid = table.oid;
	// indexes do not require CASCADE to be dropped, they are simply always dropped along with the table
	info.dependencies.AddDependency(table, DependencyDependentFlags());

	LegacyCase::Normalize(catalog, info);
	auto index = make_uniq<DuckIndexEntry>(catalog, *this, info, table);
	auto dependencies = index->dependencies;
	return AddEntryInternal(transaction, std::move(index), info.on_conflict, dependencies);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateCoordinateSystem(CatalogTransaction transaction,
                                                                   CreateCoordinateSystemInfo &info) {
	auto coordinate_system = make_uniq<CoordinateSystemCatalogEntry>(catalog, *this, info);
	coordinate_system->internal = info.internal;
	return AddEntry(transaction, std::move(coordinate_system), info.on_conflict);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateTableFunction(CatalogTransaction transaction,
                                                                CreateTableFunctionInfo &info) {
	auto table_function = make_uniq<TableFunctionCatalogEntry>(catalog, *this, info);
	table_function->internal = info.internal;
	return AddEntry(transaction, std::move(table_function), info.on_conflict);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreateCopyFunction(CatalogTransaction transaction,
                                                               CreateCopyFunctionInfo &info) {
	auto copy_function = make_uniq<CopyFunctionCatalogEntry>(catalog, *this, info);
	copy_function->internal = info.internal;
	return AddEntry(transaction, std::move(copy_function), info.on_conflict);
}

optional_ptr<CatalogEntry> DuckSchemaEntry::CreatePragmaFunction(CatalogTransaction transaction,
                                                                 CreatePragmaFunctionInfo &info) {
	auto pragma_function = make_uniq<PragmaFunctionCatalogEntry>(catalog, *this, info);
	pragma_function->internal = info.internal;
	return AddEntry(transaction, std::move(pragma_function), info.on_conflict);
}

static void MoveAlong(DuckSchemaEntry &schema, CatalogTransaction transaction, const catalog_entry_vector_t &entries,
                      AlterInfo &info) {
	for (auto &part : entries) {
		auto &entry = part.get();
		D_ASSERT(entry.ParentSchema(transaction).GetSchemaInfo() == schema.GetSchemaInfo());
		schema.GetCatalogSet(entry.type).AlterEntry(transaction, entry.name, info);
	}
}

static void QualifyOwner(DuckSchemaEntry &schema, CatalogTransaction transaction, ChangeOwnershipInfo &ownership) {
	const auto &path = ownership.owner_path;
	if (schema.ParentCatalog().Compatibility() == SqlCompatibility::POSTGRES && !path.empty()) {
		if (path.size() < 2) {
			throw InvalidInputException("invalid OWNED BY option");
		}
		const auto qualification = std::span<const Identifier>(path).first(path.size() - 2);
		if (!qualification.empty() && !schema.IsNamedBy(transaction, qualification)) {
			throw CatalogException("sequence must be in same schema as table it is linked to");
		}
		const auto &table = path[path.size() - 2];
		auto owner = schema.GetEntry(transaction, CatalogType::TABLE_ENTRY, table);
		if (!owner || owner->type != CatalogType::TABLE_ENTRY) {
			throw CatalogException::MissingObject(CatalogType::TABLE_ENTRY, table);
		}
		if (!owner->Cast<TableCatalogEntry>().ColumnExists(path.back())) {
			throw CatalogException("column \"%s\" of relation \"%s\" does not exist", path.back().GetIdentifierName(),
			                       table.GetIdentifierName());
		}
		ownership.owner_schema = Identifier();
		ownership.owner_name = table;
		return;
	}
	if (ownership.owner_name.empty()) {
		return;
	}
	if (ownership.owner_path.size() > 1) {
		const auto qualification =
		    std::span<const Identifier>(ownership.owner_path).first(ownership.owner_path.size() - 1);
		ownership.owner_schema = schema.IsNamedBy(transaction, qualification) ? Identifier() : qualification.back();
	}
	if (ownership.owner_schema.empty() && !schema.GetSchemaInfo()->parent) {
		ownership.owner_schema = schema.name;
	}
}

void DuckSchemaEntry::Alter(CatalogTransaction transaction, AlterInfo &info) {
	CatalogType type = info.GetCatalogType();

	if (info.type == AlterType::ALTER_SCALAR_FUNCTION &&
	    info.Cast<AlterScalarFunctionInfo>().alter_scalar_function_type ==
	        AlterScalarFunctionType::RENAME_SCALAR_FUNCTION) {
		auto &name = info.GetQualifiedName().Name();
		for (auto kind : {CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::TABLE_MACRO_ENTRY}) {
			auto &kind_set = GetCatalogSet(kind);
			if (kind_set.GetEntry(transaction, name)) {
				if (!kind_set.AlterEntry(transaction, name, info) &&
				    info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
					throw CatalogException::MissingEntry(CatalogType::MACRO_ENTRY, name, string());
				}
				return;
			}
		}
		if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
			throw CatalogException::MissingEntry(CatalogType::MACRO_ENTRY, name, string());
		}
		return;
	}

	const auto new_schema = info.GetNewSchema();
	if (new_schema && catalog.GetSchema(NoCheck, transaction, *new_schema).GetSchemaInfo() == GetSchemaInfo()) {
		return;
	}

	auto &set = GetCatalogSet(type);
	if (info.type == AlterType::CHANGE_OWNERSHIP) {
		QualifyOwner(*this, transaction, info.Cast<ChangeOwnershipInfo>());
		if (!set.AlterEntry(transaction, info.GetQualifiedName().Name(), info) ||
		    !set.AlterOwnership(transaction, info.Cast<ChangeOwnershipInfo>())) {
			throw CatalogException("Couldn't change ownership!");
		}
	} else {
		auto &name = info.GetQualifiedName().Name();
		vector<unique_ptr<AlterForeignKeyInfo>> fk_arrays;
		optional_idx dropped_index;
		if (info.type == AlterType::ALTER_TABLE &&
		    info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::DROP_CONSTRAINT) {
			auto entry = set.GetEntry(transaction, name);
			if (entry && entry->type == CatalogType::TABLE_ENTRY) {
				auto &table = entry->Cast<DuckTableEntry>();
				const auto dropped = table.FindConstraint(info.Cast<DropConstraintInfo>().constraint_name);
				if (dropped && absl::c_count_if(table.GetConstraints(), [&](const unique_ptr<Constraint> &constraint) {
					               return constraint->Equals(*dropped);
				               }) == 1) {
					FindForeignKeyInformation(transaction, table, AlterForeignKeyType::AFT_DELETE, fk_arrays, dropped);
				}
				if (dropped && dropped->NeedsBackingIndex()) {
					dropped_index = dropped->GetBackingIndexOid();
				}
			}
		}
		catalog_entry_vector_t following;
		if (new_schema && transaction.transaction) {
			if (auto moved = set.GetEntry(transaction, name)) {
				auto &dependency_manager = *catalog.GetDependencyManager();
				MoveAlong(*this, transaction, dependency_manager.OwnedEntries(transaction, *moved), info);
				following = dependency_manager.FollowingDependents(transaction, *moved);
			}
		}
		if (!set.AlterEntry(transaction, name, info)) {
			throw CatalogException::MissingEntry(type, name, string());
		}
		if (dropped_index.IsValid() && transaction.transaction) {
			LocalStorage::Get(transaction.transaction->Cast<DuckTransaction>()).DropIndex(dropped_index.GetIndex());
		}
		MoveAlong(*this, transaction, following, info);
		if (info.type == AlterType::ALTER_TABLE &&
		    info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::REMOVE_COLUMN &&
		    info.bind_mode != AlterBindMode::SKIP_BINDING) {
			for (auto &index : info.Cast<RemoveColumnInfo>().dropped_indexes) {
				DropInfo drop;
				drop.type = CatalogType::INDEX_ENTRY;
				drop.SetQualifiedName(GetQualifiedName(index));
				DropEntry(transaction.GetContext(), drop);
			}
		}
		for (auto &fk_array : fk_arrays) {
			Alter(transaction, *fk_array);
		}
	}
}

void DuckSchemaEntry::Scan(ClientContext &context, CatalogType type,
                           const std::function<void(CatalogEntry &)> &callback) {
	Scan(GetCatalogTransaction(context), type, callback);
}

void DuckSchemaEntry::Scan(CatalogTransaction transaction, CatalogType type,
                           const std::function<void(CatalogEntry &)> &callback) {
	GetCatalogSet(type).Scan(transaction, callback);
}

void DuckSchemaEntry::Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) {
	Scan(type, VisibilityBound::AllCommitted(), callback);
}

void DuckSchemaEntry::Scan(CatalogType type, VisibilityBound bound,
                           const std::function<void(CatalogEntry &)> &callback) {
	auto &set = GetCatalogSet(type);
	set.Scan(bound, callback);
}

void DuckSchemaEntry::DropEntry(ClientContext &context, DropInfo &info) {
	if (info.type == CatalogType::TRIGGER_ENTRY) {
		throw InternalException("Triggers should be dropped through their table, not through the schema");
	}
	auto &set = GetCatalogSet(info.type);

	// first find the entry
	auto transaction = GetCatalogTransaction(context);
	auto existing_entry = set.GetEntry(transaction, info.GetQualifiedName().Name());
	if (!existing_entry) {
		throw InternalException("Failed to drop entry %s - entry could not be found", info.GetQualifiedName().Name());
	}
	if (existing_entry->type != info.type) {
		throw CatalogException("Existing object %s is of type %s, trying to drop type %s",
		                       info.GetQualifiedName().Name(), CatalogTypeToString(existing_entry->type),
		                       CatalogTypeToString(info.type));
	}

	if (info.has_func_args) {
		auto &macro = existing_entry->Cast<MacroCatalogEntry>();
		if (macro.macros.size() > 1 || !macro.FindMember(info.func_parameters).IsValid()) {
			RemoveMacroOverloadInfo remove_info(AlterEntryData(info.GetQualifiedName(), info.if_not_found), info.type,
			                                    info.func_parameters);
			remove_info.allow_internal = info.allow_drop_internal;
			Alter(transaction, remove_info);
			return;
		}
	}

	if (!DropEntryInternal(transaction, *existing_entry, info.GetQualifiedName().Name(), info.cascade,
	                       info.allow_drop_internal)) {
		throw InternalException("Could not drop element because of an internal error");
	}
}

optional_ptr<CatalogEntry> DuckSchemaEntry::LookupEntry(CatalogTransaction transaction,
                                                        const EntryLookupInfo &lookup_info) {
	auto set = sets->FindCatalogSet(lookup_info.GetCatalogType());
	if (!set) {
		return nullptr;
	}
	return set->GetEntry(transaction, lookup_info.GetEntryIdentifier());
}

CatalogSet::EntryLookup DuckSchemaEntry::LookupEntryDetailed(CatalogTransaction transaction,
                                                             const EntryLookupInfo &lookup_info) {
	auto set = sets->FindCatalogSet(lookup_info.GetCatalogType());
	if (!set) {
		return {nullptr, CatalogSet::EntryLookup::FailureReason::NOT_PRESENT};
	}
	return set->GetEntryDetailed(transaction, lookup_info.GetEntryIdentifier());
}

SimilarCatalogEntry DuckSchemaEntry::GetSimilarEntry(CatalogTransaction transaction,
                                                     const EntryLookupInfo &lookup_info) {
	auto set = sets->FindCatalogSet(lookup_info.GetCatalogType());
	if (!set) {
		return {};
	}
	if (!transaction.context) {
		return set->SimilarEntry(transaction, lookup_info.GetEntryIdentifier());
	}
	CatalogEntryRetriever retriever(*transaction.context);
	return set->SimilarEntry(transaction, lookup_info.GetEntryIdentifier(),
	                         [&](CatalogEntry &entry) { return retriever.Shows(entry); });
}

CatalogSet &DuckSchemaEntry::GetCatalogSet(CatalogType type) {
	return sets->GetCatalogSet(type);
}

CatalogSet &DuckSchemaSets::GetCatalogSet(CatalogType type) {
	auto set = FindCatalogSet(type);
	if (!set) {
		throw InternalException({{"catalog_type", CatalogTypeToString(type)}}, "Unsupported catalog type in schema");
	}
	return *set;
}

optional_ptr<CatalogSet> DuckSchemaSets::FindCatalogSet(CatalogType type) {
	switch (type) {
	case CatalogType::SCHEMA_ENTRY:
		return schemas;
	case CatalogType::VIEW_ENTRY:
	case CatalogType::TABLE_ENTRY:
		return tables;
	case CatalogType::INDEX_ENTRY:
		return indexes;
	case CatalogType::TABLE_FUNCTION_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		return table_functions;
	case CatalogType::COPY_FUNCTION_ENTRY:
		return copy_functions;
	case CatalogType::PRAGMA_FUNCTION_ENTRY:
		return pragma_functions;
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
	case CatalogType::SCALAR_FUNCTION_ENTRY:
	case CatalogType::MACRO_ENTRY:
	case CatalogType::WINDOW_FUNCTION_ENTRY:
		return functions;
	case CatalogType::SEQUENCE_ENTRY:
		return sequences;
	case CatalogType::COORDINATE_SYSTEM_ENTRY:
		return coordinate_systems;
	case CatalogType::TYPE_ENTRY:
		return types;
	default:
		return nullptr;
	}
}

void DuckSchemaEntry::Verify(Catalog &catalog) {
	InCatalogEntry::Verify(catalog);
	sets->Verify(catalog);
}

void DuckSchemaSets::Verify(Catalog &catalog) {
	schemas.Verify(catalog);
	tables.Verify(catalog);
	indexes.Verify(catalog);
	table_functions.Verify(catalog);
	copy_functions.Verify(catalog);
	pragma_functions.Verify(catalog);
	functions.Verify(catalog);
	sequences.Verify(catalog);
	types.Verify(catalog);
}

} // namespace duckdb
