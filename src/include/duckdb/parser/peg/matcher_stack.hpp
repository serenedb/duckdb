//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/peg/matcher_stack.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/parser/peg/matcher.hpp"

namespace duckdb {

struct MatchStackFrame;

class MatchStack {
public:
	static constexpr idx_t MAX_RECURSION_DEPTH = 1024;

	MatchStack();
	~MatchStack();

	MatcherResult Execute(MatchInput input);

private:
	MatcherResult Match(MatchInput input, idx_t depth);
	template <class FRAME>
	MatcherResult RunFrame(FRAME &frame, idx_t depth);
	optional<MatcherResult> MatchWithoutFrame(MatchInput child, bool checked);
	MatcherResult ExecuteOnHeap(MatchInput input);
	MatcherResult ExecuteFrames();
	MatcherResult ExecuteAtomicMatcher(MatchInput input);
	optional<MatcherResult> PushFrame(MatchInput input);
	void DestroyTopFrame();
	void Clear();

private:
	optional_ptr<MatchStackFrame> top;
};

} // namespace duckdb
