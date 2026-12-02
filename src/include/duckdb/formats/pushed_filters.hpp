//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/pushed_filters.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/execution/adaptive_filter.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/storage/table/column_segment.hpp"

#include <algorithm>

namespace duckdb {

class ClientContext;
class DataChunk;
class TableFilterSet;

class PushedFilters {
public:
	void Initialize(ClientContext &context, optional_ptr<const TableFilterSet> filters);
	void UseOrder(optional_ptr<AdaptiveFilter> shared) {
		order = shared;
	}
	bool Empty() const {
		return columns.empty();
	}
	idx_t Count() const {
		return columns.size();
	}
	idx_t Column(idx_t i) const {
		return columns[i];
	}
	bool Filters(idx_t column) const {
		return std::find(columns.begin(), columns.end(), column) != columns.end();
	}
	idx_t Apply(SelectionVector &selection, DataChunk &chunk, idx_t count, idx_t approved) {
		return Apply(selection, chunk, count, approved, [](idx_t, const SelectionVector &, idx_t) {});
	}

	template <class DECODE>
	idx_t Apply(SelectionVector &selection, DataChunk &chunk, idx_t count, idx_t approved, DECODE &&decode) {
		decoded.clear();
		const auto step = [&](idx_t filter) {
			const auto column = columns[filter];
			if (std::find(decoded.begin(), decoded.end(), column) == decoded.end()) {
				decode(column, selection, approved);
				decoded.push_back(column);
			}
			ColumnSegment::FilterSelection(selection, chunk.data[column], *states[filter], count, approved);
		};
		if (columns.size() < 2) {
			if (!columns.empty() && approved > 0) {
				step(0);
			}
			return approved;
		}
		auto &current = Order();
		const auto state = current.BeginFilter();
		for (const auto filter : current.GetPermutation()) {
			if (approved == 0) {
				break;
			}
			step(filter);
		}
		current.EndFilter(state);
		return approved;
	}

	//! Filters the [count] rows of [chunk], decoding each filter's column only for the rows the filters before it
	//! kept: DECODE(column, rows, n) writes column [column] of the source rows rows[0, n), or of the rows [0, n) when
	//! [rows] is null, to [0, n). Returns how many rows pass; when fewer than [count], Rows() holds their source rows
	//! and the columns decoded so far are sliced to them
	template <class DECODE>
	idx_t Scan(DataChunk &chunk, idx_t count, DECODE &&decode) {
		decoded.clear();
		return Filter(chunk, count, nullptr, 0, decode);
	}

	//! Filters the [count] rows of [chunk] whose filter columns are all decoded already, slicing them to the rows
	//! each filter keeps; with [initial], only its [initial_count] rows are candidates
	idx_t Scan(DataChunk &chunk, idx_t count, const SelectionVector *initial = nullptr, idx_t initial_count = 0) {
		decoded.clear();
		for (const auto column : columns) {
			if (std::find(decoded.begin(), decoded.end(), column) == decoded.end()) {
				decoded.push_back(column);
			}
		}
		return Filter(chunk, count, initial, initial_count, [](idx_t, const SelectionVector *, idx_t) {});
	}

	const SelectionVector &Rows() const {
		return rows;
	}

private:
	template <class DECODE>
	idx_t Filter(DataChunk &chunk, idx_t count, const SelectionVector *initial, idx_t initial_count, DECODE &&decode) {
		idx_t kept = count;
		bool narrowed = false;
		if (initial) {
			for (const auto c : decoded) {
				chunk.data[c].Slice(*initial, initial_count);
			}
			rows.Initialize(STANDARD_VECTOR_SIZE);
			for (idx_t i = 0; i < initial_count; i++) {
				rows.set_index(i, initial->get_index(i));
			}
			kept = initial_count;
			narrowed = true;
			if (kept == 0) {
				return 0;
			}
		}
		const auto step = [&](idx_t filter) {
			const auto column = columns[filter];
			if (std::find(decoded.begin(), decoded.end(), column) == decoded.end()) {
				decode(column, narrowed ? &rows : nullptr, kept);
				decoded.push_back(column);
			}
			passed.Initialize(nullptr);
			idx_t approved = kept;
			ColumnSegment::FilterSelection(passed, chunk.data[column], *states[filter], kept, approved);
			if (approved == kept) {
				return;
			}
			for (const auto c : decoded) {
				chunk.data[c].Slice(passed, approved);
			}
			if (!narrowed) {
				rows.Initialize(STANDARD_VECTOR_SIZE);
				narrowed = true;
				for (idx_t i = 0; i < approved; i++) {
					rows.set_index(i, passed.get_index(i));
				}
			} else {
				for (idx_t i = 0; i < approved; i++) {
					rows.set_index(i, rows.get_index(passed.get_index(i)));
				}
			}
			kept = approved;
		};
		if (columns.size() < 2) {
			if (!columns.empty()) {
				step(0);
			}
			return kept;
		}
		auto &current = Order();
		const auto state = current.BeginFilter();
		for (const auto filter : current.GetPermutation()) {
			if (kept == 0) {
				break;
			}
			step(filter);
		}
		current.EndFilter(state);
		return kept;
	}

	vector<idx_t> columns;
	vector<unique_ptr<TableFilterState>> states;
	AdaptiveFilter &Order();

	optional_ptr<const TableFilterSet> filter_set;
	unique_ptr<AdaptiveFilter> own_order;
	optional_ptr<AdaptiveFilter> order;
	vector<idx_t> decoded;
	SelectionVector passed;
	SelectionVector rows;
};

} // namespace duckdb
