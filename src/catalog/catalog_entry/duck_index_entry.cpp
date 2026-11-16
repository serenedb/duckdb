#include "duckdb/catalog/catalog_entry/duck_index_entry.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/binding_alias.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/transaction/commit_state.hpp"

namespace duckdb {

IndexDataTableInfo::IndexDataTableInfo(shared_ptr<DataTableInfo> info_p) : info(std::move(info_p)) {
}

void DuckIndexEntry::SetAsRoot(optional_ptr<CatalogTransaction> transaction, optional_ptr<CatalogEntry> previous) {
	if (!info || !info->info) {
		return;
	}
	info->info->GetIndexes().RenameIndex(oid, name);
}

void DuckIndexEntry::Rollback(CatalogEntry &prev_entry) {
	if (!info || !info->info) {
		return;
	}
	if (CreatedObject(prev_entry)) {
		info->info->GetIndexes().RemoveIndex(oid);
	}
}

DuckIndexEntry::DuckIndexEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateIndexInfo &create_info,
                               TableCatalogEntry &table_p)
    : IndexCatalogEntry(catalog, schema, create_info), initial_index_size(0), table_name(table_p.name) {
	auto &table = table_p.Cast<DuckTableEntry>();
	auto &storage = table.GetStorage();
	info = make_shared_ptr<IndexDataTableInfo>(storage.GetDataTableInfo());
}

DuckIndexEntry::DuckIndexEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateIndexInfo &create_info,
                               shared_ptr<IndexDataTableInfo> storage_info)
    : IndexCatalogEntry(catalog, schema, create_info), info(std::move(storage_info)), initial_index_size(0),
      table_name(create_info.table) {
}

unique_ptr<CatalogEntry> DuckIndexEntry::Copy(ClientContext &context) const {
	auto info_copy = GetInfo();
	auto &cast_info = info_copy->Cast<CreateIndexInfo>();

	auto result = make_uniq<DuckIndexEntry>(catalog, ParentSchema(context), cast_info, info);
	result->initial_index_size = initial_index_size;

	return std::move(result);
}

static idx_t IndexKeyColumnNameIndex(const ColumnRefExpression &colref, const TableCatalogEntry &table,
                                     const BindingAlias &table_alias) {
	auto &names = colref.ColumnNames();
	for (idx_t column_idx = names.size() - 1; column_idx > 0; column_idx--) {
		if (!table.ColumnExists(names[column_idx])) {
			continue;
		}
		for (auto &qualification : BindingAlias::TableQualifications(names, column_idx - 1)) {
			if (table_alias.Matches(qualification)) {
				return column_idx;
			}
		}
	}
	return 0;
}

static bool RenameColumnReferences(CreateIndexInfo &definition, const TableCatalogEntry &table,
                                   const std::function<bool(vector<Identifier> &names, idx_t column_idx)> &rename) {
	BindingAlias table_alias(table);
	bool renamed = false;
	auto rename_expression = [&](ParsedExpression &expr) {
		ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(expr, [&](ColumnRefExpression &colref) {
			if (rename(colref.ColumnNamesMutable(), IndexKeyColumnNameIndex(colref, table, table_alias))) {
				renamed = true;
			}
		});
	};
	for (auto &expr : definition.expressions) {
		rename_expression(*expr);
	}
	for (auto &expr : definition.parsed_expressions) {
		rename_expression(*expr);
	}
	if (definition.where_clause) {
		rename_expression(*definition.where_clause);
	}
	return renamed;
}

static void AddReadColumn(const TableCatalogEntry &table, const ColumnDefinition &column,
                          logical_index_set_t &columns) {
	if (!columns.insert(column.Logical()).second || column.Category() != TableColumnType::GENERATED_VIRTUAL) {
		return;
	}
	vector<string> dependencies;
	column.GetListOfDependencies(dependencies);
	for (auto &dependency : dependencies) {
		Identifier name(dependency);
		if (table.ColumnExists(name)) {
			AddReadColumn(table, table.GetColumn(name), columns);
		}
	}
}

logical_index_set_t DuckIndexEntry::GetReadColumns(const TableCatalogEntry &table) const {
	logical_index_set_t columns;
	BindingAlias table_alias(table);
	auto add_expression = [&](const ParsedExpression &expr) {
		ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(expr, [&](const ColumnRefExpression &colref) {
			auto &name = colref.ColumnNames()[IndexKeyColumnNameIndex(colref, table, table_alias)];
			if (table.ColumnExists(name)) {
				AddReadColumn(table, table.GetColumn(name), columns);
			}
		});
	};
	for (auto &expr : parsed_expressions) {
		add_expression(*expr);
	}
	if (where_clause) {
		add_expression(*where_clause);
	}
	return columns;
}

static void RenameTableDependency(LogicalDependencyList &dependencies, const Identifier &old_name,
                                  const Identifier &new_name) {
	LogicalDependencyList renamed;
	for (auto &dependency : dependencies.Set()) {
		auto copy = dependency;
		if (copy.entry.type == CatalogType::TABLE_ENTRY && copy.entry.name == old_name) {
			copy.entry.name = new_name;
		}
		renamed.AddDependency(copy);
	}
	dependencies = std::move(renamed);
}

unique_ptr<CatalogEntry> DuckIndexEntry::AlterEntry(CatalogTransaction transaction, AlterInfo &alter_info) {
	if (alter_info.type != AlterType::ALTER_TABLE) {
		return IndexCatalogEntry::AlterEntry(transaction, alter_info);
	}
	auto &table_info = alter_info.Cast<AlterTableInfo>();
	if (table_info.alter_table_type != AlterTableType::RENAME_TABLE &&
	    table_info.alter_table_type != AlterTableType::RENAME_COLUMN) {
		return IndexCatalogEntry::AlterEntry(transaction, alter_info);
	}
	auto &table = GetTable(transaction);
	auto definition = GetInfo();
	auto &index_info = definition->Cast<CreateIndexInfo>();
	if (table_info.alter_table_type == AlterTableType::RENAME_TABLE) {
		auto &new_table_name = table_info.Cast<RenameTableInfo>().new_table_name;
		RenameColumnReferences(index_info, table, [&](vector<Identifier> &names, idx_t column_idx) {
			if (column_idx == 0) {
				return false;
			}
			names[column_idx - 1] = new_table_name;
			return true;
		});
		RenameTableDependency(index_info.dependencies, table.name, new_table_name);
		index_info.table = new_table_name;
	} else {
		auto &rename_info = table_info.Cast<RenameColumnInfo>();
		auto renamed = RenameColumnReferences(index_info, table, [&](vector<Identifier> &names, idx_t column_idx) {
			if (names[column_idx] == rename_info.old_name) {
				names[column_idx] = rename_info.new_name;
				return true;
			}
			return false;
		});
		if (!renamed) {
			return nullptr;
		}
	}
	index_info.sql = index_info.ToString();
	return make_uniq<DuckIndexEntry>(catalog, ParentSchema(transaction), index_info, info);
}

Identifier DuckIndexEntry::GetSchemaName() const {
	return GetDataTableInfo().GetSchemaName();
}

Identifier DuckIndexEntry::GetTableName() const {
	return table_name;
}

DataTableInfo &DuckIndexEntry::GetDataTableInfo() const {
	return *info->info;
}

void DuckIndexEntry::CommitDrop(CommitDropState &drop_state) {
	D_ASSERT(info);
	drop_state.RemoveIndex(GetDataTableInfo().GetIndexes(), oid);
}

} // namespace duckdb
