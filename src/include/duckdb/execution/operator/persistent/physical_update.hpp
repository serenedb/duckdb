//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/persistent/physical_update.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/row_id_handling.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/bound_constraint.hpp"
#include "duckdb/storage/storage_index.hpp"

namespace duckdb {
class ColumnDataCollection;
class DataTable;
class DuckTableEntry;

//! Physically update data in a table
class PhysicalUpdate : public PhysicalOperator {
public:
	static constexpr const PhysicalOperatorType TYPE = PhysicalOperatorType::UPDATE;

public:
	PhysicalUpdate(PhysicalPlan &physical_plan, vector<LogicalType> types, DuckTableEntry &tableref, DataTable &table,
	               vector<PhysicalIndex> columns, vector<unique_ptr<Expression>> expressions,
	               vector<unique_ptr<Expression>> bound_defaults, vector<unique_ptr<BoundConstraint>> bound_constraints,
	               idx_t estimated_cardinality, bool return_chunk, bool capture_old_rows, vector<idx_t> old_row_columns,
	               RowIdHandling row_id_handling);

	DuckTableEntry &tableref;
	DataTable &table;
	vector<PhysicalIndex> columns;
	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> bound_defaults;
	vector<unique_ptr<BoundConstraint>> bound_constraints;
	bool update_is_del_and_insert = false;
	idx_t update_column_count = 0;
	//! If the returning statement is present, or transition tables are captured, return the whole chunk
	bool return_chunk;
	//! If set, also emit the pre-update (OLD) row image after the NEW image
	bool capture_old_rows;
	//! Input-chunk index of each captured OLD physical column, in physical table order (only when capture_old_rows)
	vector<idx_t> old_row_columns;
	//! How to handle a target row-id that appears more than once in the input (e.g. UPDATE ... FROM): keep the
	//! lock-free path (ASSUME_UNIQUE) or deduplicate keeping the first match (KEEP_FIRST)
	RowIdHandling row_id_handling;
	//! Set when the UPDATE is a DELETE + INSERT only because it sets indexed columns: rows whose indexed values do
	//! not change are then updated in place instead
	bool in_place_unchanged_rows = false;
	//! The update chunk positions of the columns whose previous values a DELETE + INSERT reads, and the input chunk
	//! indexes of those values, or DConstants::INVALID_INDEX for the ones it fetches by row id: the indexed columns it
	//! sets when it compares them, otherwise the ones it sets that the delete indexes read
	vector<idx_t> old_value_positions;
	vector<idx_t> old_value_inputs;
	//! The physical columns of the previous values it fetches
	vector<StorageIndex> fetched_old_value_columns;
	//! The update chunk positions and physical columns of the columns it updates in place
	vector<idx_t> in_place_positions;
	vector<PhysicalIndex> in_place_columns;

public:
	InsertionOrderPreservingMap<string> ParamsToString() const override;
	//! Sets up which columns it writes in place, which previous values a DELETE + INSERT reads, and whether that
	//! updates in place the rows that keep their indexed values
	void InitializeWrites(bool update_is_del_and_insert, idx_t update_column_count,
	                      const vector<idx_t> &old_value_positions, const vector<idx_t> &old_value_inputs,
	                      bool in_place_unchanged_rows);
	static void AppendReturnRows(ColumnDataCollection &collection, DataChunk &combined, DataChunk &new_image,
	                             DataChunk &input, idx_t new_col_count, const vector<idx_t> &old_row_columns,
	                             idx_t count, optional_ptr<const SelectionVector> sel);

public:
	// Source interface
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override;
	ProgressData GetProgress(ClientContext &context, GlobalSourceState &gstate) const override;
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override;

	bool IsSource() const override {
		return true;
	}

public:
	// Sink interface
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override;
	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &context) const override;
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;
	SinkCombineResultType Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const override;

	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return true;
	}

public:
	//! A thread stages out-of-order in-place updates until they use 1/STAGED_UPDATE_MEMORY_FRACTION of the memory
	//! limit divided over the threads, bounded by STAGED_UPDATE_MIN_MEMORY and STAGED_UPDATE_MAX_MEMORY
	static constexpr idx_t STAGED_UPDATE_MEMORY_FRACTION = 10;
	static constexpr idx_t STAGED_UPDATE_MIN_MEMORY = 1ULL << 20ULL;
	static constexpr idx_t STAGED_UPDATE_MAX_MEMORY = 64ULL << 20ULL;

private:
	void StageUpdates(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate, Vector &row_ids,
	                  const SelectionVector &sel, idx_t count, InterruptState &interrupt_state) const;
	idx_t StageUnchangedRows(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate,
	                         Vector &row_ids, idx_t count, InterruptState &interrupt_state) const;
	void FlushStagedUpdates(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate,
	                        InterruptState &interrupt_state) const;
};

} // namespace duckdb
