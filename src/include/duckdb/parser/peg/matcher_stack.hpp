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
	MatchStack();
	~MatchStack();

	MatcherResult Execute(MatchInput input);

private:
	static constexpr idx_t INITIAL_FRAME_CAPACITY = 64;

	MatcherResult ExecuteFrames();
	MatcherResult ExecuteAtomicMatcher(MatchInput input);
	optional<MatcherResult> PushFrame(MatchInput input);
	void DestroyTopFrame();
	void Clear();

private:
	vector<MatchStackFrame *> frames;
};

} // namespace duckdb
