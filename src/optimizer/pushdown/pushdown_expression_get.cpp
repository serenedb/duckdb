#include "duckdb/optimizer/constant_propagation.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"

namespace duckdb {

unique_ptr<LogicalOperator> FilterPushdown::PushdownExpressionGet(unique_ptr<LogicalOperator> op) {
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_EXPRESSION_GET);
	vector<unique_ptr<Expression>> expressions;
	for (auto &filter : filters) {
		expressions.push_back(std::move(filter->filter));
	}
	filters.clear();
	ConstantPropagation(GetContext()).RewriteFilters(*op, expressions);
	for (auto &expression : expressions) {
		if (AddFilter(std::move(expression)) == FilterResult::UNSATISFIABLE) {
			return make_uniq<LogicalEmptyResult>(std::move(op));
		}
	}
	GenerateFilters();
	return FinishPushdown(std::move(op));
}

} // namespace duckdb
