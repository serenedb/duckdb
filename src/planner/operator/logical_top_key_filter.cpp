#include "duckdb/planner/operator/logical_top_key_filter.hpp"

namespace duckdb {

LogicalTopKeyFilter::LogicalTopKeyFilter(vector<BoundOrderByNode> orders, idx_t limit, TopKeyFilterMode mode)
    : LogicalOperator(LogicalOperatorType::LOGICAL_TOP_KEY_FILTER), orders(std::move(orders)), limit(limit),
      mode(mode) {
}

LogicalTopKeyFilter::~LogicalTopKeyFilter() {
}

InsertionOrderPreservingMap<string> LogicalTopKeyFilter::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	string keys;
	for (idx_t i = 0; i < orders.size(); i++) {
		if (i > 0) {
			keys += "\n";
		}
		keys += mode == TopKeyFilterMode::ADMIT ? orders[i].expression->ToString() : orders[i].ToString();
	}
	result["Keys"] = keys;
	result["Limit"] = to_string(limit);
	if (mode == TopKeyFilterMode::CHECK) {
		result["Mode"] = "Check";
	} else if (mode == TopKeyFilterMode::ADMIT) {
		result["Mode"] = "Admit";
	} else if (mode == TopKeyFilterMode::ORDERED_ADMIT) {
		result["Mode"] = "Ordered Admit";
	}
	SetParamsEstimatedCardinality(result);
	return result;
}

} // namespace duckdb
