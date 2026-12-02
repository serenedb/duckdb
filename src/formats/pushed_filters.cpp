#include "duckdb/formats/pushed_filters.hpp"

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/storage/table/column_segment.hpp"

namespace duckdb {

void PushedFilters::Initialize(ClientContext &context, optional_ptr<const TableFilterSet> filters) {
	columns.clear();
	states.clear();
	own_order.reset();
	order = nullptr;
	filter_set = filters;
	if (!filters) {
		return;
	}
	for (auto &entry : *filters) {
		columns.push_back(entry.GetIndex().GetIndex());
		states.push_back(TableFilterState::Initialize(context, entry.Filter()));
	}
}

AdaptiveFilter &PushedFilters::Order() {
	if (order) {
		return *order;
	}
	if (!own_order) {
		own_order = make_uniq<AdaptiveFilter>(*filter_set);
	}
	return *own_order;
}

idx_t PushedFilters::Apply(SelectionVector &selection, DataChunk &chunk, idx_t count, idx_t approved) {
	if (columns.size() < 2) {
		if (!columns.empty() && approved > 0) {
			ColumnSegment::FilterSelection(selection, chunk.data[columns[0]], *states[0], count, approved);
		}
		return approved;
	}
	auto &current = Order();
	const auto state = current.BeginFilter();
	const auto &permutation = current.GetPermutation();
	for (idx_t i = 0; i < permutation.size() && approved > 0; i++) {
		const auto filter = permutation[i];
		ColumnSegment::FilterSelection(selection, chunk.data[columns[filter]], *states[filter], count, approved);
	}
	current.EndFilter(state);
	return approved;
}

} // namespace duckdb
