#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/comment_on_column_info.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/storage_manager.hpp"

#include <absl/algorithm/container.h>

#include <algorithm>

namespace duckdb {

void ViewCatalogEntry::Initialize(CreateViewInfo &info) {
	const bool case_sensitive = ParentCatalog().IsCaseSensitive();
	query = std::move(info.query);
	this->aliases = info.aliases;
	this->security_type = info.security_type;
	if (!info.types.empty()) {
		bind_state = ViewBindState::BOUND;
		view_columns = make_shared_ptr<ViewColumnInfo>();
		view_columns->types = info.types;
		view_columns->names = info.names;
		if (view_columns->names.empty()) {
			// DuckDB v0.9.2 and below store their names in the "aliases" field
			view_columns->names = info.aliases;
		}
		QueryResult::DeduplicateColumns(view_columns->names, nullptr, case_sensitive);
		if (view_columns->types.size() != view_columns->names.size()) {
			throw InvalidInputException(
			    "Error creating view %s - view types / names size mismatch (%d types, %d names)", name,
			    view_columns->types.size(), view_columns->names.size());
		}
	}
	this->temporary = info.temporary;
	this->sql = info.sql;
	this->internal = info.internal;
	this->dependencies = info.dependencies;
	this->comment = info.comment;
	this->tags = info.tags;
	this->column_comments = identifier_map_t<Value>(
	    info.column_comments_map.begin(), info.column_comments_map.end(), info.column_comments_map.size(),
	    IdentifierHashFunction(case_sensitive), IdentifierEquality(case_sensitive));
}

ViewCatalogEntry::ViewCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateViewInfo &info)
    : StandardEntry(CatalogType::VIEW_ENTRY, schema, catalog, info.GetViewName(), info.oid),
      bind_state(ViewBindState::UNBOUND) {
	Initialize(info);
}

//! Whether the column types of a view can be stored in its database. A view with a wide DECIMAL result (or a STRUCT
//! with only empty member names) in a database written before those is stored without types, like a view that was
//! never bound, so that older engines read it and bind it by their rules.
static bool CanStoreViewTypes(const Catalog &catalog, const vector<LogicalType> &types) {
	auto &db = catalog.GetAttached();
	if (!db.HasStorageManager()) {
		return true;
	}
	auto &storage_manager = db.GetStorageManager();
	for (auto &type : types) {
		if (!storage_manager.GetUnsupportedDecimalWidthReason(type).empty()) {
			return false;
		}
		if (storage_manager.GetStorageVersion() < StorageManager::EMPTY_MEMBER_NAMES_VERSION_ADDED &&
		    StorageManager::ContainsAllEmptyNamesStruct(type)) {
			return false;
		}
	}
	return true;
}

unique_ptr<CreateInfo> ViewCatalogEntry::GetInfo() const {
	auto result = make_uniq<CreateViewInfo>();
	result->SetQualifiedName(GetQualifiedName(name));
	result->sql = sql;
	result->query = query ? unique_ptr_cast<SQLStatement, SelectStatement>(query->Copy()) : nullptr;
	result->aliases = aliases;
	result->security_type = security_type;
	auto view_columns = GetColumnInfo();
	if (view_columns && CanStoreViewTypes(ParentCatalog(), view_columns->types)) {
		result->names = view_columns->names;
		result->types = view_columns->types;
	}
	result->temporary = temporary;
	result->dependencies = dependencies;
	result->comment = comment;
	result->tags = tags;
	result->column_comments_map = column_comments;
	return std::move(result);
}

unique_ptr<CatalogEntry> ViewCatalogEntry::AlterEntry(ClientContext &context, AlterInfo &info) {
	D_ASSERT(!internal);

	// Column comments have a special alter type
	if (info.type == AlterType::SET_COLUMN_COMMENT) {
		auto &comment_on_column_info = info.Cast<SetColumnCommentInfo>();
		auto resolved_column_name = ResolveColumnName(comment_on_column_info.column_name);
		auto copied_view = Copy(context);
		// apply the comment to the view
		auto &copied_view_entry = copied_view->Cast<ViewCatalogEntry>();
		copied_view_entry.column_comments[resolved_column_name] = comment_on_column_info.comment_value;
		return copied_view;
	}

	if (info.type == AlterType::ALTER_TABLE && !info.GetNewName()) {
		throw CatalogException("Can only modify view with ALTER VIEW statement");
	}
	return CatalogEntry::AlterEntry(context, info);
}

shared_ptr<ViewColumnInfo> ViewCatalogEntry::GetColumnInfo() const {
	return view_columns.atomic_load();
}

Value ViewCatalogEntry::GetColumnComment(idx_t column_index) {
	auto view_columns = GetColumnInfo();
	if (!view_columns) {
		throw InternalException("ViewCatalogEntry::GetColumnComment called - but view has not been bound yet");
	}
	auto &names = view_columns->names;
	if (column_index >= names.size()) {
		return Value();
	}
	auto &name = names[column_index];
	auto entry = column_comments.find(name);
	if (entry != column_comments.end()) {
		return entry->second;
	}
	return Value();
}

Identifier ViewCatalogEntry::ResolveColumnName(const Identifier &column_name) const {
	auto view_columns = GetColumnInfo();
	if (!view_columns) {
		return column_name;
	}
	auto &names = view_columns->names;
	auto visible_names = names;
	std::copy_n(aliases.begin(), MinValue(aliases.size(), names.size()), visible_names.begin());
	const IdentifierEquality same(ParentCatalog().IsCaseSensitive() && DifferOnlyInCase(visible_names));
	for (idx_t i = 0; i < names.size(); i++) {
		if (same(visible_names[i], column_name)) {
			return names[i];
		}
	}
	throw BinderException("View %s does not have a column with name %s", name, column_name);
}

void ViewCatalogEntry::BindView(ClientContext &context, BindViewAction action) {
	if (bind_state == ViewBindState::BINDING && bind_thread == ThreadUtil::GetThreadId()) {
		throw InvalidInputException("View %s was requested to be bound but this thread is already binding that "
		                            "view - this likely means the view was attempted to be bound recursively",
		                            name);
	}
	lock_guard<mutex> guard(bind_lock);
	if (action == BindViewAction::BIND_IF_UNBOUND && view_columns) {
		// already bound
		return;
	}
	auto prev_bind_state = bind_state.load();
	bind_state = ViewBindState::BINDING;
	bind_thread = ThreadUtil::GetThreadId();
	try {
		auto columns = make_shared_ptr<ViewColumnInfo>();
		Binder::BindView(context, GetQuery(), ParentCatalog().GetName(),
		                 ParentSchemaPath(ParentCatalog().GetCatalogTransaction(context)), nullptr, aliases,
		                 columns->types, columns->names);
		view_columns.atomic_store(columns);
	} catch (...) {
		bind_state = prev_bind_state;
		bind_thread = thread_id {};
		throw;
	}
	bind_state = ViewBindState::BOUND;
	bind_thread = thread_id {};
}

static bool IsBoundWith(const shared_ptr<ViewColumnInfo> &columns, const vector<LogicalType> &types,
                        const vector<Identifier> &names) {
	return columns && columns->types == types && absl::c_equal(columns->names, names, IdentifierEquality(true));
}

void ViewCatalogEntry::UpdateBinding(const vector<LogicalType> &types_p, const vector<Identifier> &names_p) {
	auto columns = view_columns.atomic_load();
	if (IsBoundWith(columns, types_p, names_p)) {
		// already bound with the current info
		return;
	}
	auto new_columns = make_shared_ptr<ViewColumnInfo>();
	new_columns->types = types_p;
	new_columns->names = names_p;
	QueryResult::DeduplicateColumns(new_columns->names, nullptr, ParentCatalog().IsCaseSensitive());
	if (IsBoundWith(columns, new_columns->types, new_columns->names)) {
		return;
	}
	lock_guard<mutex> guard(bind_lock);
	view_columns.atomic_store(new_columns);
	bind_state = ViewBindState::BOUND;
}

string ViewCatalogEntry::ToSQL() const {
	auto info = GetInfo();
	info->StripCatalogQualification();
	auto result = info->ToString();
	return result;
}

const SelectStatement &ViewCatalogEntry::GetQuery() {
	return *query;
}

unique_ptr<CatalogEntry> ViewCatalogEntry::Copy(ClientContext &context) const {
	D_ASSERT(!internal);
	auto create_info = GetInfo();

	return make_uniq<ViewCatalogEntry>(catalog, ParentSchema(context), create_info->Cast<CreateViewInfo>());
}

} // namespace duckdb
