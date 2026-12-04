#include "duckdb/main/connection.hpp"

#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/statement_identity.hpp"
#include "duckdb/main/statement_iterator.hpp"
#include "duckdb/parser/parsed_data/transaction_info.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

static shared_ptr<ClientContext> CreateClientContext(DatabaseInstance &database, optional_ptr<ClientContext> caller) {
	if (auto create_client_context = DBConfig::GetConfig(database).create_client_context) {
		return create_client_context(database, caller);
	}
	auto context = make_shared_ptr<ClientContext>(database.shared_from_this());
	if (caller) {
		context->security.session_role = caller->security.session_role;
		StatementIdentity::ActAs(*context, caller->security.current_role_id);
	}
	return context;
}

static shared_ptr<ClientContext> CreateInnerContext(ClientContext &caller) {
	auto context = CreateClientContext(*caller.db, caller);
	context->base_context = caller.base_context ? caller.base_context : caller.shared_from_this();
	context->internal_depth = caller.internal_depth + 1;
	StatementIdentity::ActAs(*context, StatementIdentity::ActingRole(caller));
	return context;
}

Connection::Connection(DatabaseInstance &database) : Connection(CreateClientContext(database, nullptr)) {
}

Connection::Connection(shared_ptr<ClientContext> context_p) : Connection(std::move(context_p), ConnectionType::USER) {
}

Connection::Connection(shared_ptr<ClientContext> context_p, ConnectionType connection_type)
    : context(std::move(context_p)) {
	context->connection_type = connection_type;
	auto &connection_manager = ConnectionManager::Get(*context->db);
	connection_manager.AssignConnectionId(*this);
	connection_manager.AddConnection(*context);
}

Connection::Connection(DuckDB &database) : Connection(*database.instance) {
}

Connection Connection::CreateInternal(DatabaseInstance &database) {
	return Connection(CreateClientContext(database, nullptr), ConnectionType::INTERNAL);
}

Connection Connection::CreateInternal(ClientContext &caller) {
	return Connection(CreateInnerContext(caller), ConnectionType::INTERNAL);
}

Connection Connection::CreateInTransaction(ClientContext &context) {
	Connection con(CreateInnerContext(context));
	auto &new_context = *con.context;
	new_context.transaction.InheritTransaction(context);
	// names resolve as they do for the context: through the same search path
	StatementIdentity(context).Assume(new_context);
	return con;
}

Connection::Connection(Connection &&other) noexcept {
	std::swap(context, other.context);
	std::swap(connection_id, other.connection_id);
}

Connection &Connection::operator=(Connection &&other) noexcept {
	std::swap(context, other.context);
	std::swap(connection_id, other.connection_id);
	return *this;
}

Connection::~Connection() {
	if (!context) {
		return;
	}
	ConnectionManager::Get(*context->db).RemoveConnection(*context);
	// outstanding results can keep the context alive, but the connection stops participating in a shared transaction
	context->LeaveSharedTransaction();
}

string Connection::GetProfilingInformation(const ProfilerPrintFormat &format) {
	return QueryProfiler::Get(*context).ToString(format);
}

void Connection::Interrupt() {
	context->Interrupt();
}

double Connection::GetQueryProgress() {
	return context->GetQueryProgress().GetPercentage();
}

void Connection::EnableProfiling() {
	context->EnableProfiling();
}

void Connection::DisableProfiling() {
	context->DisableProfiling();
}

void Connection::EnableQueryVerification() {
}

void Connection::DisableQueryVerification() {
}

void Connection::ForceParallelism() {
	ClientConfig::GetConfig(*context).verify_parallelism = true;
}

unique_ptr<QueryResult> Connection::Query(std::string_view query) {
	return context->Query(query, QueryParameters());
}

unique_ptr<QueryResult> Connection::Query(unique_ptr<SQLStatement> statement, shared_ptr<ResultFormat> format) {
	return context->Query(std::move(statement), std::move(format));
}

unique_ptr<QueryResult> Connection::Query(std::string_view query, shared_ptr<ResultFormat> format) {
	return context->Query(query, std::move(format));
}

unique_ptr<QueryResult> Connection::Submit(std::string_view query, const QueryParameters &query_parameters) {
	return context->Submit(query, query_parameters);
}

unique_ptr<QueryResult> Connection::Submit(unique_ptr<SQLStatement> statement,
                                           const QueryParameters &query_parameters) {
	return context->Submit(std::move(statement), query_parameters);
}

unique_ptr<QueryResult> Connection::Submit(std::string_view query, shared_ptr<ResultFormat> format) {
	return context->Submit(query, std::move(format));
}

unique_ptr<QueryResult> Connection::Submit(unique_ptr<SQLStatement> statement, shared_ptr<ResultFormat> format) {
	return context->Submit(std::move(statement), std::move(format));
}

unique_ptr<QueryResult> Connection::Submit(std::string_view query, identifier_map_t<BoundParameterData> &named_values,
                                           const QueryParameters &query_parameters) {
	return context->Submit(query, named_values, query_parameters);
}

unique_ptr<QueryResult> Connection::Submit(unique_ptr<SQLStatement> statement,
                                           identifier_map_t<BoundParameterData> &named_values,
                                           const QueryParameters &query_parameters) {
	return context->Submit(std::move(statement), named_values, query_parameters);
}

static identifier_map_t<BoundParameterData> ConvertParamListToMap(vector<Value> &param_list) {
	identifier_map_t<BoundParameterData> named_values;
	for (idx_t i = 0; i < param_list.size(); i++) {
		auto &val = param_list[i];
		named_values[Identifier(std::to_string(i + 1))] = BoundParameterData(val);
	}
	return named_values;
}

unique_ptr<QueryResult> Connection::Submit(std::string_view query, vector<Value> &values,
                                           const QueryParameters &query_parameters) {
	auto named_params = ConvertParamListToMap(values);
	return context->Submit(query, named_params, query_parameters);
}

unique_ptr<QueryResult> Connection::Submit(unique_ptr<SQLStatement> statement, vector<Value> &values,
                                           const QueryParameters &query_parameters) {
	auto named_params = ConvertParamListToMap(values);
	return context->Submit(std::move(statement), named_params, query_parameters);
}

unique_ptr<PreparedStatement>
Connection::Prepare(std::string_view query,
                    optional_ptr<const case_insensitive_map_t<LogicalType>> parameter_type_hints) {
	return context->Prepare(query, parameter_type_hints);
}

unique_ptr<PreparedStatement>
Connection::Prepare(unique_ptr<SQLStatement> statement,
                    optional_ptr<const case_insensitive_map_t<LogicalType>> parameter_type_hints,
                    optional_ptr<const Identifier> name) {
	return context->Prepare(std::move(statement), parameter_type_hints, name);
}

unique_ptr<QueryResult> Connection::QueryParamsRecursive(std::string_view query, vector<Value> &values) {
	auto named_params = ConvertParamListToMap(values);
	QueryParameters parameters;
	parameters.statement_args = named_params;
	return context->Query(query, parameters);
}

unique_ptr<TableDescription> Connection::TableInfo(const Identifier &database_name, const Identifier &schema_name,
                                                   const Identifier &table_name) {
	return context->TableInfo(database_name, schema_name, table_name);
}

unique_ptr<TableDescription> Connection::TableInfo(const Identifier &schema_name, const Identifier &table_name) {
	return TableInfo(Identifier::InvalidCatalog(), schema_name, table_name);
}

unique_ptr<TableDescription> Connection::TableInfo(const Identifier &table_name) {
	return TableInfo(Identifier::InvalidCatalog(), Identifier::DefaultSchema(), table_name);
}

vector<unique_ptr<SQLStatement>> Connection::ExtractStatements(std::string_view query, bool apply_invalidation_policy) {
	auto &client_context = *context;
	vector<unique_ptr<SQLStatement>> result;
	try {
		auto iterator = client_context.IterateStatements(query, apply_invalidation_policy);
		while (iterator.Peek()) {
			result.push_back(iterator.GetStatement());
		}
	} catch (std::exception &ex) {
		ErrorData error(ex, nullptr);
		client_context.ProcessError(error, query);
		error.Throw();
	}
	return result;
}

void Connection::Append(TableDescription &description, ColumnDataCollection &collection) {
	context->Append(description, collection);
}

unordered_set<string> Connection::GetTableNames(std::string_view query, const bool qualified) {
	return context->GetTableNames(query, qualified);
}

void Connection::BeginTransaction() {
	TransactionInfo info(TransactionType::BEGIN_TRANSACTION);
	context->RunTransactionStatement(info);
}

void Connection::Commit() {
	TransactionInfo info(TransactionType::COMMIT);
	context->RunTransactionStatement(info);
}

void Connection::Rollback() {
	TransactionInfo info(TransactionType::ROLLBACK);
	context->RunTransactionStatement(info);
}

void Connection::SetAutoCommit(bool auto_commit) {
	context->transaction.SetAutoCommit(auto_commit);
}

bool Connection::IsAutoCommit() {
	return context->transaction.IsAutoCommit();
}
bool Connection::HasActiveTransaction() {
	return context->transaction.HasActiveTransaction();
}

} // namespace duckdb
