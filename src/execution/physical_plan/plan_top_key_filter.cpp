#include "duckdb/execution/operator/filter/physical_top_key_filter.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalTopKeyFilter &op) {
	D_ASSERT(op.children.size() == 1);
	auto &plan = CreatePlanRecursive(*op.children[0]);
	auto &filter = Make<PhysicalTopKeyFilter>(op.types, std::move(op.orders), op.limit, op.mode,
	                                          std::move(op.dynamic_filter), op.estimated_cardinality)
	                   .Cast<PhysicalTopKeyFilter>();
	filter.children.push_back(plan);
	if (op.mode == TopKeyFilterMode::CHECK) {
		D_ASSERT(plan.children.size() == 1);
		reference<PhysicalOperator> input = plan.children[0];
		while (input.get().type == PhysicalOperatorType::PROJECTION) {
			input = input.get().children[0];
		}
		if (input.get().type != PhysicalOperatorType::TOP_KEY_FILTER ||
		    input.get().Cast<PhysicalTopKeyFilter>().mode != TopKeyFilterMode::BOUND) {
			throw InternalException("Top key filter check without a bound below its aggregate");
		}
		filter.boundary = input.get().Cast<PhysicalTopKeyFilter>().boundary;
	}
	return filter;
}

} // namespace duckdb
