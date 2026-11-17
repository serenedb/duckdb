#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/common/exception.hpp"

#include <ranges>

namespace duckdb {

TableFilterSet::ConstTableFilterIteratorEntry::ConstTableFilterIteratorEntry(
    map<ProjectionIndex, unique_ptr<TableFilter>>::const_iterator it)
    : iterator(it) {
}

ProjectionIndex TableFilterSet::ConstTableFilterIteratorEntry::GetIndex() const {
	return iterator->first;
}

const TableFilter &TableFilterSet::ConstTableFilterIteratorEntry::Filter() const {
	return *iterator->second;
}

TableFilterSet::TableFilterIteratorEntry::TableFilterIteratorEntry(
    map<ProjectionIndex, unique_ptr<TableFilter>>::iterator it)
    : iterator(it) {
}

ProjectionIndex TableFilterSet::TableFilterIteratorEntry::GetIndex() const {
	return iterator->first;
}

TableFilter &TableFilterSet::TableFilterIteratorEntry::Filter() {
	return *iterator->second;
}

const TableFilter &TableFilterSet::TableFilterIteratorEntry::Filter() const {
	return *iterator->second;
}

unique_ptr<TableFilter> TableFilterSet::TableFilterIteratorEntry::TakeFilter() {
	return std::move(iterator->second);
}

bool TableFilterSet::HasFilters() const {
	return !filters.empty() || !multi_column_filters.empty();
}
idx_t TableFilterSet::ColumnFilterCount() const {
	return filters.size();
}
bool TableFilterSet::HasMultiColumnFilters() const {
	return !multi_column_filters.empty();
}
bool TableFilterSet::HasFilter(ProjectionIndex col_idx) const {
	return filters.find(col_idx) != filters.end();
}

const TableFilter &TableFilterSet::GetFilterByColumnIndex(ProjectionIndex col_idx) const {
	auto filter = TryGetFilterByColumnIndex(col_idx);
	if (!filter) {
		throw InternalException("Table filter set does not have a filter for column idx %d", col_idx);
	}
	return *filter;
}

optional_ptr<const TableFilter> TableFilterSet::TryGetFilterByColumnIndex(ProjectionIndex col_idx) const {
	if (!col_idx.IsValid()) {
		throw InternalException("TableFilterSet::TryGetFilterByColumnIndex called with invalid column index");
	}
	auto entry = filters.find(col_idx);
	if (entry == filters.end()) {
		return nullptr;
	}
	return *entry->second;
}

TableFilter &TableFilterSet::GetFilterByColumnIndexMutable(ProjectionIndex col_idx) {
	auto filter = TryGetFilterByColumnIndexMutable(col_idx);
	if (!filter) {
		throw InternalException("Table filter set does not have a filter for column idx %d", col_idx);
	}
	return *filter;
}

optional_ptr<TableFilter> TableFilterSet::TryGetFilterByColumnIndexMutable(ProjectionIndex col_idx) {
	auto entry = filters.find(col_idx);
	if (entry == filters.end()) {
		return nullptr;
	}
	return *entry->second;
}

void TableFilterSet::RemoveFilterByColumnIndex(ProjectionIndex col_idx) {
	filters.erase(col_idx);
}

void TableFilterSet::SetFilterByColumnIndex(ProjectionIndex col_idx, unique_ptr<TableFilter> filter) {
	if (filter->filter_type == TableFilterType::EXPRESSION_FILTER &&
	    !filter->Cast<ExpressionFilter>().column_indexes.empty()) {
		throw InternalException("Cannot set a multi-column filter as a single-column filter");
	}
	filters[col_idx] = std::move(filter);
}

void TableFilterSet::ClearFilters() {
	filters.clear();
	multi_column_filters.clear();
}

bool TableFilterSet::Equals(TableFilterSet &other) {
	if (filters.size() != other.filters.size() || multi_column_filters.size() != other.multi_column_filters.size()) {
		return false;
	}
	for (auto &entry : filters) {
		auto other_entry = other.filters.find(entry.first);
		if (other_entry == other.filters.end()) {
			return false;
		}
		if (!entry.second->Cast<ExpressionFilter>().Equals(other_entry->second->Cast<ExpressionFilter>())) {
			return false;
		}
	}
	for (idx_t filter_idx = 0; filter_idx < multi_column_filters.size(); ++filter_idx) {
		const auto &filter =
		    ExpressionFilter::GetExpressionFilter(*multi_column_filters[filter_idx], "TableFilterSet::Equals");
		const auto &other_filter =
		    ExpressionFilter::GetExpressionFilter(*other.multi_column_filters[filter_idx], "TableFilterSet::Equals");
		if (!filter.Equals(other_filter)) {
			return false;
		}
	}
	return true;
}

bool TableFilterSet::Equals(TableFilterSet *left, TableFilterSet *right) {
	if (left == right) {
		return true;
	}
	if (!left || !right) {
		return false;
	}
	return left->Equals(*right);
}

unique_ptr<TableFilterSet> TableFilterSet::Copy() const {
	auto copy = make_uniq<TableFilterSet>();
	for (auto &it : filters) {
		copy->filters.emplace(it.first, it.second->Cast<ExpressionFilter>().Copy());
	}
	for (const auto &filter : multi_column_filters) {
		copy->multi_column_filters.push_back(
		    ExpressionFilter::GetExpressionFilter(*filter, "TableFilterSet::Copy").Copy());
	}
	return copy;
}

static bool IsConjunctionAnd(const Expression &expr) {
	return expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
}

void TableFilterSet::PushFilter(ProjectionIndex col_idx, unique_ptr<TableFilter> filter) {
	if (!col_idx.IsValid()) {
		throw InternalException("Cannot push a filter over an invalid ProjectionIndex");
	}
	auto &new_filter = ExpressionFilter::GetExpressionFilter(*filter, "TableFilterSet::PushFilter");
	if (!new_filter.column_indexes.empty()) {
		throw InternalException("Cannot push a multi-column filter as a single-column filter");
	}
	auto entry = filters.find(col_idx);
	if (entry == filters.end()) {
		// no filter yet: push the filter directly
		filters[col_idx] = std::move(filter);
		return;
	}
	// there is already a filter: AND it together
	auto &existing = ExpressionFilter::GetExpressionFilter(*entry->second, "TableFilterSet::PushFilter");
	if (IsConjunctionAnd(*existing.expr)) {
		auto &children = existing.expr->Cast<BoundConjunctionExpression>().GetChildrenMutable();
		if (IsConjunctionAnd(*new_filter.expr)) {
			children.append_range(new_filter.expr->Cast<BoundConjunctionExpression>().GetChildrenMutable() |
			                      std::views::as_rvalue);
		} else {
			children.push_back(std::move(new_filter.expr));
		}
		return;
	}
	if (IsConjunctionAnd(*new_filter.expr)) {
		new_filter.expr->Cast<BoundConjunctionExpression>().GetChildrenMutable().push_back(std::move(existing.expr));
		entry->second = std::move(filter);
		return;
	}
	entry->second = make_uniq<ExpressionFilter>(make_uniq<BoundConjunctionExpression>(
	    ExpressionType::CONJUNCTION_AND, std::move(existing.expr), std::move(new_filter.expr)));
}

void TableFilterSet::PushMultiColumnFilter(unique_ptr<TableFilter> filter) {
	auto &expression_filter = ExpressionFilter::GetExpressionFilter(*filter, "TableFilterSet::PushMultiColumnFilter");
	if (!expression_filter.expr || expression_filter.column_indexes.size() < 2) {
		throw InternalException("Multi-column filter must reference at least two columns");
	}
	if (!ExpressionFilter::IsRootNonSelectivityOptionalFilter(expression_filter)) {
		throw InternalException("Multi-column pruning filters must be optional filters");
	}
	for (const auto &column_index : expression_filter.column_indexes) {
		if (!column_index.IsValid()) {
			throw InternalException("Cannot push a multi-column filter over an invalid ProjectionIndex");
		}
	}
	// Visible references address the declared scan inputs; the optional predicate has its own argument positions.
	ExpressionIterator::EnumerateExpression(expression_filter.expr, [&](const Expression &expression) {
		if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF ||
		    (expression.GetExpressionClass() == ExpressionClass::BOUND_REF &&
		     expression.Cast<BoundReferenceExpression>().Index() >= expression_filter.column_indexes.size())) {
			throw InternalException("Multi-column filter reference does not match its scan inputs");
		}
	});
	for (const auto &existing_filter : multi_column_filters) {
		if (ExpressionFilter::GetExpressionFilter(*existing_filter, "TableFilterSet::PushMultiColumnFilter")
		        .Equals(expression_filter)) {
			return;
		}
	}
	multi_column_filters.push_back(std::move(filter));
}

const vector<unique_ptr<TableFilter>> &TableFilterSet::GetMultiColumnFilters() const {
	return multi_column_filters;
}

void TableFilterSet::VisitFilters(
    const std::function<void(const TableFilter &, array_ptr<const ProjectionIndex>)> &callback) const {
	for (const auto &entry : filters) {
		callback(*entry.second, array_ptr<const ProjectionIndex>(&entry.first, 1));
	}
	for (const auto &filter : multi_column_filters) {
		const auto &expression_filter = ExpressionFilter::GetExpressionFilter(*filter, "TableFilterSet::VisitFilters");
		callback(*filter, array_ptr<const ProjectionIndex>(expression_filter.column_indexes.data(),
		                                                   expression_filter.column_indexes.size()));
	}
}

void TableFilterSet::VisitColumns(const std::function<void(ProjectionIndex)> &callback) const {
	VisitFilters([&](const TableFilter &, array_ptr<const ProjectionIndex> columns) {
		for (const auto &column : columns) {
			callback(column);
		}
	});
}

void TableFilterSet::RemapColumns(const std::function<ProjectionIndex(ProjectionIndex)> &remap) {
	TableFilterSet result;
	for (auto &entry : filters) {
		result.PushFilter(remap(entry.first), std::move(entry.second));
	}
	for (auto &filter : multi_column_filters) {
		auto &expression_filter = ExpressionFilter::GetExpressionFilter(*filter, "TableFilterSet::RemapColumns");
		for (auto &column : expression_filter.column_indexes) {
			column = remap(column);
		}
		result.PushMultiColumnFilter(std::move(filter));
	}
	*this = std::move(result);
}

vector<shared_ptr<DynamicTableFilterSet>> DynamicTableFilterSet::AddDisjunction(ProjectionIndex column,
                                                                                idx_t alternative_count) {
	D_ASSERT(alternative_count > 1);
	FilterDisjunction disjunction {column, {}};
	for (idx_t i = 0; i < alternative_count; i++) {
		disjunction.alternatives.push_back(make_shared_ptr<DynamicTableFilterSet>());
	}
	disjunctions.push_back(std::move(disjunction));
	return disjunctions.back().alternatives;
}

vector<reference<DynamicTableFilterSet>> DynamicTableFilterSet::GetDisjunctionFilters() const {
	vector<reference<DynamicTableFilterSet>> result;
	for (auto &disjunction : disjunctions) {
		for (auto &alternative : disjunction.alternatives) {
			result.push_back(*alternative);
		}
	}
	return result;
}

unique_ptr<Expression> DynamicTableFilterSet::CopyColumnFilter(ProjectionIndex column) const {
	lock_guard<mutex> l(lock);
	auto conjunction = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
	for (auto &entry : filters) {
		auto filter = entry.second->TryGetFilterByColumnIndex(column);
		if (filter) {
			conjunction->GetChildrenMutable().push_back(filter->Cast<ExpressionFilter>().expr->Copy());
		}
	}
	if (conjunction->GetChildren().empty()) {
		return nullptr;
	}
	if (conjunction->GetChildren().size() == 1) {
		return std::move(conjunction->GetChildrenMutable()[0]);
	}
	return std::move(conjunction);
}

void DynamicTableFilterSet::ClearFilters(const PhysicalOperator &op) {
	lock_guard<mutex> l(lock);
	filters.erase(op);
}

void DynamicTableFilterSet::PushFilter(const PhysicalOperator &op, ProjectionIndex column_index,
                                       unique_ptr<TableFilter> filter) {
	lock_guard<mutex> l(lock);
	auto entry = filters.find(op);
	optional_ptr<TableFilterSet> filter_ptr;
	if (entry == filters.end()) {
		auto filter_set = make_uniq<TableFilterSet>();
		filter_ptr = filter_set.get();
		filters[op] = std::move(filter_set);
	} else {
		filter_ptr = entry->second.get();
	}
	filter_ptr->PushFilter(column_index, std::move(filter));
}

bool DynamicTableFilterSet::HasFilters() const {
	lock_guard<mutex> l(lock);
	if (!filters.empty()) {
		return true;
	}
	for (auto &disjunction : disjunctions) {
		bool complete = true;
		for (auto &alternative : disjunction.alternatives) {
			complete &= alternative->HasFilters();
		}
		if (complete) {
			return true;
		}
	}
	return false;
}

unique_ptr<TableFilterSet>
DynamicTableFilterSet::GetFinalTableFilters(const PhysicalTableScan &scan,
                                            optional_ptr<TableFilterSet> existing_filters) const {
	lock_guard<mutex> l(lock);
	auto result = existing_filters ? existing_filters->Copy() : make_uniq<TableFilterSet>();
	for (auto &entry : filters) {
		for (auto &filter_entry : entry.second->ColumnFilters()) {
			result->PushFilter(filter_entry.GetIndex(), filter_entry.Filter().Cast<ExpressionFilter>().Copy());
		}
	}
	for (auto &group : disjunctions) {
		auto disjunction = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR);
		bool complete = true;
		for (auto &alternative : group.alternatives) {
			auto expression = alternative->CopyColumnFilter(group.column);
			if (!expression) {
				complete = false;
				break;
			}
			disjunction->GetChildrenMutable().push_back(std::move(expression));
		}
		if (complete) {
			result->PushFilter(group.column, make_uniq<ExpressionFilter>(std::move(disjunction)));
		}
	}
	if (!result->HasFilters()) {
		return nullptr;
	}
	// Work only on this execution's copy. Contradictions can safely retain their original scan predicates.
	result->Finalize();
	return result;
}

} // namespace duckdb
