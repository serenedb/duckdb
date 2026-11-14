#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/planner/binding_alias.hpp"

namespace duckdb {

IndexCatalogEntry::IndexCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateIndexInfo &info)
    : StandardEntry(CatalogType::INDEX_ENTRY, schema, catalog, info.GetIndexName(), info.oid), sql(info.sql),
      options(info.options), index_type(info.index_type), index_constraint_type(info.constraint_type),
      column_ids(info.column_ids), column_opclasses(info.column_opclasses),
      column_opclass_options(info.column_opclass_options), table_oid(info.table_oid) {
	this->temporary = info.temporary;
	this->dependencies = info.dependencies;
	this->comment = info.comment;
	this->tags = info.tags;
	this->permissions = info.permissions;
	for (auto &expr : info.expressions) {
		D_ASSERT(expr);
		expressions.push_back(expr->Copy());
	}
	for (auto &parsed_expr : info.parsed_expressions) {
		D_ASSERT(parsed_expr);
		parsed_expressions.push_back(parsed_expr->Copy());
	}
	if (info.where_clause) {
		where_clause = info.where_clause->Copy();
	}
}

unique_ptr<CreateInfo> IndexCatalogEntry::GetInfo() const {
	auto result = make_uniq<CreateIndexInfo>();
	result->SetQualifiedName(GetQualifiedName(name));
	result->table = GetTableName();
	result->table_oid = table_oid;

	result->temporary = temporary;
	result->sql = sql;
	result->index_type = index_type;
	result->constraint_type = index_constraint_type;
	result->column_ids = column_ids;
	result->dependencies = dependencies;

	for (auto &expr : expressions) {
		result->expressions.push_back(expr->Copy());
	}
	for (auto &expr : parsed_expressions) {
		result->parsed_expressions.push_back(expr->Copy());
	}
	if (where_clause) {
		result->where_clause = where_clause->Copy();
	}
	result->column_opclasses = column_opclasses;
	result->column_opclass_options = column_opclass_options;

	result->comment = comment;
	result->tags = tags;
	result->permissions = permissions;
	result->options = options;

	return std::move(result);
}

optional_ptr<CatalogEntry> IndexCatalogEntry::GetRelation(CatalogTransaction transaction) const {
	return ParentSchema(transaction).GetEntry(transaction, CatalogType::TABLE_ENTRY, GetTableName());
}

TableCatalogEntry &IndexCatalogEntry::GetTable(CatalogTransaction transaction) const {
	auto table = GetRelation(transaction);
	if (!table) {
		throw InternalException("Index %s refers to table %s, which does not exist", name, GetTableName());
	}
	return table->Cast<TableCatalogEntry>();
}

string IndexCatalogEntry::ToSQL() const {
	auto info = GetInfo();
	info->StripCatalogQualification();
	return info->ToString();
}

idx_t IndexCatalogEntry::GetColumnNameIndex(const ColumnRefExpression &colref, const TableCatalogEntry &table,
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

optional_ptr<IndexCatalogEntry> IndexCatalogEntry::Find(SchemaCatalogEntry &schema, CatalogTransaction transaction,
                                                        const Identifier &name, idx_t oid) {
	auto entry = schema.GetEntry(transaction, CatalogType::INDEX_ENTRY, name);
	if (entry && entry->oid == oid) {
		return entry->Cast<IndexCatalogEntry>();
	}
	optional_ptr<IndexCatalogEntry> result;
	schema.Scan(transaction, CatalogType::INDEX_ENTRY, [&](CatalogEntry &index) {
		if (index.oid == oid) {
			result = index.Cast<IndexCatalogEntry>();
		}
	});
	return result;
}

bool IndexCatalogEntry::IsUnique() const {
	return (index_constraint_type == IndexConstraintType::UNIQUE ||
	        index_constraint_type == IndexConstraintType::PRIMARY);
}

bool IndexCatalogEntry::IsPrimary() const {
	return (index_constraint_type == IndexConstraintType::PRIMARY);
}

} // namespace duckdb
