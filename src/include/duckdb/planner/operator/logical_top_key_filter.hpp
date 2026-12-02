//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_top_key_filter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/bound_query_node.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {
struct DynamicFilterData;

enum class TopKeyFilterMode : uint8_t { BOUND = 0, CHECK = 1, ADMIT = 2, ORDERED_ADMIT = 3 };

//! LogicalTopKeyFilter is a streaming filter below a grouped aggregate whose Top-N orders by a prefix of the group
//! keys. It removes rows whose key tuple sorts after a bound that is known to be at or after the "limit"-th smallest
//! distinct key tuple of its input, so that the aggregate does not have to aggregate most of the groups that the
//! Top-N discards.//!
//! The pruning is conservative. The contract of the operator is:
//!   * it never removes a row of a group whose key tuple is among the "limit" smallest distinct key tuples of its
//!     input (the groups that the Top-N above the aggregate can return), and
//!   * it may pass any other row.
//! Its output is therefore a superset of the rows that are needed, not the rows of exactly "limit" distinct keys: rows
//! pass unfiltered while a thread warms up, while no bound has been published, while a thread works with an older
//! (larger) bound than the current one, after a thread has stopped filtering, and the bound of a thread is only as
//! small as the keys that it has seen itself. The aggregate above can receive rows of - and build - groups that are
//! not part of the result, with a part of their rows only. Only the Top-N above the aggregate decides the result: the
//! groups it returns are complete, and a group that is incomplete sorts after "limit" complete ones.
//! An optimizer that moves or copies this operator has to keep the Top-N on the same keys above it.
//! That is the BOUND mode. In the CHECK mode the operator sits directly above the aggregate and removes the groups
//! whose key tuple sorts after the final bound of the BOUND filter below it: every incomplete group, before the
//! projections and the Top-N evaluate it. In the ADMIT mode it sits below an aggregate under a LIMIT without an ORDER
//! BY and admits the first "limit" distinct key tuples that reach it: only their rows pass, so that every group of the
//! aggregate is complete. In the ORDERED_ADMIT mode it sits below the aggregate of a Top-N whose aggregate functions
//! can throw: a key tuple is admitted while fewer than "limit" are, or if it sorts before the "limit"-th smallest
//! admitted one, and is rejected for good otherwise, so that every group is complete and none of the "limit" smallest
//! is rejected. Once "limit" tuples are admitted in the ADMIT mode, or a tuple is rejected in the ORDERED_ADMIT mode,
//! the largest admitted first key is the bound of the dynamic filter, if any. Until then no tuple has been rejected:
//! once a thread has seen many rows per key of the limit, every row passes.
class LogicalTopKeyFilter : public LogicalOperator {
public:
	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_TOP_KEY_FILTER;

public:
	LogicalTopKeyFilter(vector<BoundOrderByNode> orders, idx_t limit, TopKeyFilterMode mode = TopKeyFilterMode::BOUND);
	~LogicalTopKeyFilter() override;

	//! The keys (expressions over the child) and their order
	vector<BoundOrderByNode> orders;
	//! The number of smallest distinct key tuples whose rows are guaranteed to pass (LIMIT + OFFSET). Not an upper
	//! bound of the number of distinct key tuples in the output.
	idx_t limit;
	TopKeyFilterMode mode;
	//! Dynamic table filter on the first key (if any)
	shared_ptr<DynamicFilterData> dynamic_filter;

public:
	vector<ColumnBinding> GetColumnBindings() override {
		return GetDerivedColumnBindings();
	}

	InsertionOrderPreservingMap<string> ParamsToString() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<LogicalOperator> Deserialize(Deserializer &deserializer);

protected:
	void ResolveTypes() override {
		types = children[0]->types;
	}
	optional_ptr<LogicalOperator> GetBindingChild() override {
		return children[0].get();
	}
};
} // namespace duckdb
