#include "duckdb/planner/statement_preprocessor.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/permissions.hpp"
#include "duckdb/catalog/catalog_entry/pragma_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/execution/operator/persistent/physical_export.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/alter_sequence_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_sequence_info.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/copy_database_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/parsed_data/bound_pragma_info.hpp"
#include "duckdb/function/function.hpp"

#include "duckdb/main/client_context.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/function/function_binder.hpp"

namespace duckdb {

static Parser RenderedSQLParser(ClientContext &context) {
	auto options = ParserOptions::Builtin();
	options.grammar = CompiledGrammar::Get(context);
	options.context = context.GetContext();
	return Parser(options);
}

StatementPreprocessor::StatementPreprocessor(ClientContext &context) : context(context) {
}

bool StatementPreprocessor::CanExpand(const SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::MULTI_STATEMENT:
	case StatementType::PRAGMA_STATEMENT:
	case StatementType::COPY_DATABASE_STATEMENT:
		return true;
	default:
		return false;
	}
}

static unique_ptr<TableRef> TruncateTargetRef(ClientContext &context, TableCatalogEntry &table) {
	auto ref = make_uniq<BaseTableRef>();
	auto &catalog = table.ParentCatalog();
	ref->SetQualifiedName(QualifiedName::FromCatalogSchema(
	    catalog.GetName(), table.ParentSchemaPath(catalog.GetCatalogTransaction(context)), table.name));
	return std::move(ref);
}

void StatementPreprocessor::ExpandTruncate(MultiStatement &multi_statement) const {
	bool cascade = false;
	bool restart_identity = false;
	for (auto &statement : multi_statement.statements) {
		if (statement->type != StatementType::DELETE_STATEMENT) {
			return;
		}
		auto &node = *statement->Cast<DeleteStatement>().node;
		if (!node.is_truncate) {
			return;
		}
		cascade = cascade || node.truncate_cascade;
		restart_identity = restart_identity || node.truncate_restart_identity;
	}
	if (!cascade && !restart_identity) {
		return;
	}
	vector<reference<TableCatalogEntry>> group;
	auto add = [&](TableCatalogEntry &table) {
		for (auto &member : group) {
			if (member.get().oid == table.oid) {
				return;
			}
		}
		group.push_back(table);
	};
	CatalogEntryRetriever retriever(context);
	for (auto &statement : multi_statement.statements) {
		auto &node = *statement->Cast<DeleteStatement>().node;
		add(retriever.GetEntry<TableCatalogEntry>(
		    AclMode::NoRights, Binder::BindTableName(retriever, node.table->Cast<BaseTableRef>().GetQualifiedName())));
	}
	const auto named = group.size();
	for (idx_t i = 0; cascade && i < group.size(); i++) {
		for (auto &referencing : group[i].get().ReferencingTables(context)) {
			if (!retriever.Shows(referencing.get())) {
				throw PermissionException("permission denied for another table that references \"%s\"",
				                          group[i].get().name.GetIdentifierName());
			}
			add(referencing.get());
		}
	}
	auto &first = multi_statement.statements[0]->Cast<DeleteStatement>();
	const auto query = first.query;
	for (idx_t i = named; i < group.size(); i++) {
		auto statement = make_uniq<DeleteStatement>();
		statement->node = unique_ptr_cast<QueryNode, DeleteQueryNode>(first.node->Copy());
		statement->node->table = TruncateTargetRef(context, group[i].get());
		statement->query = query;
		multi_statement.statements.push_back(std::move(statement));
	}
	for (auto &statement : multi_statement.statements) {
		auto &node = *statement->Cast<DeleteStatement>().node;
		node.truncate_group.clear();
		for (auto &member : group) {
			node.truncate_group.push_back(TruncateTargetRef(context, member.get()));
		}
	}
	if (!restart_identity) {
		return;
	}
	vector<unique_ptr<SQLStatement>> restarts;
	for (auto &member : group) {
		for (auto &sequence : Binder::TruncateIdentitySequences(context, member.get())) {
			auto statement = make_uniq<AlterStatement>();
			statement->info = make_uniq<RestartSequenceInfo>(
			    AlterEntryData(std::move(sequence), OnEntryNotFound::THROW_EXCEPTION), optional<int64_t>());
			statement->query = query;
			restarts.push_back(std::move(statement));
		}
	}
	multi_statement.statements.insert(multi_statement.statements.begin(), std::make_move_iterator(restarts.begin()),
	                                  std::make_move_iterator(restarts.end()));
}

static unique_ptr<ParsedExpression> NextvalOf(const Identifier &sequence) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(ConstantExpression::String(Binder::SequenceText(QualifiedName(sequence))));
	return make_uniq<FunctionExpression>(Identifier("nextval"), std::move(arguments));
}

void StatementPreprocessor::ResolveAddColumn(MultiStatement &multi_statement) const {
	auto &statements = multi_statement.statements;
	if (statements.size() < 2 || statements[0]->type != StatementType::ALTER_STATEMENT) {
		return;
	}
	auto &alter = *statements[0]->Cast<AlterStatement>().info;
	if (alter.type != AlterType::ALTER_TABLE ||
	    alter.Cast<AlterTableInfo>().alter_table_type != AlterTableType::ADD_COLUMN) {
		return;
	}
	auto &add_column = alter.Cast<AddColumnInfo>();
	CatalogEntryRetriever retriever(context);
	EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, Binder::BindTableName(retriever, add_column.GetQualifiedName()));
	auto entry = retriever.GetEntry(AclMode::NoRights, lookup, OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		if (add_column.if_not_found == OnEntryNotFound::RETURN_NULL) {
			statements.resize(1);
		}
		return;
	}
	if (entry->type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto &table = entry->Cast<TableCatalogEntry>();
	auto &column = add_column.new_column.Name();
	if (add_column.if_column_not_exists) {
		if (table.ColumnExists(column)) {
			statements.resize(1);
			return;
		}
		add_column.if_column_not_exists = false;
		statements[0]->query = statements[0]->ToString();
	}
	for (auto &statement : statements) {
		if (statement->type != StatementType::CREATE_STATEMENT) {
			continue;
		}
		auto &info = *statement->Cast<CreateStatement>().info;
		if (info.type != CatalogType::SEQUENCE_ENTRY || !info.Cast<CreateSequenceInfo>().serial) {
			continue;
		}
		auto &sequence = info.Cast<CreateSequenceInfo>();
		auto transaction = table.ParentCatalog().GetCatalogTransaction(context);
		auto name = Binder::FreeSequenceName(transaction, table.ParentSchema(transaction), table.name, column);
		sequence.SetQualifiedName(table.GetQualifiedName(name));
		sequence.temporary = table.temporary;
		sequence.owned_by = table.GetQualifiedName(table.name).Path();
		sequence.owned_by.push_back(column);
		statement->query = statement->ToString();
		for (auto &step : statements) {
			if (step->type == StatementType::UPDATE_STATEMENT) {
				step->Cast<UpdateStatement>().node->set_info->expressions[0] = NextvalOf(name);
				step->query = step->ToString() + ";";
			} else if (step->type == StatementType::ALTER_STATEMENT) {
				auto &step_info = *step->Cast<AlterStatement>().info;
				if (step_info.type == AlterType::ALTER_TABLE &&
				    step_info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::SET_DEFAULT) {
					step_info.Cast<SetDefaultInfo>().expression = NextvalOf(name);
					step->query = step->ToString();
				}
			}
		}
	}
}

void StatementPreprocessor::ExpandCopyDatabase(vector<unique_ptr<SQLStatement>> &statements) const {
	vector<unique_ptr<SQLStatement>> expanded;
	for (auto &statement : statements) {
		expanded.push_back(std::move(statement));
		if (expanded.back()->type != StatementType::COPY_DATABASE_STATEMENT) {
			continue;
		}
		auto &copy = expanded.back()->Cast<CopyDatabaseStatement>();
		if (copy.copy_type != CopyDatabaseType::COPY_SCHEMA || copy.expanded ||
		    !Check<StatementRule::CopyDatabase>(duckdb::Role(context))) {
			continue;
		}
		copy.expanded = true;
		auto &source = Catalog::GetCatalog(context, copy.from_database);
		auto &target_catalog = Catalog::GetCatalog(context, copy.to_database);
		auto &target = target_catalog.GetName();
		const bool columns_own = target_catalog.Compatibility() == SqlCompatibility::POSTGRES;
		auto transaction = source.GetCatalogTransaction(context);
		for (auto &entry : PhysicalExport::GetNaiveExportOrder(context, source)) {
			if (entry.get().type == CatalogType::SEQUENCE_ENTRY) {
				auto owner = columns_own ? source.OwnerOf(transaction, entry) : nullptr;
				if (!owner || owner->type != CatalogType::TABLE_ENTRY) {
					continue;
				}
				auto &table = owner->Cast<TableCatalogEntry>();
				auto column = PhysicalExport::OwningColumn(transaction, table, entry);
				if (!column) {
					continue;
				}
				auto ownership = make_uniq<ChangeOwnershipInfo>(
				    CatalogType::SEQUENCE_ENTRY,
				    AlterEntryData(
				        QualifiedName::FromCatalogSchema(target, entry.get().ParentSchemaPath(), entry.get().name),
				        OnEntryNotFound::THROW_EXCEPTION),
				    Identifier(), Identifier());
				ownership->owner_path = {table.name, column->Name()};
				auto alter = make_uniq<AlterStatement>();
				alter->info = std::move(ownership);
				alter->query = alter->ToString();
				expanded.push_back(std::move(alter));
				continue;
			}
			if (entry.get().type != CatalogType::INDEX_ENTRY) {
				continue;
			}
			auto info = entry.get().GetInfo(transaction);
			info->SetQualifiedName(info->GetQualifiedName().WithCatalog(target));
			auto parser = RenderedSQLParser(context);
			parser.ParseQuery(info->ToString());
			for (auto &index : parser.statements) {
				auto &index_info = *index->Cast<CreateStatement>().info;
				index_info.comment = info->comment;
				index_info.tags = info->tags;
				expanded.push_back(std::move(index));
			}
		}
	}
	statements = std::move(expanded);
}

vector<unique_ptr<SQLStatement>> StatementPreprocessor::TryReparsePragma(unique_ptr<SQLStatement> statement) const {
	// Try reparsing
	const auto info = statement->Cast<PragmaStatement>().info->Copy();
	QueryErrorContext error_context(statement->stmt_location);
	const auto binder = Binder::CreateBinder(context);
	const auto bound_info = binder->BindPragma(*info, error_context);
	if (bound_info->function.query) {
		// Needs reparsing
		FunctionParameters parameters {bound_info->parameters, bound_info->named_parameters, &bound_info->function};
		const auto query_to_reparse = bound_info->function.query(context, parameters);
		auto parser = RenderedSQLParser(context);
		parser.ParseQuery(query_to_reparse);
		return std::move(parser.statements);
	}
	vector<unique_ptr<SQLStatement>> res;
	res.push_back(std::move(statement));
	return res;
}

PreprocessedStatement StatementPreprocessor::ExpandStatement(unique_ptr<SQLStatement> statement) const {
	PreprocessedStatement result;
	switch (statement->type) {
	case StatementType::MULTI_STATEMENT: {
		auto &multi_statement = statement->Cast<MultiStatement>();
		ExpandTruncate(multi_statement);
		ResolveAddColumn(multi_statement);
		result.statements = std::move(multi_statement.statements);
		break;
	}
	case StatementType::PRAGMA_STATEMENT:
		result.discards_rows = statement->Cast<PragmaStatement>().info->name == "import_database";
		result.statements = TryReparsePragma(std::move(statement));
		ExpandCopyDatabase(result.statements);
		break;
	case StatementType::COPY_DATABASE_STATEMENT:
		result.statements.push_back(std::move(statement));
		ExpandCopyDatabase(result.statements);
		break;
	default:
		result.statements.push_back(std::move(statement));
		return result;
	}
	if (result.statements.size() > 1) {
		for (auto &expanded : result.statements) {
			// The statements run as one query in one transaction, which a transaction statement would end or take over
			if (expanded->type == StatementType::TRANSACTION_STATEMENT) {
				throw InvalidInputException(
				    "A statement that expands into several cannot contain a transaction statement: %s",
				    expanded->query);
			}
		}
	}
	return result;
}

PreprocessedStatement StatementPreprocessor::PreprocessStatement(ClientContextLock &lock,
                                                                 unique_ptr<SQLStatement> statement) {
	if (!CanExpand(*statement)) {
		return ExpandStatement(std::move(statement));
	}
	// Only a statement that can expand touches the catalog and needs a transaction
	PreprocessedStatement result;
	context.RunFunctionInTransactionInternal(lock, [&] { result = ExpandStatement(std::move(statement)); });
	return result;
}

} // namespace duckdb
