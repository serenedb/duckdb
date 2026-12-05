#include "duckdb/storage/table/scan_state.hpp"

#include "duckdb/execution/adaptive_filter.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/storage/table/column_data.hpp"
#include "duckdb/storage/table/column_segment.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/storage/table/row_group_collection.hpp"
#include "duckdb/storage/table/row_group_segment_tree.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/array.hpp"
#include "duckdb/storage/block_allocator.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"

#include <algorithm>

namespace duckdb {

TableScanState::TableScanState() : table_state(*this), local_state(*this) {
}

TableScanState::~TableScanState() {
}

void TableScanState::Initialize(vector<StorageIndex> column_ids_p, optional_ptr<ClientContext> context,
                                optional_ptr<TableFilterSet> table_filters, optional_ptr<SampleOptions> table_sampling,
                                idx_t estimated_table_row_count) {
	Initialize(TableScanInput(std::move(column_ids_p), table_filters), context, table_sampling,
	           estimated_table_row_count);
}

void TableScanState::Initialize(TableScanInput input, optional_ptr<ClientContext> context,
                                optional_ptr<SampleOptions> table_sampling, idx_t estimated_table_row_count) {
	filters.Initialize(context, input);
	column_ids = std::move(input.column_ids);
	if (table_sampling) {
		sampling_info = ScanSamplingInfo::FromOptions(*table_sampling, estimated_table_row_count);
		if (table_sampling->seed.IsValid()) {
			table_state.GetRandomEngine().SetSeed(table_sampling->seed.GetIndex());
		}
	}
}

void TableScanState::ResetForReuse() {
	table_state.ResetForReuse();
	local_state.ResetForReuse();
	filters.CheckAllFilters();
}

ScanSamplingInfo ScanSamplingInfo::FromOptions(const SampleOptions &options, idx_t estimated_row_count) {
	ScanSamplingInfo result;
	result.do_system_sample = options.method == SampleMethod::SYSTEM_SAMPLE;
	if (options.is_percentage) {
		// Percentage-based system sampling
		result.is_percentage = true;
		result.sample_rate = options.sample_size.GetValue<double>() / 100.0;
		return result;
	}
	// Row-count based system sampling: convert target row count to approximate rate.
	// Prefer the pre-calculated sample_rate from the optimizer if available,
	// otherwise derive from estimated_row_count.
	result.is_percentage = false;
	result.target_sample_rows = NumericCast<idx_t>(options.sample_size.GetValue<int64_t>());
	if (options.sample_rate > 0) {
		result.sample_rate = MinValue(1.0, options.sample_rate);
	} else {
		result.SetRowCount(estimated_row_count);
	}
	RandomEngine random(options.seed.IsValid() ? static_cast<int64_t>(options.seed.GetIndex()) : -1);
	result.sample_phase = random.NextRandom();
	return result;
}

void ScanSamplingInfo::SetRowCount(idx_t row_count) {
	sample_rate =
	    row_count == 0 ? 1.0 : MinValue(1.0, static_cast<double>(target_sample_rows) / static_cast<double>(row_count));
}

bool ScanSamplingInfo::KeepsRow(idx_t row_idx) const {
	return KeepsAnyRow(row_idx, 1);
}

bool ScanSamplingInfo::KeepsAnyRow(idx_t start_row, idx_t count) const {
	auto before = std::floor(LossyNumericCast<double>(first_row + start_row) * sample_rate + sample_phase);
	auto after = std::floor(LossyNumericCast<double>(first_row + start_row + count) * sample_rate + sample_phase);
	return after > before;
}

idx_t ScanSamplingInfo::SelectRows(idx_t start_row, idx_t count, SelectionVector &sel) const {
	idx_t result_count = 0;
	for (idx_t i = 0; i < count; i++) {
		if (KeepsRow(start_row + i)) {
			sel.set_index(result_count++, i);
		}
	}
	return result_count;
}

const vector<StorageIndex> &TableScanState::GetColumnIds() {
	// a scan can be initialized without columns - it then only produces the cardinality
	return column_ids;
}

ScanFilterInfo::~ScanFilterInfo() {
}

ScanFilterInfo &TableScanState::GetFilterInfo() {
	return filters;
}

ScanSamplingInfo &TableScanState::GetSamplingInfo() {
	return sampling_info;
}

idx_t TableScanState::RowsScanned() const {
	return table_state.rows_scanned + local_state.rows_scanned;
}

ScanFilter::ScanFilter(ClientContext &context, ProjectionIndex index, const vector<StorageIndex> &column_ids,
                       TableFilter &filter)
    : scan_column_index(index), table_column_index(column_ids[index]), filter(filter), always_true(false) {
	filter_state = TableFilterState::Initialize(context, filter);
}

ScanFilterPruningState::ScanFilterPruningState(const ExpressionFilter &filter, const vector<StorageIndex> &scan_columns)
    : expression(ExpandOptionalFilterExpression(filter.expr->Cast<BoundFunctionExpression>())) {
	column_ids.reserve(filter.column_indexes.size());
	for (const auto &index : filter.column_indexes) {
		if (index.GetIndex() >= scan_columns.size()) {
			throw InternalException("Multi-column filter column index out of range");
		}
		column_ids.push_back(scan_columns[index.GetIndex()]);
	}
}

TableScanInput::TableScanInput(vector<StorageIndex> column_ids_p, optional_ptr<TableFilterSet> filters_p)
    : column_ids(std::move(column_ids_p)), filters(filters_p) {
	if (!filters || !filters->HasMultiColumnFilters()) {
		return;
	}
	auto result = make_shared_ptr<vector<ScanFilterPruningState>>();
	result->reserve(filters->GetMultiColumnFilters().size());
	for (const auto &filter : filters->GetMultiColumnFilters()) {
		result->emplace_back(ExpressionFilter::GetExpressionFilter(*filter, "TableScanInput"), column_ids);
	}
	pruning_filters = std::move(result);
}

void ScanFilterInfo::Initialize(optional_ptr<ClientContext> context, TableScanInput &input) {
	auto filters = input.filters;
	const auto &column_ids = input.column_ids;
	pruning_filters = std::move(input.pruning_filters);
	adaptive_filter.reset();
	filter_list.clear();
	column_has_filter.clear();
	base_column_has_filter.clear();
	always_true_filters = 0;
	if (!filters) {
		return;
	}
	D_ASSERT(filters->HasFilters());
	D_ASSERT(context);
	if (filters->ColumnFilterCount() > 0) {
		adaptive_filter = make_uniq<AdaptiveFilter>(*filters);
		adaptive_filter->SetLogger(context->GetContext().GetLoggerPtr());
	}
	filter_list.reserve(filters->ColumnFilterCount());
	for (auto &entry : filters->ColumnFilters()) {
		filter_list.emplace_back(*context, entry.GetIndex(), column_ids, entry.Filter());
	}
	column_has_filter.reserve(column_ids.size());
	for (auto col_idx : ProjectionIndex::GetIndexes(column_ids.size())) {
		bool has_filter = filters->HasFilter(col_idx);
		column_has_filter.push_back(has_filter);
	}
	base_column_has_filter = column_has_filter;
}

bool ScanFilterInfo::ColumnHasFilters(idx_t column_idx) {
	if (column_idx < column_has_filter.size()) {
		return column_has_filter[column_idx];
	} else {
		return false;
	}
}

bool ScanFilterInfo::HasFilters() const {
	// if we have filters - check if we need to check any of them
	return always_true_filters < filter_list.size();
}

void ScanFilterInfo::CheckAllFilters() {
	always_true_filters = 0;
	// reset the "column_has_filter" bitmask to the original
	for (idx_t col_idx = 0; col_idx < column_has_filter.size(); col_idx++) {
		column_has_filter[col_idx] = base_column_has_filter[col_idx];
	}
	// set "always_true" in the individual filters to false
	for (auto &filter : filter_list) {
		filter.always_true = false;
	}
}

void ScanFilterInfo::SetFilterAlwaysTrue(idx_t filter_idx) {
	auto &filter = filter_list[filter_idx];
	if (filter.always_true) {
		return;
	}
	filter.always_true = true;
	column_has_filter[filter.scan_column_index] = false;
	always_true_filters++;
}

optional_ptr<AdaptiveFilter> ScanFilterInfo::GetAdaptiveFilter() {
	return adaptive_filter.get();
}

AdaptiveFilterState ScanFilterInfo::BeginFilter() const {
	if (!adaptive_filter) {
		return AdaptiveFilterState();
	}
	return adaptive_filter->BeginFilter();
}

void ScanFilterInfo::EndFilter(AdaptiveFilterState state) {
	if (!adaptive_filter) {
		return;
	}
	adaptive_filter->EndFilter(state);
}

void ColumnScanState::NextInternal(idx_t count) {
	if (!current) {
		//! There is no column segment
		return;
	}
	offset_in_column += count;
	while (offset_in_column >= current->GetRowStart() + current->GetNode().count) {
		current = segment_tree->GetNextSegment(*current);
		initialized = false;
		segment_checked = false;
		if (!current) {
			break;
		}
	}
	D_ASSERT(!current || (offset_in_column >= current->GetRowStart() &&
	                      offset_in_column < current->GetRowStart() + current->GetNode().count));
}

idx_t ColumnScanState::GetPositionInSegment() const {
	return offset_in_column - (current ? current->GetRowStart() : 0);
}

void ColumnScanState::Next(idx_t count) {
	NextInternal(count);
	for (auto &child_state : child_states) {
		child_state.Next(count);
	}
}

void ColumnScanState::ReleasePins() {
	current = nullptr;
	initialized = false;
	scan_state.reset();
	previous_states.clear();
	for (auto &child_state : child_states) {
		child_state.ReleasePins();
	}
}

const vector<StorageIndex> &CollectionScanState::GetColumnIds() {
	return parent.GetColumnIds();
}

TableFilterSet &GetFilters();

ScanFilterInfo &CollectionScanState::GetFilterInfo() {
	return parent.GetFilterInfo();
}

ScanSamplingInfo &CollectionScanState::GetSamplingInfo() {
	return parent.GetSamplingInfo();
}

TableScanOptions &CollectionScanState::GetOptions() {
	return parent.options;
}

ParallelCollectionScanState::ParallelCollectionScanState()
    : collection(nullptr), current_row_group(nullptr), skipped_rows(0) {
}

void ParallelCollectionScanState::AssignRowGroup(optional_ptr<SegmentNode<RowGroup>> row_group) {
	current_row_group = row_group;
	while (current_row_group && !ShouldScanPartition(*current_row_group)) {
		current_row_group = GetNextRowGroup(*row_groups, *current_row_group).get();
	}
}

optional_ptr<SegmentNode<RowGroup>> ParallelCollectionScanState::GetRootSegment(RowGroupSegmentTree &row_groups) const {
	if (reorderer) {
		return reorderer->GetRootSegment(row_groups);
	}
	return row_groups.GetRootSegment();
}

optional_ptr<SegmentNode<RowGroup>>
ParallelCollectionScanState::GetNextRowGroup(RowGroupSegmentTree &row_groups, SegmentNode<RowGroup> &row_group) const {
	if (reorderer) {
		return reorderer->GetNextRowGroup(row_group);
	}
	return row_groups.GetNextSegment(row_group);
}

CollectionScanState::CollectionScanState(TableScanState &parent_p)
    : vector_index(0), max_row_group_row(0), row_groups(nullptr), max_row(0), batch_index(0),
      valid_sel(STANDARD_VECTOR_SIZE), row_group(nullptr), parent(parent_p) {
}

RandomEngine &CollectionScanState::GetRandomEngine() {
	if (!random) {
		random = make_uniq<RandomEngine>();
	}
	return *random;
}

void CollectionScanState::ResetForReuse() {
	ReleasePins();
	vector_index = 0;
	max_row_group_row = 0;
	row_groups.reset();
	max_row = 0;
	batch_index = 0;
	row_number_base = optional_idx();
	assignment_io_registered = false;
	rows_scanned = 0;
	pk_lookups_it = nullptr;
	pk_lookups_end = nullptr;
	lookup_count = 0;
	lookup_base = 0;
	local_row_groups_lock.reset();
	local_storage.reset();
}

optional_ptr<SegmentNode<RowGroup>> CollectionScanState::GetRowGroup() const {
	return row_group;
}

void CollectionScanState::SetRowGroup(optional_ptr<SegmentNode<RowGroup>> row_group_p) {
	row_group = row_group_p;
	pinned_row_group = row_group ? row_group->ReferenceNode() : nullptr;
}

bool CollectionScanState::IsPinned(const RowGroup &row_group_p) const {
	return pinned_row_group.get() == &row_group_p;
}

optional_ptr<SegmentNode<RowGroup>> CollectionScanState::GetNextRowGroup(SegmentNode<RowGroup> &row_group) const {
	if (reorderer) {
		return reorderer->GetNextRowGroup(row_group);
	}
	return row_groups->GetNextSegment(row_group);
}

optional_ptr<SegmentNode<RowGroup>> CollectionScanState::GetNextRowGroup(SegmentLock &l,
                                                                         SegmentNode<RowGroup> &row_group) const {
	D_ASSERT(!reorderer);
	return row_groups->GetNextSegment(l, row_group);
}

optional_ptr<SegmentNode<RowGroup>> CollectionScanState::GetRootSegment() const {
	if (reorderer) {
		return reorderer->GetRootSegment(*row_groups);
	}
	return row_groups->GetRootSegment();
}

bool CollectionScanState::InitializeLookupRowGroup() {
	// Id-driven analogue of the GetNextRowGroup skip loop in InitializeScan: jump to the row group
	// holding the next requested id and skip any the filter zonemap prunes (their ids are dropped).
	while (pk_lookups_it != pk_lookups_end) {
		optional_ptr<SegmentNode<RowGroup>> next;
		{
			auto l = row_groups->Lock();
			idx_t index;
			if (row_groups->TryGetSegmentIndex(l, static_cast<idx_t>(*pk_lookups_it), index)) {
				next = row_groups->GetSegmentByIndex(l, NumericCast<int64_t>(index));
			}
		}
		if (!next) {
			++pk_lookups_it;
			continue;
		}
		if (next->GetNode().InitializeScan(*this, *next)) {
			return true;
		}
		const idx_t pruned_end = next->GetRowStart() + next->GetNode().count;
		while (pk_lookups_it != pk_lookups_end && static_cast<idx_t>(*pk_lookups_it) < pruned_end) {
			++pk_lookups_it;
		}
	}
	SetRowGroup(nullptr);
	return false;
}

bool CollectionScanState::Scan(DuckTransaction &transaction, DataChunk &result) {
	return Scan(ScanOptions(TransactionData(transaction)), result);
}

bool CollectionScanState::Scan(ScanOptions options, DataChunk &result, optional_ptr<SegmentLock> l) {
	while (row_group) {
		pinned_row_group->Scan(options, *this, result);
		if (result.size() > 0) {
			return true;
		}
		if (pk_lookups_it) {
			// rowid lookup. If this call's requested ids are exhausted, stop but KEEP row_group set: the
			// next batch still re-positions via InitializeLookupRowGroup (so ids are always scanned
			// correctly), but a preserved row_group lets that re-init detect "same row group as last
			// time" and keep the column decode state warm. (Nulling it here would force a cold reinit.)
			if (pk_lookups_it == pk_lookups_end) {
				return false;
			}
			// Ids remain but none matched here -> this row group is exhausted; drop any still pending
			// within it (deleted/filtered) and advance to the next row group holding a requested id.
			const idx_t rg_end = row_group->GetRowStart() + pinned_row_group->count;
			while (pk_lookups_it != pk_lookups_end && static_cast<idx_t>(*pk_lookups_it) < rg_end) {
				++pk_lookups_it;
			}
			if (pk_lookups_it == pk_lookups_end || !InitializeLookupRowGroup()) {
				return false;
			}
			continue;
		}
		if (max_row <= row_group->GetRowStart() + pinned_row_group->count) {
			SetRowGroup(nullptr);
			return false;
		}
		do {
			if (l) {
				SetRowGroup(GetNextRowGroup(*l, *row_group));
			} else {
				SetRowGroup(GetNextRowGroup(*row_group));
			}
			if (row_group) {
				if (row_group->GetRowStart() >= max_row) {
					SetRowGroup(nullptr);
					break;
				}
				bool scan_row_group = row_group->GetNode().InitializeScan(*this, *row_group);
				if (scan_row_group) {
					// scan this row group
					break;
				}
			}
		} while (row_group);
	}
	return false;
}

bool CollectionScanState::Scan(DataChunk &result, TableScanType type, optional_ptr<SegmentLock> l) {
	while (row_group) {
		pinned_row_group->Scan(*this, result, type);
		if (result.size() > 0) {
			return true;
		}
		// move to the next row group
		if (l) {
			SetRowGroup(GetNextRowGroup(*l, *row_group));
		} else {
			SetRowGroup(GetNextRowGroup(*row_group));
		}
		if (row_group) {
			row_group->GetNode().InitializeScan(*this, *row_group);
		}
	}
	return false;
}

bool CollectionScanState::PrepareScanIO(DuckTransaction &transaction, vector<unique_ptr<AsyncTask>> &tasks,
                                        bool register_assignment) {
	if (!row_group) {
		return false;
	}
	auto &current_row_group = *pinned_row_group;
	ScanOptions options {TransactionData(transaction)};
	if (!current_row_group.PrepareScan(options, *this)) {
		// the assignment is exhausted
		D_ASSERT(max_row <= row_group->GetRowStart() + current_row_group.count);
		SetRowGroup(nullptr);
		return false;
	}
	if (prepared_vector.prepare_state == VectorPrepareState::IO_REGISTERED) {
		// I/O for the prepared vector was already registered (e.g. we are resuming after BLOCKED)
		return true;
	}
	prepared_vector.prepare_state = VectorPrepareState::IO_REGISTERED;
	if (register_assignment) {
		tasks = RegisterAssignmentIO();
	} else if (!assignment_io_registered) {
		// read-ahead jobs registered their whole assignment when produced, otherwise collect the vector's I/O
		tasks = current_row_group.CollectScanIOTasks(*this, prepared_vector.max_count);
	}
	return true;
}

vector<unique_ptr<AsyncTask>> CollectionScanState::RegisterAssignmentIO() {
	D_ASSERT(row_group);
	D_ASSERT(!assignment_io_registered);
	assignment_io_registered = true;
	return pinned_row_group->CollectAssignmentIOTasks(*this);
}

void CollectionScanState::InitializeColumnScans() {
	if (column_scans_pending) {
		pinned_row_group->InitializeColumnScans(*this);
	}
}

bool CollectionScanState::InitializeRowGroupScan(SegmentNode<RowGroup> &node, shared_ptr<RowGroup> payload,
                                                 idx_t vector_offset, idx_t end_row) {
	if (!payload->CheckZonemap(Context::TryGetClientContext(context), GetFilterInfo(), node.GetRowStart())) {
		return false;
	}
	D_ASSERT(prepared_vector.prepare_state == VectorPrepareState::NONE);
	prepared_vector.Reset();
	assignment_io_registered = false;
	row_group = node;
	pinned_row_group = std::move(payload);
	vector_index = vector_offset;
	max_row_group_row = end_row;
	if (max_row_group_row == 0) {
		return false;
	}
	D_ASSERT(column_scans.size() == GetColumnIds().size());
	return true;
}

RowGroupScanAssignment CollectionScanState::GetAssignment() const {
	D_ASSERT(row_group);
	D_ASSERT(prepared_vector.prepare_state == VectorPrepareState::NONE);
	D_ASSERT(!assignment_io_registered);
	RowGroupScanAssignment result;
	result.context = context;
	result.row_groups = row_groups;
	result.row_group = row_group;
	result.pinned_row_group = pinned_row_group;
	result.vector_index = vector_index;
	result.max_row_group_row = max_row_group_row;
	return result;
}

idx_t RowGroupScanAssignment::RowCount() const {
	const auto start_row = vector_index * STANDARD_VECTOR_SIZE;
	return max_row_group_row > start_row ? max_row_group_row - start_row : 0;
}

TableScanAssignment::TableScanAssignment(const CollectionScanState &scan_state, TableScanSource source_p)
    : row_group(scan_state.GetAssignment()), source(source_p) {
}

bool CollectionScanState::SetAssignment(const RowGroupScanAssignment &assignment) {
	D_ASSERT(assignment.row_group);
	D_ASSERT(assignment.pinned_row_group);
	ReleasePins();
	if (column_scans.empty()) {
		Initialize(*assignment.context, assignment.pinned_row_group->GetCollection().GetTypes());
	}
	AssignSharedPointer(row_groups, assignment.row_groups);
	auto node = assignment.row_group;
	max_row = node->GetRowStart() + assignment.max_row_group_row;
	if (!InitializeRowGroupScan(*node, assignment.pinned_row_group, assignment.vector_index,
	                            assignment.max_row_group_row)) {
		return false;
	}
	column_scans_pending = true;
	InitializeColumnScans();
	return true;
}

bool CollectionScanState::SupportsAssignmentBlockDiscovery(const vector<StorageIndex> &column_ids,
                                                           const vector<LogicalType> &types) {
	// Assignment discovery currently supports only flat, non-virtual columns.
	for (const auto &column : column_ids) {
		if (IsVirtualColumn(column.GetPrimaryIndex())) {
			return false;
		}
		const auto &type = types[column.GetPrimaryIndex()];
		if (type.IsNested() || type.id() == LogicalTypeId::VARIANT || type.id() == LogicalTypeId::GEOMETRY) {
			return false;
		}
	}
	return true;
}

void CollectionScanState::PrepareAssignmentBlocks(PrefetchState &blocks, vector<unique_ptr<AsyncTask>> &tasks,
                                                  bool prefetch) {
	D_ASSERT(GetRowGroup());
	D_ASSERT(SupportsAssignmentBlockDiscovery(GetColumnIds(), pinned_row_group->GetCollection().GetTypes()));
	InitializeColumnScans();
	pinned_row_group->CollectAssignmentBlocks(*this, blocks);
	if (prefetch) {
		tasks = pinned_row_group->GetBlockManager().buffer_manager.CreatePrefetchTasks(*context, blocks.blocks);
	}
}

optional_idx PrefetchState::GetCachedShard(BlockAllocator &allocator) {
	array<idx_t, 256> weights {};
	if (allocator.GetPoolShardCount() > weights.size()) {
		return optional_idx();
	}
	// Reuse the retained handles to count each allocation once without temporary hash storage.
	std::sort(blocks.begin(), blocks.end(),
	          [](const shared_ptr<BlockHandle> &left, const shared_ptr<BlockHandle> &right) {
		          return left->BlockId() < right->BlockId();
	          });
	block_id_t previous = INVALID_BLOCK;
	optional_idx best;
	idx_t best_weight = 0;
	for (auto &block : blocks) {
		if (block->BlockId() == previous) {
			continue;
		}
		previous = block->BlockId();
		auto &memory = block->GetMemory();
		auto lock = memory.GetLock();
		if (memory.GetState() != BlockState::BLOCK_LOADED) {
			continue;
		}
		auto shard = allocator.GetAllocationShard(memory.GetBuffer(lock)->InternalBuffer());
		if (!shard.IsValid()) {
			continue;
		}
		const auto index = shard.GetIndex();
		D_ASSERT(index < weights.size());
		if (++weights[index] > best_weight) {
			best = index;
			best_weight = weights[index];
		}
	}
	return best;
}

bool TableScanState::StartAssignment(const TableScanAssignment &assignment, bool prefetch_attempted) {
	const auto local = assignment.source == TableScanSource::TRANSACTION_LOCAL;
	auto &inactive = local ? table_state : local_state;
	inactive.ReleasePins();
	auto &active = local ? local_state : table_state;
	if (!active.SetAssignment(assignment.row_group)) {
		return false;
	}
	active.assignment_io_registered = !local && prefetch_attempted;
	return true;
}

void TableScanState::InitializeColumnScans() {
	table_state.InitializeColumnScans();
	local_state.InitializeColumnScans();
}

void CollectionScanState::ReleasePins() {
	SetRowGroup(nullptr);
	prepared_vector.Reset();
	column_scans_pending = false;
	for (auto &column_scan : column_scans) {
		column_scan.ReleasePins();
	}
}

void TableScanState::ReleasePins() {
	table_state.ReleasePins();
	local_state.ReleasePins();
}

idx_t CollectionScanState::RemainingAssignmentRows() const {
	const idx_t current_row = vector_index * STANDARD_VECTOR_SIZE;
	return current_row < max_row_group_row ? max_row_group_row - current_row : 0;
}

void CollectionScanState::ProcessPreparedScan(DuckTransaction &transaction, DataChunk &result) {
	D_ASSERT(row_group);
	D_ASSERT(prepared_vector.prepare_state == VectorPrepareState::IO_REGISTERED);
	ScanOptions options {TransactionData(transaction)};
	pinned_row_group->ProcessPreparedScan(options, *this, result);
}

bool CollectionScanState::RecheckPreparedRowGroup() {
	if (!row_group || prepared_vector.prepare_state == VectorPrepareState::NONE) {
		return true;
	}
	if (pinned_row_group->CheckZonemap(Context::TryGetClientContext(context), GetFilterInfo(),
	                                   row_group->GetRowStart())) {
		return true;
	}
	// the prepared vector was counted as scanned when it was prepared, it is never decoded
	D_ASSERT(rows_scanned >= prepared_vector.visible_count);
	rows_scanned -= prepared_vector.visible_count;
	prepared_vector.Reset();
	SetRowGroup(nullptr);
	return false;
}

PreparedScanVector::PreparedScanVector() : sample_sel(STANDARD_VECTOR_SIZE) {
}

void PreparedScanVector::Reset() {
	prepare_state = VectorPrepareState::NONE;
}

PrefetchState::~PrefetchState() {
}

void PrefetchState::AddBlock(shared_ptr<BlockHandle> block) {
	blocks.push_back(std::move(block));
}

} // namespace duckdb
