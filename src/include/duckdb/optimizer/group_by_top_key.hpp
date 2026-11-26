//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/group_by_top_key.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/bound_query_node.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"

namespace duckdb {

class LogicalAggregate;
class Optimizer;

//! Bounds the input of a grouped aggregate whose Top-N orders by a prefix of the group keys:
//!
//!   TOP_N(n, ORDER BY k1 [, k2 ..] [, agg ..])        TOP_N(..)
//!     PROJECTION*                                       PROJECTION*
//!       AGGREGATE(k1 .. km; aggs)              ==>        AGGREGATE(k1 .. km; aggs)
//!         <input>                                           TOP_KEY_FILTER(n, keys: k1 [, k2 ..])
//!                                                             <input>      (+ a dynamic filter on k1 in the scans)
//!
//! The filter keeps the n smallest distinct key tuples seen so far and removes rows that sort after the largest of
//! them. That bound is never smaller than the n-th smallest distinct key tuple of the whole input, so every group that
//! the Top-N can return still receives all of its rows and its aggregates are exact. The filter is conservative: it
//! may pass rows of other groups (see LogicalTopKeyFilter), so the aggregate can still produce more than n groups,
//! some of them incomplete, and the Top-N stays in the plan to pick the result. A prefix of the ORDER BY suffices
//! because the order is lexicographic. An ORDER BY of keys only gets the other group keys as tie-breakers, in the
//! Top-N and in the filter, so that the filter keeps the n smallest groups instead of every group of the n smallest
//! keys.
//!
//! The filter computes a key for every input row, the Top-N for one row of a group. A key therefore has to be a group
//! key (through projections that preserve the order), or an expression over group keys that has the same value for all
//! rows of a group: one that cannot throw and only reads group keys whose equal values cannot be told apart (not
//! FLOAT / DOUBLE, where -0.0 = 0.0). Key types whose sort keys do not agree with their comparison are declined.
//!
//! The groups after the bound can be incomplete until the Top-N drops them. If a projection between the Top-N and the
//! aggregate or an expression of the ORDER BY can throw, a second filter in the CHECK mode sits directly above the
//! aggregate: it shares the bound, which is final once the aggregate has its input, and drops the groups after it, so
//! that only complete groups reach the projections. An aggregate function that can throw finalizes the incomplete
//! groups before any filter above it can drop them: instead of the BOUND, a filter in the ORDERED_ADMIT mode admits
//! whole groups, if the estimated groups exceed n. A key tuple is admitted while fewer than n are, or if it sorts
//! before the n-th smallest admitted one, and is rejected for good otherwise, so no group is partial and no tuple of
//! the result is rejected. Once a tuple is rejected, the largest admitted first key no longer rises: it is the dynamic
//! filter, if the scans take one, and they read the row groups in the order of the key. The admission costs a hash
//! lookup per row instead of a comparison, so the BOUND stays wherever it applies.
//!
//! A LIMIT without an ORDER BY over a grouped aggregate may return any n groups, so that the aggregate only has to
//! aggregate n of them. The LIMIT is turned into a Top-N on a group key, ordered towards its end that fewer row groups
//! reach, and scans that can take a dynamic filter on that key read the row groups in that order:
//!
//!   LIMIT(n)                                 PROJECTION*
//!     PROJECTION*                   ==>        TOP_N(n, ORDER BY k [DESC])
//!       AGGREGATE(k1 .. km; aggs)                AGGREGATE(k1 .. km; aggs)
//!
//! Projections that are volatile or can throw stay below the LIMIT, over a Top-N of n + offset groups: above a Top-N
//! that replaces the LIMIT they would only see the rows that are returned. The Top-N keeps n groups per thread, so it
//! is bounded like the Top-N of an ORDER BY (TopNHeap::CanOptimize of the estimated groups). Beyond that bound, and
//! for an aggregate function that can throw (it must not see incomplete groups), a filter in the ADMIT mode below the
//! aggregate admits the first n distinct key tuples, once each, and passes all of their rows only, so the aggregate
//! builds n complete groups. Once n tuples are admitted, their largest first key is the dynamic filter. Without a
//! dynamic filter the admission costs a lookup per row: it is only used, within that bound as well, for an aggregate
//! function that can throw or if n is a small part of the estimated groups, and never if they do not exceed n. A
//! perfect hash aggregate updates a group for about what a comparison with a bound costs, and for less than that
//! lookup: without a dynamic filter it gets the Top-N within its bound, or no bound. A filter in an admission mode
//! passes every row once a thread has seen many rows per key of n before any key was rejected. A DISTINCT that the
//! LIMIT stops early (LIMITED_DISTINCT) is left to the LIMIT.
class GroupByTopKey {
public:
	explicit GroupByTopKey(Optimizer &optimizer);

	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> op);

private:
	//! A matched TOP_N -> PROJECTION* -> AGGREGATE chain
	struct TopKeyMatch {
		//! LIMIT + OFFSET: the number of distinct key tuples that pass
		idx_t limit = 0;
		//! The number of projections between the Top-N and the aggregate
		idx_t depth = 0;
		//! The keys of the ORDER BY prefix as expressions over the input of the aggregate
		vector<BoundOrderByNode> prefix;
		bool uncompress = true;
		bool admit = false;
		vector<BoundOrderByNode> check;
	};

private:
	//! LIMIT over a grouped aggregate -> Top-N over the aggregate, or whole groups admitted below it
	unique_ptr<LogicalOperator> BoundLimit(unique_ptr<LogicalOperator> op);
	void AdmitGroups(LogicalAggregate &aggregate, idx_t limit, optional_idx key_idx, OrderType end);
	void BoundTopN(LogicalOperator &op, bool order_scan);
	bool TryMatch(LogicalOperator &op, TopKeyMatch &match);
	static bool CheckKeys(const LogicalAggregate &aggregate, const LogicalOperator &above, TopKeyMatch &match);
	LogicalTopKeyFilter &PlaceBelow(LogicalAggregate &aggregate, vector<BoundOrderByNode> keys, idx_t limit,
	                                TopKeyFilterMode mode, bool uncompress);
	void PushScanFilter(LogicalTopKeyFilter &filter, bool order_scan);
	static LogicalTopKeyFilter &PlaceFilter(unique_ptr<LogicalOperator> &input, vector<BoundOrderByNode> keys,
	                                        idx_t limit, TopKeyFilterMode mode);
	//! Computes the keys that are not columns of the input and the volatile expressions of the aggregate in a
	//! projection below the aggregate
	unique_ptr<LogicalOperator> MaterializeKeys(LogicalAggregate &aggregate, unique_ptr<LogicalOperator> input,
	                                            vector<BoundOrderByNode> &keys);

private:
	Optimizer &optimizer;
};

} // namespace duckdb
