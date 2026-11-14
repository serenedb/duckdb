#include "duckdb/execution/operator/persistent/physical_update.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/row_id_deduplicator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/delete_state.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/storage/table/update_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

namespace duckdb {

PhysicalUpdate::PhysicalUpdate(PhysicalPlan &physical_plan, vector<LogicalType> types, DuckTableEntry &tableref,
                               DataTable &table, vector<PhysicalIndex> columns,
                               vector<unique_ptr<Expression>> expressions,
                               vector<unique_ptr<Expression>> bound_defaults,
                               vector<unique_ptr<BoundConstraint>> bound_constraints, idx_t estimated_cardinality,
                               bool return_chunk, bool capture_old_rows, vector<idx_t> old_row_columns,
                               RowIdHandling row_id_handling)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::UPDATE, std::move(types), estimated_cardinality),
      tableref(tableref), table(table), columns(std::move(columns)), expressions(std::move(expressions)),
      bound_defaults(std::move(bound_defaults)), bound_constraints(std::move(bound_constraints)),
      return_chunk(return_chunk), capture_old_rows(capture_old_rows), old_row_columns(std::move(old_row_columns)),
      row_id_handling(row_id_handling) {
}

void PhysicalUpdate::InitializeWrites(bool update_is_del_and_insert_p, idx_t update_column_count_p,
                                      const vector<idx_t> &old_value_positions_p,
                                      const vector<idx_t> &old_value_inputs_p, bool in_place_unchanged_rows_p) {
	D_ASSERT(update_column_count_p <= columns.size());
	D_ASSERT(old_value_positions_p.size() == old_value_inputs_p.size());
	update_is_del_and_insert = update_is_del_and_insert_p;
	update_column_count = update_column_count_p;
	old_value_positions = old_value_positions_p;
	old_value_inputs = old_value_inputs_p;
	in_place_unchanged_rows = in_place_unchanged_rows_p;
	for (idx_t i = 0; i < old_value_positions.size(); i++) {
		if (old_value_inputs[i] == DConstants::INVALID_INDEX) {
			fetched_old_value_columns.emplace_back(columns[old_value_positions[i]].index);
		}
	}
	if (update_is_del_and_insert && !in_place_unchanged_rows) {
		return;
	}
	for (idx_t i = 0, next = 0; i < update_column_count; i++) {
		if (next < old_value_positions.size() && old_value_positions[next] == i) {
			next++;
			continue;
		}
		in_place_positions.push_back(i);
		in_place_columns.push_back(columns[i]);
	}
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
class UpdateGlobalState : public GlobalSinkState {
public:
	UpdateGlobalState(ClientContext &context, const PhysicalUpdate &op)
	    : updated_count(0), return_collection(context, op.GetTypes()) {
		if (op.update_is_del_and_insert) {
			has_delete_indexes = op.table.HasDeleteIndexes(context);
			if (op.row_id_handling != RowIdHandling::ASSUME_UNIQUE) {
				updated_rows = make_uniq<RowIdDeduplicator>(context, vector<LogicalType> {LogicalType::ROW_TYPE});
			}
		}
		if (op.in_place_positions.empty()) {
			return;
		}
		// in-place updates are staged (followed by their row ids) and applied sorted by row id
		for (auto position : op.in_place_positions) {
			staged_types.push_back(op.expressions[position]->GetReturnType());
		}
		staged_types.push_back(LogicalType::ROW_TYPE);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundReferenceExpression>(LogicalType::ROW_TYPE, staged_types.size() - 1));
		vector<idx_t> projection_map;
		for (idx_t i = 0; i < staged_types.size(); i++) {
			projection_map.push_back(i);
		}
		staged_sort = make_uniq<Sort>(context, orders, staged_types, std::move(projection_map));
		// every thread stages at most an equal share of a fraction of the memory limit
		auto max_memory = BufferManager::GetBufferManager(context).GetMaxMemory();
		auto threads = MaxValue<idx_t>(TaskScheduler::QueryThreads(context), 1);
		staged_memory_budget = MinValue(max_memory / PhysicalUpdate::STAGED_UPDATE_MEMORY_FRACTION / threads,
		                                PhysicalUpdate::STAGED_UPDATE_MAX_MEMORY);
		staged_memory_budget = MaxValue(staged_memory_budget, PhysicalUpdate::STAGED_UPDATE_MIN_MEMORY);
	}

	mutex lock;
	atomic<idx_t> updated_count;
	unique_ptr<RowIdDeduplicator> updated_rows;
	ColumnDataCollection return_collection;
	bool has_delete_indexes = false;
	//! The types of the staged in-place updates: the updated columns followed by the row ids
	vector<LogicalType> staged_types;
	//! Sorts the staged in-place updates of each thread by row id
	unique_ptr<Sort> staged_sort;
	//! The memory a thread stages before it applies its staged updates
	idx_t staged_memory_budget = 0;
};

class UpdateLocalState : public LocalSinkState {
public:
	UpdateLocalState(ClientContext &context, const PhysicalUpdate &op) : bound_constraints(op.bound_constraints) {
		// Only DEFAULT columns are computed into the update chunk, all other columns reference the input.
		auto &allocator = Allocator::Get(context);
		vector<LogicalType> update_types;
		vector<bool> initialize;
		update_types.reserve(op.expressions.size());
		initialize.reserve(op.expressions.size());
		bool has_default = false;
		for (auto &expr : op.expressions) {
			const bool is_default = expr->GetExpressionType() == ExpressionType::VALUE_DEFAULT;
			update_types.push_back(expr->GetReturnType());
			initialize.push_back(is_default);
			has_default = has_default || is_default;
		}
		update_chunk.Initialize(allocator, update_types, initialize);
		if (has_default) {
			default_executor = make_uniq<ExpressionExecutor>(context, op.bound_defaults);
		}

		// The mock and delete chunks only reference other vectors.
		auto table_types = op.table.GetTypes();
		mock_chunk.InitializeEmpty(table_types);
		if (op.update_is_del_and_insert) {
			delete_chunk.InitializeEmpty(table_types);
		}

		// When capturing OLD rows, the return chunk holds the NEW image followed by the OLD image.
		if (op.capture_old_rows) {
			vector<LogicalType> combined_types(table_types);
			combined_types.insert(combined_types.end(), table_types.begin(), table_types.end());
			combined_chunk.InitializeEmpty(combined_types);
		}

		if (!op.in_place_positions.empty()) {
			vector<LogicalType> in_place_types;
			for (auto position : op.in_place_positions) {
				in_place_types.push_back(update_types[position]);
			}
			in_place_chunk.InitializeEmpty(in_place_types);
		}
		if (op.old_value_positions.empty()) {
			return;
		}
		vector<LogicalType> old_value_types;
		for (auto position : op.old_value_positions) {
			old_value_types.push_back(update_types[position]);
		}
		old_values.InitializeEmpty(old_value_types);
		if (!op.fetched_old_value_columns.empty()) {
			vector<LogicalType> fetched_types;
			for (auto &column : op.fetched_old_value_columns) {
				fetched_types.push_back(table_types[column.GetPrimaryIndex()]);
			}
			fetched_old_values.Initialize(allocator, fetched_types);
		}
	}

	DataChunk update_chunk;
	DataChunk mock_chunk;
	DataChunk delete_chunk;
	DataChunk combined_chunk;
	DataChunk in_place_chunk;
	DataChunk old_values;
	DataChunk fetched_old_values;
	SelectionVector unchanged_sel;
	SelectionVector next_sel;
	SelectionVector changed_sel;
	unique_ptr<ExpressionExecutor> default_executor;
	unique_ptr<TableDeleteState> delete_state;
	unique_ptr<TableUpdateState> update_state;
	const vector<unique_ptr<BoundConstraint>> &bound_constraints;
	//! The sort of the in-place updates this thread staged since its last flush
	unique_ptr<GlobalSinkState> staged_sort_gstate;
	unique_ptr<LocalSinkState> staged_sort_lstate;
	idx_t staged_count = 0;
	//! References the in-place updates and their row ids, to sink them into the staged sort
	DataChunk staging_input;
	//! A chunk of the sorted staged updates and the references to its update columns
	DataChunk sorted_chunk;
	DataChunk sorted_updates;

	TableDeleteState &GetDeleteState(DataTable &table, TableCatalogEntry &tableref, ClientContext &context) {
		if (!delete_state) {
			delete_state = table.InitializeDelete(tableref, context, bound_constraints);
		}
		return *delete_state;
	}

	TableUpdateState &GetUpdateState(DataTable &table, TableCatalogEntry &tableref, ClientContext &context) {
		if (!update_state) {
			update_state = table.InitializeUpdate(tableref, context, bound_constraints);
		}
		return *update_state;
	}
};

// Append one return-chunk row set: the NEW image (already arranged in table order) followed by the OLD image,
// sourced from the captured OLD columns of the input chunk. old_row_columns[c] is the input-chunk index of the
// c-th physical column's captured OLD value. When a selection vector is given (del+insert dedup), it is applied
// to the OLD columns so their cardinality matches the NEW image.
void PhysicalUpdate::AppendReturnRows(ColumnDataCollection &collection, DataChunk &combined, DataChunk &new_image,
                                      DataChunk &input, idx_t new_col_count, const vector<idx_t> &old_row_columns,
                                      idx_t count, optional_ptr<const SelectionVector> sel) {
	combined.Reset();
	for (idx_t c = 0; c < new_col_count; c++) {
		combined.data[c].Reference(new_image.data[c]);
		auto &old_source = input.data[old_row_columns[c]];
		if (sel) {
			combined.data[new_col_count + c].Slice(old_source, *sel, count);
		} else {
			combined.data[new_col_count + c].Reference(old_source);
		}
	}
	combined.CheckCardinality(count);
	collection.Append(combined);
}

// Arrange the columns in the standard table order, then validate + set the cardinality from the referenced columns.
// With return_chunk or del+insert the update projects every table column, so all are referenced.
static void ArrangeTableColumns(DataChunk &mock_chunk, const vector<PhysicalIndex> &columns, DataChunk &update_chunk,
                                idx_t count) {
	for (idx_t i = 0; i < columns.size(); i++) {
		mock_chunk.data[columns[i].index].Reference(update_chunk.data[i]);
	}
	mock_chunk.CheckCardinality(count);
}

static void ReturnRows(const PhysicalUpdate &op, UpdateGlobalState &g_state, UpdateLocalState &l_state,
                       DataChunk &input, idx_t count, optional_ptr<const SelectionVector> sel) {
	auto &mock_chunk = l_state.mock_chunk;
	ArrangeTableColumns(mock_chunk, op.columns, l_state.update_chunk, count);
	lock_guard<mutex> glock(g_state.lock);
	if (op.capture_old_rows) {
		// Apply the dedup selection vector to the OLD columns so they line up with the NEW image.
		PhysicalUpdate::AppendReturnRows(g_state.return_collection, l_state.combined_chunk, mock_chunk, input,
		                                 mock_chunk.ColumnCount(), op.old_row_columns, count, sel);
	} else {
		g_state.return_collection.Append(mock_chunk);
	}
}

static void ReadOldValues(const PhysicalUpdate &op, ExecutionContext &context, UpdateLocalState &l_state,
                          DataChunk &input, Vector &row_ids, idx_t count, optional_ptr<const SelectionVector> sel) {
	auto &fetched = l_state.fetched_old_values;
	if (!op.fetched_old_value_columns.empty()) {
		// Fetch needs a flat vector, but deduplication may have sliced row_ids into a dictionary.
		row_ids.Flatten();
		fetched.Reset();
		ColumnFetchState fetch_state(context.client);
		op.table.Fetch(DuckTransaction::Get(context.client, op.table.db), fetched, op.fetched_old_value_columns,
		               row_ids, count, fetch_state);
		if (fetched.size() != count) {
			throw TransactionException("Conflict on update!");
		}
	}
	auto &old_values = l_state.old_values;
	for (idx_t i = 0, fetched_index = 0; i < op.old_value_positions.size(); i++) {
		const auto input_index = op.old_value_inputs[i];
		if (input_index == DConstants::INVALID_INDEX) {
			old_values.data[i].Reference(fetched.data[fetched_index++]);
		} else if (sel) {
			old_values.data[i].Slice(input.data[input_index], *sel, count);
		} else {
			old_values.data[i].Reference(input.data[input_index]);
		}
	}
	old_values.CheckCardinality(count);
}

SinkResultType PhysicalUpdate::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &g_state = input.global_state.Cast<UpdateGlobalState>();
	auto &l_state = input.local_state.Cast<UpdateLocalState>();

	auto &progress_callback = ClientConfig::GetConfig(context.client).sink_progress_callback;
	if (progress_callback) {
		progress_callback(chunk.size(), chunk.GetAllocationSize());
	}

	chunk.Flatten();
	if (l_state.default_executor) {
		l_state.default_executor->SetChunk(chunk);
	}

	DataChunk &update_chunk = l_state.update_chunk;
	update_chunk.Reset();

	for (idx_t i = 0; i < expressions.size(); i++) {
		// Default expression, set to the default value of the column.
		if (expressions[i]->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
			l_state.default_executor->ExecuteExpression(columns[i].index, update_chunk.data[i]);
			continue;
		}

		D_ASSERT(expressions[i]->GetExpressionType() == ExpressionType::BOUND_REF);
		auto &binding = expressions[i]->Cast<BoundReferenceExpression>();
		update_chunk.data[i].Reference(chunk.data[binding.Index()]);
	}

	auto &row_ids = chunk.data[chunk.ColumnCount() - 1];
	g_state.updated_count += chunk.size();

	// Regular in-place update.
	if (!update_is_del_and_insert) {
		if (!in_place_positions.empty()) {
			StageUpdates(context, g_state, l_state, row_ids, SelectionVector(), chunk.size(), input.interrupt_state);
		}
		if (return_chunk) {
			ReturnRows(*this, g_state, l_state, chunk, chunk.size(), nullptr);
		}
		return SinkResultType::NEED_MORE_INPUT;
	}

	// We update an index or a complex type, so we need to split the UPDATE into DELETE + INSERT.

	// Keep track of the rows that have not yet been deleted in this UPDATE.
	// This is required when we might see the same row_id multiple times, e.g.,
	// during an UPDATE containing joins.
	idx_t update_count = chunk.size();
	Vector del_row_ids(Vector::Ref(row_ids));
	SelectionVector sel;
	optional_ptr<const SelectionVector> dedup_sel;
	if (g_state.updated_rows) {
		sel.Initialize(chunk.size());
		{
			lock_guard<mutex> glock(g_state.lock);
			update_count = g_state.updated_rows->Register(row_ids, chunk.size(), sel);
		}
		if (update_count != chunk.size()) {
			// like an in-place update, check every match, also those that are not written
			ConstraintState constraint_state(tableref, bound_constraints);
			table.VerifyUpdateConstraints(constraint_state, context.client, update_chunk, columns);
			if (update_count == 0) {
				return SinkResultType::NEED_MORE_INPUT;
			}
			update_chunk.Slice(sel, update_count);
			del_row_ids.Slice(row_ids, sel, update_count);
			dedup_sel = &sel;
		}
	}

	// Every row is returned with its new values, whether it is updated in place or deleted and inserted.
	if (return_chunk) {
		ReturnRows(*this, g_state, l_state, chunk, update_count, dedup_sel);
	}
	if (!old_value_positions.empty()) {
		ReadOldValues(*this, context, l_state, chunk, del_row_ids, update_count, dedup_sel);
	}
	if (in_place_unchanged_rows) {
		update_count -= StageUnchangedRows(context, g_state, l_state, del_row_ids, update_count, input.interrupt_state);
		if (update_count == 0) {
			return SinkResultType::NEED_MORE_INPUT;
		}
	}

	lock_guard<mutex> glock(g_state.lock);
	auto &delete_state = l_state.GetDeleteState(table, tableref, context.client);
	if (table.Delete(delete_state, context.client, tableref, del_row_ids, update_count) != update_count) {
		throw TransactionException("Conflict on update!");
	}

	auto &mock_chunk = l_state.mock_chunk;
	ArrangeTableColumns(mock_chunk, columns, update_chunk, update_count);
	// The delete indexes read the previous values of the deleted rows: the read ones of the columns we set, and
	// those the mock chunk holds for the other columns. Without unique and foreign key indexes the delete chunk stays
	// empty, so no delete index entries are added.
	auto &delete_chunk = l_state.delete_chunk;
	delete_chunk.Reset();
	if (g_state.has_delete_indexes) {
		for (idx_t i = 0; i < mock_chunk.ColumnCount(); i++) {
			delete_chunk.data[i].Reference(mock_chunk.data[i]);
		}
		for (idx_t i = 0; i < old_value_positions.size(); i++) {
			delete_chunk.data[columns[old_value_positions[i]].index].Reference(l_state.old_values.data[i]);
		}
		delete_chunk.CheckCardinality(update_count);
	}
	table.LocalAppend(tableref, context.client, mock_chunk, bound_constraints, del_row_ids, delete_chunk);
	return SinkResultType::NEED_MORE_INPUT;
}

unique_ptr<GlobalSinkState> PhysicalUpdate::GetGlobalSinkState(ClientContext &context) const {
	return make_uniq<UpdateGlobalState>(context, *this);
}

unique_ptr<LocalSinkState> PhysicalUpdate::GetLocalSinkState(ExecutionContext &context) const {
	return make_uniq<UpdateLocalState>(context.client, *this);
}

static bool RowIdsAreSorted(Vector &row_ids, idx_t count) {
	auto ids = row_ids.Values<row_t>();
	for (idx_t i = 1; i < count; i++) {
		if (ids[i].GetValueUnsafe() < ids[i - 1].GetValueUnsafe()) {
			return false;
		}
	}
	return true;
}

void PhysicalUpdate::StageUpdates(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate,
                                  Vector &row_ids, const SelectionVector &sel, idx_t count,
                                  InterruptState &interrupt_state) const {
	auto &g_state = gstate.Cast<UpdateGlobalState>();
	auto &l_state = lstate.Cast<UpdateLocalState>();
	auto &updates = l_state.in_place_chunk;
	for (idx_t i = 0; i < in_place_positions.size(); i++) {
		updates.data[i].Slice(l_state.update_chunk.data[in_place_positions[i]], sel, count);
	}
	updates.CheckCardinality(count);
	Vector update_row_ids(row_ids, sel, count);
	if (l_state.staged_count == 0 && RowIdsAreSorted(update_row_ids, count)) {
		// already clustered (e.g. updates driven by a scan of the table) - staging would not help
		auto &update_state = l_state.GetUpdateState(table, tableref, context.client);
		table.Update(update_state, context.client, tableref, update_row_ids, in_place_columns, updates);
		return;
	}
	auto &sort = *g_state.staged_sort;
	if (!l_state.staged_sort_gstate) {
		l_state.staged_sort_gstate = sort.GetGlobalSinkState(context.client);
		l_state.staged_sort_lstate = sort.GetLocalSinkState(context);
	}
	auto &input = l_state.staging_input;
	if (input.ColumnCount() == 0) {
		input.InitializeEmpty(g_state.staged_types);
	}
	for (idx_t c = 0; c < updates.ColumnCount(); c++) {
		input.data[c].Reference(updates.data[c]);
	}
	input.data.back().Reference(update_row_ids);
	input.CheckCardinality(count);
	OperatorSinkInput sink_input {*l_state.staged_sort_gstate, *l_state.staged_sort_lstate, interrupt_state};
	sort.Sink(context, input, sink_input);
	l_state.staged_count += count;
	// a completed run leaves the local state, so flush then too: staged runs would otherwise pile up until Combine
	if (sort.GetSortedCount(*l_state.staged_sort_gstate) > 0 ||
	    sort.GetLocalSizeInBytes(*l_state.staged_sort_lstate) >= g_state.staged_memory_budget) {
		FlushStagedUpdates(context, gstate, lstate, interrupt_state);
	}
}

idx_t PhysicalUpdate::StageUnchangedRows(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate,
                                         Vector &row_ids, idx_t count, InterruptState &interrupt_state) const {
	auto &l_state = lstate.Cast<UpdateLocalState>();
	if (l_state.unchanged_sel.Capacity() < count) {
		const auto capacity = MaxValue<idx_t>(count, STANDARD_VECTOR_SIZE);
		l_state.unchanged_sel.Initialize(capacity);
		l_state.next_sel.Initialize(capacity);
		l_state.changed_sel.Initialize(capacity);
	}
	const SelectionVector all_rows;
	optional_ptr<const SelectionVector> sel = &all_rows;
	idx_t unchanged = count;
	for (idx_t i = 0; i < old_value_positions.size() && unchanged > 0; i++) {
		Vector new_values(l_state.update_chunk.data[old_value_positions[i]], *sel, unchanged);
		Vector old_values(l_state.old_values.data[i], *sel, unchanged);
		unchanged =
		    VectorOperations::NotDistinctFrom(new_values, old_values, sel, unchanged, &l_state.next_sel, nullptr);
		std::swap(l_state.unchanged_sel, l_state.next_sel);
		if (unchanged != count) {
			sel = &l_state.unchanged_sel;
		}
	}
	if (unchanged == 0) {
		return 0;
	}
	StageUpdates(context, gstate, lstate, row_ids, *sel, unchanged, interrupt_state);
	if (unchanged != count) {
		const auto changed = SelectionVector::Inverted(l_state.unchanged_sel, l_state.changed_sel, unchanged, count);
		l_state.update_chunk.Slice(l_state.changed_sel, changed);
		l_state.old_values.Slice(l_state.changed_sel, changed);
		row_ids.Slice(l_state.changed_sel, changed);
	}
	return unchanged;
}

void PhysicalUpdate::FlushStagedUpdates(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate,
                                        InterruptState &interrupt_state) const {
	auto &g_state = gstate.Cast<UpdateGlobalState>();
	auto &l_state = lstate.Cast<UpdateLocalState>();
	if (l_state.staged_count == 0) {
		return;
	}
	// sort by row id, so that every update chunk touches as few vectors of the table as possible
	auto &sort = *g_state.staged_sort;
	auto &sort_gstate = *l_state.staged_sort_gstate;
	OperatorSinkCombineInput combine_input {sort_gstate, *l_state.staged_sort_lstate, interrupt_state};
	sort.Combine(context, combine_input);
	OperatorSinkFinalizeInput finalize_input {sort_gstate, interrupt_state};
	sort.Finalize(context.client, finalize_input);
	auto source_gstate = sort.GetGlobalSourceState(context.client, sort_gstate);
	auto source_lstate = sort.GetLocalSourceState(context, *source_gstate);
	OperatorSourceInput source_input {*source_gstate, *source_lstate, interrupt_state};

	auto &sorted_chunk = l_state.sorted_chunk;
	auto &sorted_updates = l_state.sorted_updates;
	if (sorted_chunk.ColumnCount() == 0) {
		sorted_chunk.Initialize(context.client, g_state.staged_types);
		vector<LogicalType> update_types(g_state.staged_types.begin(), g_state.staged_types.end() - 1);
		sorted_updates.InitializeEmpty(update_types);
	}
	auto &update_state = l_state.GetUpdateState(table, tableref, context.client);
	while (true) {
		context.client.InterruptCheck();
		sorted_chunk.Reset();
		auto result = sort.GetData(context, sorted_chunk, source_input);
		if (result == SourceResultType::BLOCKED) {
			throw InternalException("Sorting the staged updates of an UPDATE unexpectedly blocked");
		}
		if (sorted_chunk.size() > 0) {
			for (idx_t c = 0; c < sorted_updates.ColumnCount(); c++) {
				sorted_updates.data[c].Reference(sorted_chunk.data[c]);
			}
			sorted_updates.CheckCardinality(sorted_chunk.size());
			table.Update(update_state, context.client, tableref, sorted_chunk.data.back(), in_place_columns,
			             sorted_updates);
		}
		if (result == SourceResultType::FINISHED) {
			break;
		}
	}
	l_state.staged_sort_lstate.reset();
	l_state.staged_sort_gstate.reset();
	l_state.staged_count = 0;
}

SinkCombineResultType PhysicalUpdate::Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const {
	FlushStagedUpdates(context, input.global_state, input.local_state, input.interrupt_state);
	auto &client_profiler = QueryProfiler::Get(context.client);
	context.thread.profiler.Flush(*this);
	client_profiler.Flush(context.thread.profiler);
	return SinkCombineResultType::FINISHED;
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
class UpdateSourceState : public GlobalSourceState {
public:
	explicit UpdateSourceState(const PhysicalUpdate &op) : total_rows(1), rows_scanned(0) {
		if (op.return_chunk) {
			D_ASSERT(op.sink_state);
			auto &g = op.sink_state->Cast<UpdateGlobalState>();
			g.return_collection.InitializeScan(scan_state);
			total_rows = g.return_collection.Count();
		}
	}

	ColumnDataScanState scan_state;
	idx_t total_rows;
	atomic<idx_t> rows_scanned;
};

unique_ptr<GlobalSourceState> PhysicalUpdate::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<UpdateSourceState>(*this);
}

ProgressData PhysicalUpdate::GetProgress(ClientContext &context, GlobalSourceState &gstate) const {
	auto &state = gstate.Cast<UpdateSourceState>();
	ProgressData progress;
	progress.total = double(MaxValue<idx_t>(state.total_rows, 1));
	progress.done = state.total_rows == 0 ? 1.0 : double(state.rows_scanned.load(std::memory_order_relaxed));
	return progress;
}

SourceResultType PhysicalUpdate::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                 OperatorSourceInput &input) const {
	auto &state = input.global_state.Cast<UpdateSourceState>();
	auto &g = sink_state->Cast<UpdateGlobalState>();
	if (!return_chunk) {
		chunk.data[0].Append(Value::BIGINT(NumericCast<int64_t>(g.updated_count.load())));
		state.rows_scanned.store(1, std::memory_order_relaxed);
		return SourceResultType::FINISHED;
	}

	g.return_collection.Scan(state.scan_state, chunk);
	state.rows_scanned.fetch_add(chunk.size(), std::memory_order_relaxed);

	return chunk.size() == 0 ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
}

InsertionOrderPreservingMap<string> PhysicalUpdate::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Table"] = tableref.GetQualifiedName(tableref.name).ToString(QualifiedNameToStringMode::HIDE_DEFAULT_SCHEMA);
	result["Update Mode"] = update_is_del_and_insert ? "Delete + Insert" : "In Place";
	return result;
}

} // namespace duckdb
