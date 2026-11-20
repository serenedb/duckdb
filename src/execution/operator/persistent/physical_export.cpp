#include "duckdb/execution/operator/persistent/physical_export.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/meta_pipeline.hpp"
#include "duckdb/parallel/pipeline.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/parsed_data/alter_job_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_job_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_sequence_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/transaction/transaction.hpp"

#include <algorithm>
#include <sstream>

namespace duckdb {

using duckdb::stringstream;

PhysicalExport::PhysicalExport(PhysicalPlan &physical_plan, vector<LogicalType> types, CopyFunction function,
                               unique_ptr<CopyInfo> info, idx_t estimated_cardinality,
                               unique_ptr<BoundExportData> exported_tables)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXPORT, std::move(types), estimated_cardinality),
      function(std::move(function)), info(std::move(info)), exported_tables(std::move(exported_tables)) {
}

static QualifiedName NameInDatabase(const CatalogEntry &entry, const Identifier &name) {
	auto result = entry.Cast<StandardEntry>().GetQualifiedName(name);
	result.StripCatalog();
	return result;
}

static string CommentTarget(CatalogEntry &entry) {
	switch (entry.type) {
	case CatalogType::TABLE_ENTRY:
		return "TABLE";
	case CatalogType::VIEW_ENTRY:
		return "VIEW";
	case CatalogType::SEQUENCE_ENTRY:
		return "SEQUENCE";
	case CatalogType::INDEX_ENTRY:
		return "INDEX";
	case CatalogType::TYPE_ENTRY:
		return "TYPE";
	case CatalogType::MACRO_ENTRY:
		return "MACRO";
	case CatalogType::TABLE_MACRO_ENTRY:
		return "MACRO TABLE";
	default:
		return string();
	}
}

static void WriteColumnComment(stringstream &ss, const string &table, const Identifier &column, const Value &comment) {
	if (!comment.IsNull()) {
		ss << "COMMENT ON COLUMN " << table << "." << SQLIdentifier(column) << " IS " << comment.ToSQLString() << ";\n";
	}
}

static void WriteViewColumnComments(stringstream &ss, const string &name, const CreateViewInfo &view) {
	auto columns = view.names;
	if (columns.empty()) {
		for (auto &comment : view.column_comments_map) {
			columns.push_back(comment.first);
		}
		std::sort(columns.begin(), columns.end(), [](const Identifier &left, const Identifier &right) {
			return left.GetIdentifierName() < right.GetIdentifierName();
		});
	}
	for (idx_t i = 0; i < columns.size(); i++) {
		auto comment = view.column_comments_map.find(columns[i]);
		if (comment == view.column_comments_map.end()) {
			continue;
		}
		const bool aliased = !view.names.empty() && i < view.aliases.size();
		WriteColumnComment(ss, name, aliased ? view.aliases[i] : columns[i], comment->second);
	}
}

static void WriteComments(stringstream &ss, CatalogEntry &entry, const CreateInfo &info) {
	auto target = CommentTarget(entry);
	if (target.empty()) {
		return;
	}
	auto name = NameInDatabase(entry, entry.name).ToString(QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA);
	if (!entry.comment.IsNull()) {
		ss << "COMMENT ON " << target << " " << name << " IS " << entry.comment.ToSQLString() << ";\n";
	}
	if (entry.type == CatalogType::TABLE_ENTRY) {
		for (auto &column : entry.Cast<TableCatalogEntry>().GetColumns().Logical()) {
			WriteColumnComment(ss, name, column.Name(), column.Comment());
		}
	} else if (info.type == CatalogType::VIEW_ENTRY) {
		WriteViewColumnComments(ss, name, info.Cast<CreateViewInfo>());
	}
}

unordered_map<idx_t, QualifiedName> PhysicalExport::GetUserTypes(const catalog_entry_vector_t &entries,
                                                                 const Identifier &database) {
	unordered_map<idx_t, QualifiedName> result;
	for (auto &entry : entries) {
		if (entry.get().type == CatalogType::TYPE_ENTRY) {
			result.emplace(entry.get().oid, QualifiedName::FromCatalogSchema(database, entry.get().ParentSchemaPath(),
			                                                                 entry.get().name));
		}
	}
	return result;
}

void PhysicalExport::ForEachType(CreateInfo &info, absl::FunctionRef<void(LogicalType &)> callback) {
	switch (info.type) {
	case CatalogType::TABLE_ENTRY: {
		auto &columns = info.Cast<CreateTableInfo>().columns;
		for (idx_t i = 0; i < columns.LogicalColumnCount(); i++) {
			callback(columns.GetColumnMutable(LogicalIndex(i)).TypeMutable());
		}
		break;
	}
	case CatalogType::TYPE_ENTRY:
		callback(info.Cast<CreateTypeInfo>().type);
		break;
	case CatalogType::VIEW_ENTRY:
		for (auto &type : info.Cast<CreateViewInfo>().types) {
			callback(type);
		}
		break;
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
			for (auto &type : macro->types) {
				callback(type);
			}
			for (auto &type : macro->return_types) {
				callback(type);
			}
		}
		break;
	default:
		break;
	}
}

static optional<LogicalType> NameUserType(const LogicalType &type,
                                          const unordered_map<idx_t, QualifiedName> &user_types) {
	const auto oid = ExtensionTypeInfo::CatalogOid(type);
	if (!oid.IsValid()) {
		return nullopt;
	}
	auto user_type = user_types.find(oid.GetIndex());
	if (user_type == user_types.end()) {
		return nullopt;
	}
	return LogicalType::UNBOUND(make_uniq<TypeExpression>(user_type->second, vector<unique_ptr<ParsedExpression>>()));
}

void PhysicalExport::QualifyUserTypes(CreateInfo &info, const unordered_map<idx_t, QualifiedName> &user_types) {
	if (user_types.empty()) {
		return;
	}
	ForEachType(info, [&](LogicalType &type) {
		type = TypeVisitor::ReplaceOutermost(type, [&](const LogicalType &current) -> optional<LogicalType> {
			if (info.type == CatalogType::TYPE_ENTRY && &current == &type) {
				return nullopt;
			}
			return NameUserType(current, user_types);
		});
	});
}

static string SequenceSetval(const SequenceData &data, int64_t exported_start, const QualifiedName &name) {
	int64_t value;
	bool is_called = true;
	if (data.last_value && data.Successor(*data.last_value) == data.counter) {
		value = *data.last_value;
	} else if (data.counter < data.min_value || data.counter > data.max_value) {
		value = data.increment > 0 ? data.max_value : data.min_value;
	} else if (data.usage_count > 0 || data.counter != exported_start) {
		value = data.counter;
		is_called = false;
	} else {
		return string();
	}
	return "SELECT setval(" +
	       KeywordHelper::WriteQuoted(Binder::SequenceText(name, QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA)) +
	       ", " + to_string(value) + ", " + (is_called ? "true" : "false") + ");\n";
}

static bool CreatedByOwner(const CatalogEntry &owned) {
	return owned.type == CatalogType::JOB_ENTRY;
}

static AlterJobInfo AlterJob(AlterJobType type, const CatalogEntry &job, const Identifier &name) {
	return AlterJobInfo(type, AlterEntryData(NameInDatabase(job, name), OnEntryNotFound::THROW_EXCEPTION));
}

static void WriteJobState(stringstream &ss, const CatalogEntry &owner, const CatalogEntry &job) {
	const IdentifierEquality same_name(owner.ParentCatalog().IsCaseSensitive());
	if (!same_name(job.name, owner.name)) {
		auto rename = AlterJob(AlterJobType::RENAME, job, owner.name);
		rename.new_name = job.name;
		ss << rename.ToString() << '\n';
	}
	auto info = job.GetInfo();
	auto &job_info = info->Cast<CreateJobInfo>();
	auto reschedule = AlterJob(AlterJobType::SET_SCHEDULE, job, job.name);
	reschedule.schedule = job_info.schedule;
	ss << reschedule.ToString() << '\n';
	if (job_info.suspended) {
		ss << AlterJob(AlterJobType::SUSPEND, job, job.name).ToString() << '\n';
	}
}

optional_ptr<const ColumnDefinition> PhysicalExport::OwningColumn(CatalogTransaction transaction,
                                                                  const TableCatalogEntry &table,
                                                                  const CatalogEntry &owned) {
	if (owned.type != CatalogType::SEQUENCE_ENTRY) {
		return nullptr;
	}
	auto &owner = owned.Cast<SequenceCatalogEntry>().owner_column;
	auto sequence = owned.ParentSchema(transaction).GetQualifiedName(owned.name);
	IdentifierEquality equals(table.ParentCatalog().IsCaseSensitive());
	const auto case_mode = transaction.context ? Settings::Get<PreserveIdentifierCaseSetting>(*transaction.context)
	                                           : IdentifierCaseMode::PRESERVE_CASE;
	for (auto &column : table.GetColumns().Logical()) {
		if (owner.IsValid() ? owner.GetIndex() == column.CatalogOid()
		                    : Binder::DefaultNamesSequence(column, sequence, equals, case_mode)) {
			return column;
		}
	}
	return nullptr;
}

static void WriteOwnedBy(stringstream &ss, CatalogTransaction transaction, const TableCatalogEntry &table,
                         const CatalogEntry &owned) {
	if (table.ParentCatalog().Compatibility() != SqlCompatibility::POSTGRES || owned.internal) {
		return;
	}
	auto column = PhysicalExport::OwningColumn(transaction, table, owned);
	if (!column) {
		return;
	}
	ChangeOwnershipInfo ownership(owned.type,
	                              AlterEntryData(NameInDatabase(owned, owned.name), OnEntryNotFound::THROW_EXCEPTION),
	                              Identifier(), Identifier());
	ownership.owner_path = {table.name, column->Name()};
	ss << ownership.ToString() << '\n';
}

static void WriteOwnedEntries(stringstream &ss, Catalog &catalog, CatalogTransaction transaction, CatalogEntry &owner) {
	for (auto &owned : catalog.OwnedEntries(transaction, owner)) {
		if (owned.get().type == CatalogType::JOB_ENTRY) {
			WriteJobState(ss, owner, owned);
		} else if (owner.type == CatalogType::TABLE_ENTRY) {
			WriteOwnedBy(ss, transaction, owner.Cast<TableCatalogEntry>(), owned);
		}
	}
}

static void ShowMainSchema(CreateInfo &info) {
	if (info.type != CatalogType::TABLE_ENTRY) {
		return;
	}
	for (auto &constraint : info.Cast<CreateTableInfo>().constraints) {
		if (constraint->type == ConstraintType::FOREIGN_KEY) {
			constraint->Cast<ForeignKeyConstraint>().referenced_table.ShowMainSchema();
		}
	}
}

static bool IsDefaultSchema(const CatalogEntry &entry) {
	if (entry.type != CatalogType::SCHEMA_ENTRY || !entry.Cast<SchemaCatalogEntry>().GetParentSchemaPath().empty()) {
		return false;
	}
	auto &catalog = entry.ParentCatalog();
	const auto default_schema = catalog.GetDefaultSchema();
	return default_schema && IdentifierEquality(catalog.IsCaseSensitive())(entry.name, *default_schema);
}

static void WriteCatalogEntries(stringstream &ss, Catalog &catalog, CatalogTransaction transaction,
                                catalog_entry_vector_t &entries) {
	const auto user_types = PhysicalExport::GetUserTypes(entries, Identifier());
	for (auto &entry : entries) {
		if (entry.get().internal || IsDefaultSchema(entry)) {
			continue;
		}
		if (CreatedByOwner(entry) && catalog.OwnerOf(transaction, entry)) {
			continue;
		}
		auto create_info = entry.get().GetInfo(transaction);
		PhysicalExport::QualifyUserTypes(*create_info, user_types);
		if (catalog.Compatibility() == SqlCompatibility::POSTGRES) {
			ShowMainSchema(*create_info);
		}
		string setval;
		if (create_info->type == CatalogType::SEQUENCE_ENTRY) {
			auto &sequence = create_info->Cast<CreateSequenceInfo>();
			const SequenceData data(sequence);
			sequence.start_value = MaxValue(data.min_value, MinValue(data.start_value, data.max_value));
			setval = SequenceSetval(data, sequence.start_value, NameInDatabase(entry, entry.get().name));
		}
		try {
			// the catalog is implied by the database the export is imported into - keep only the schema path
			create_info->StripCatalogQualification();
			auto to_string = create_info->ToString();
			ss << to_string;
		} catch (const NotImplementedException &) {
			ss << entry.get().ToSQL();
		}
		ss << '\n';
		ss << setval;
		WriteComments(ss, entry, *create_info);
		WriteOwnedEntries(ss, catalog, transaction, entry);
	}
	ss << '\n';
}

namespace {

struct ExportOrderFrame {
	reference<CatalogEntry> entry;
	catalog_entry_vector_t written_before;
	idx_t next = 0;
};

} // namespace

static void OrderEntries(Catalog &catalog, CatalogTransaction transaction, catalog_entry_vector_t &entries) {
	const catalog_entry_set_t exported(entries.begin(), entries.end());
	catalog_entry_set_t visited;
	catalog_entry_vector_t order;
	order.reserve(entries.size());
	vector<ExportOrderFrame> stack;
	auto visit = [&](CatalogEntry &entry) {
		if (!exported.count(entry) || !visited.insert(entry).second) {
			return;
		}
		ExportOrderFrame frame {entry, {}};
		if (CreatedByOwner(entry)) {
			if (auto owner = catalog.OwnerOf(transaction, entry)) {
				frame.written_before.push_back(*owner);
			}
		}
		catalog.ScanSubjects(transaction, entry,
		                     [&](CatalogEntry &subject) { frame.written_before.push_back(subject); });
		stack.push_back(std::move(frame));
	};
	for (auto &entry : entries) {
		visit(entry);
		while (!stack.empty()) {
			auto &frame = stack.back();
			if (frame.next < frame.written_before.size()) {
				visit(frame.written_before[frame.next++]);
				continue;
			}
			order.push_back(frame.entry);
			stack.pop_back();
		}
	}
	entries = std::move(order);
}

static void WriteStringStreamToFile(FileSystem &fs, stringstream &ss, const string &path) {
	auto ss_string = ss.str();
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW |
	                                    FileLockType::WRITE_LOCK);
	fs.Write(*handle, (void *)ss_string.c_str(), NumericCast<int64_t>(ss_string.size()));
	// Close explicitly: destroying the handle does not finalize a remote (e.g. S3 multipart) upload
	handle->Close();
	handle.reset();
}

static void WriteCopyStatement(FileSystem &fs, stringstream &ss, CopyInfo &info, ExportedTableData &exported_table,
                               TableCatalogEntry &table) {
	ss << "COPY ";

	//! NOTE: The catalog is explicitly not set here
	ss << NameInDatabase(table, table.name).ToString(QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA);
	vector<string> columns;
	bool has_generated = false;
	for (auto &column : table.GetColumns().Physical()) {
		if (column.Generated()) {
			has_generated = true;
		} else {
			columns.push_back(KeywordHelper::WriteOptionallyQuoted(column.Name().GetIdentifierName()));
		}
	}
	if (has_generated) {
		ss << " (" << StringUtil::Join(columns, ", ") << ")";
	}
	auto file_path = StringUtil::Replace(exported_table.file_path, "\\", "/");
	ss << StringUtil::Format(" FROM %s (", SQLString(file_path));
	// write the copy options
	ss << "FORMAT '" << info.format << "'";
	if (info.format == "csv") {
		info.options.erase("force_not_null");
		for (auto &not_null_column : exported_table.not_null_columns) {
			info.options["force_not_null"].push_back(not_null_column);
		}
		// empty strings are written as quoted empty values, which must not be read back as NULL
		if (info.options.find("allow_quoted_nulls") == info.options.end()) {
			ss << ", allow_quoted_nulls false";
		}
	}
	for (auto &copy_option : info.options) {
		if (copy_option.second.empty()) {
			// empty options are interpreted as TRUE
			copy_option.second.push_back(true);
		}
		ss << ", " << copy_option.first << " ";
		if (copy_option.second.size() == 1) {
			ss << copy_option.second[0].ToSQLString();
		} else {
			// For Lists
			ss << "(";
			for (idx_t i = 0; i < copy_option.second.size(); i++) {
				ss << copy_option.second[i].ToSQLString();
				if (i != copy_option.second.size() - 1) {
					ss << ", ";
				}
			}
			ss << ")";
		}
	}
	ss << ");" << '\n';
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
class ExportSourceState : public GlobalSourceState {
public:
	ExportSourceState() : finished(false) {
	}

	bool finished;
};

unique_ptr<GlobalSourceState> PhysicalExport::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<ExportSourceState>();
}

void PhysicalExport::ExtractEntries(ClientContext &context, vector<reference<SchemaCatalogEntry>> &schema_list,
                                    ExportEntries &result) {
	for (auto &schema_p : schema_list) {
		auto &schema = schema_p.get();
		auto &catalog = schema.ParentCatalog();
		if (catalog.IsSystemCatalog() || catalog.IsTemporaryCatalog()) {
			continue;
		}
		if (!schema.internal) {
			result.schemas.push_back(schema);
		}
		schema.Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			if (entry.type != CatalogType::TABLE_ENTRY) {
				result.views.push_back(entry);
			}
			if (entry.type == CatalogType::TABLE_ENTRY) {
				result.tables.push_back(entry);
			}
		});
		schema.Scan(context, CatalogType::SEQUENCE_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			result.sequences.push_back(entry);
		});
		schema.Scan(context, CatalogType::TYPE_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			result.custom_types.push_back(entry);
		});
		schema.Scan(context, CatalogType::INDEX_ENTRY, [&](CatalogEntry &entry) {
			if (entry.internal) {
				return;
			}
			result.indexes.push_back(entry);
		});
		schema.Scan(context, CatalogType::MACRO_ENTRY, [&](CatalogEntry &entry) {
			if (!entry.internal && entry.type == CatalogType::MACRO_ENTRY) {
				result.macros.push_back(entry);
			}
		});
		schema.Scan(context, CatalogType::TABLE_MACRO_ENTRY, [&](CatalogEntry &entry) {
			if (!entry.internal && entry.type == CatalogType::TABLE_MACRO_ENTRY) {
				result.macros.push_back(entry);
			}
		});
		if (catalog.IsDuckCatalog()) {
			continue;
		}
		schema.Scan(context, CatalogType::TOKENIZER_ENTRY, [&](CatalogEntry &entry) {
			if (!entry.internal) {
				result.tokenizers.push_back(entry);
			}
		});
		schema.Scan(context, CatalogType::JOB_ENTRY, [&](CatalogEntry &entry) {
			if (!entry.internal) {
				result.jobs.push_back(entry);
			}
		});
	}
}

static void AddEntries(catalog_entry_vector_t &all_entries, catalog_entry_vector_t &to_add) {
	for (auto &entry : to_add) {
		all_entries.push_back(entry);
	}
	to_add.clear();
}

catalog_entry_vector_t PhysicalExport::GetNaiveExportOrder(ClientContext &context, Catalog &catalog) {
	// gather all catalog types to export
	ExportEntries entries;
	auto schema_list = catalog.GetSchemas(context);
	PhysicalExport::ExtractEntries(context, schema_list, entries);

	// order macros and views by their creation, so that the ones they use come first
	catalog_entry_vector_t macros_and_views;
	macros_and_views.reserve(entries.macros.size() + entries.views.size());
	AddEntries(macros_and_views, entries.macros);
	AddEntries(macros_and_views, entries.views);
	sort(macros_and_views.begin(), macros_and_views.end(),
	     [](const reference<CatalogEntry> &lhs, const reference<CatalogEntry> &rhs) {
		     return lhs.get().oid < rhs.get().oid;
	     });

	catalog_entry_vector_t catalog_entries;
	idx_t size = 0;
	size += entries.schemas.size();
	size += entries.custom_types.size();
	size += entries.sequences.size();
	size += entries.tables.size();
	size += macros_and_views.size();
	size += entries.indexes.size();
	size += entries.tokenizers.size();
	size += entries.jobs.size();
	catalog_entries.reserve(size);
	AddEntries(catalog_entries, entries.schemas);
	AddEntries(catalog_entries, entries.sequences);
	AddEntries(catalog_entries, entries.custom_types);
	AddEntries(catalog_entries, entries.tokenizers);
	AddEntries(catalog_entries, entries.tables);
	AddEntries(catalog_entries, macros_and_views);
	AddEntries(catalog_entries, entries.indexes);
	AddEntries(catalog_entries, entries.jobs);
	return catalog_entries;
}

catalog_entry_vector_t PhysicalExport::GetExportOrder(ClientContext &context, Catalog &catalog) {
	auto entries = GetNaiveExportOrder(context, catalog);
	OrderEntries(catalog, catalog.GetCatalogTransaction(context), entries);
	return entries;
}

void PhysicalExport::VerifyNoForeignKeyCycle(Catalog &catalog, CatalogTransaction transaction,
                                             const catalog_entry_vector_t &ordered) {
	catalog_entry_set_t created;
	for (auto &entry : ordered) {
		if (entry.get().type != CatalogType::TABLE_ENTRY) {
			continue;
		}
		created.insert(entry);
		catalog.ScanSubjects(transaction, entry, [&](CatalogEntry &subject) {
			if (subject.type == CatalogType::TABLE_ENTRY && !created.count(subject)) {
				throw BinderException("The foreign keys of table %s and table %s form a cycle, which is currently not "
				                      "supported for exporting and copying a database",
				                      entry.get().name, subject.name);
			}
		});
	}
}

SourceResultType PhysicalExport::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                 OperatorSourceInput &input) const {
	auto &state = input.global_state.Cast<ExportSourceState>();
	if (state.finished) {
		return SourceResultType::FINISHED;
	}

	auto &ccontext = context.client;
	auto &fs = FileSystem::GetFileSystem(ccontext);

	auto &catalog = Catalog::GetCatalog(ccontext, info->GetQualifiedName().Catalog());

	auto catalog_entries = GetExportOrder(ccontext, catalog);

	// write the schema.sql file
	stringstream ss;
	WriteCatalogEntries(ss, catalog, catalog.GetCatalogTransaction(ccontext), catalog_entries);
	WriteStringStreamToFile(fs, ss, fs.JoinPath(info->file_path, "schema.sql"));

	// write the load.sql file
	// for every table, we write COPY INTO statement with the specified options
	stringstream load_ss;
	for (idx_t i = 0; i < exported_tables->data.size(); i++) {
		auto exported_table_info = exported_tables->data[i].table_data;
		WriteCopyStatement(fs, load_ss, *info, exported_table_info, exported_tables->data[i].entry);
	}
	WriteStringStreamToFile(fs, load_ss, fs.JoinPath(info->file_path, "load.sql"));
	state.finished = true;

	return SourceResultType::FINISHED;
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
SinkResultType PhysicalExport::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	// nop
	return SinkResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// Pipeline Construction
//===--------------------------------------------------------------------===//
void PhysicalExport::BuildPipelines(Pipeline &current, MetaPipeline &meta_pipeline) {
	// EXPORT has an optional child
	// we only need to schedule child pipelines if there is a child
	auto &state = meta_pipeline.GetState();
	state.SetPipelineSource(current, *this);
	if (children.empty()) {
		return;
	}
	PhysicalOperator::BuildPipelines(current, meta_pipeline);
}

vector<const_reference<PhysicalOperator>> PhysicalExport::GetSources() const {
	return {*this};
}

} // namespace duckdb
