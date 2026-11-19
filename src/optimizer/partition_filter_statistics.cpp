#include "duckdb/optimizer/partition_filter_statistics.hpp"

#include "duckdb/function/partition_stats.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

PartitionFilterStatistics::PartitionFilterStatistics(const Expression &expression, const LogicalGet &get,
                                                     array_ptr<const ProjectionIndex> columns)
    : expression(expression), inputs(columns.size()) {
	for (auto column : columns) {
		if (!column.IsValid() || column.GetIndex() >= get.GetColumnIds().size()) {
			throw InternalException("Table filter column is out of range");
		}
	}
	ExpressionIterator::VisitExpression<BoundReferenceExpression>(
	    expression, [&](const BoundReferenceExpression &reference) {
		    const auto index = reference.Index();
		    if (index >= columns.size()) {
			    throw InternalException("Table filter reference does not match its scan inputs");
		    }
		    const auto &column = get.GetColumnIndex(columns[index]);
		    // Collation is applied by the bound expression, not by the raw scan input.
		    if (reference.GetReturnType() != get.GetColumnType(column)) {
			    throw InternalException("Table filter input type does not match its scan column");
		    }
		    auto &input = inputs[index];
		    if (input.type.id() != LogicalTypeId::INVALID) {
			    return;
		    }
		    input.type = reference.GetReturnType();
		    StorageIndex storage;
		    if (get.TryGetStorageIndex(column, storage)) {
			    input.storage_column = std::move(storage);
		    }
	    });
}

optionally_owned_ptr<const BaseStatistics>
PartitionFilterStatistics::GetStatistics(PartitionRowGroup &partition, const Input &input, MinMaxPolicy policy) const {
	if (!input.storage_column ||
	    (policy == MinMaxPolicy::REQUIRE_EXACT && !partition.MinMaxIsExact(*input.storage_column))) {
		return {};
	}
	auto stats = partition.GetColumnStatistics(*input.storage_column);
	if (!stats || stats->GetType() != input.type) {
		return {};
	}
	return stats;
}

FilterPropagateResult PartitionFilterStatistics::CheckRows(ClientContext &context, PartitionRowGroup &partition,
                                                           MinMaxPolicy policy) const {
	if (inputs.size() == 1) {
		auto stats = GetStatistics(partition, inputs[0], policy);
		if (stats) {
			return ExpressionFilter::CheckRowStatistics(context, expression, *stats);
		}
		return ExpressionFilter::CheckRowStatistics(context, expression, vector<optional_ptr<const BaseStatistics>>(1));
	}
	vector<optionally_owned_ptr<const BaseStatistics>> partition_stats;
	vector<optional_ptr<const BaseStatistics>> input_stats;
	for (auto &input : inputs) {
		partition_stats.push_back(GetStatistics(partition, input, policy));
		input_stats.push_back(partition_stats.back().get());
	}
	return ExpressionFilter::CheckRowStatistics(context, expression, input_stats);
}

} // namespace duckdb
