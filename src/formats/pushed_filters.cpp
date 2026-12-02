#include "duckdb/formats/pushed_filters.hpp"

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/storage/table/column_segment.hpp"

namespace duckdb {

void PushedFilters::Add(ClientContext &context, const TableFilter &filter, idx_t column) {
	columns.push_back(column);
	states.push_back(TableFilterState::Initialize(context, filter));
	adaptive.reset();
}

idx_t PushedFilters::Apply(SelectionVector &selection, DataChunk &chunk, idx_t count, idx_t approved) {
	if (columns.size() < 2) {
		if (!columns.empty() && approved > 0) {
			ColumnSegment::FilterSelection(selection, chunk.data[columns[0]], *states[0], count, approved);
		}
		return approved;
	}
	if (!adaptive) {
		adaptive = make_uniq<AdaptiveFilter>(columns.size());
	}
	const auto state = adaptive->BeginFilter();
	const auto &order = adaptive->GetPermutation();
	for (idx_t i = 0; i < order.size() && approved > 0; i++) {
		const auto filter = order[i];
		ColumnSegment::FilterSelection(selection, chunk.data[columns[filter]], *states[filter], count, approved);
	}
	adaptive->EndFilter(state);
	return approved;
}

} // namespace duckdb
