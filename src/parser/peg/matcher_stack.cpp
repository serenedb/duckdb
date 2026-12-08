#include "duckdb/parser/peg/matcher_stack.hpp"
#include "duckdb/common/likely.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/common/stack_depth.hpp"
#include "duckdb/parser/peg/matcher/list_matcher.hpp"
#include "duckdb/parser/peg/matcher/choice_matcher.hpp"
#include "duckdb/parser/peg/matcher/optional_matcher.hpp"
#include "duckdb/parser/peg/matcher/repeat_matcher.hpp"

namespace duckdb {

struct PackratMatchState {
	static bool IsEnabled(const Matcher &matcher, const MatchState &state) {
		return state.context.packrat_cache && matcher.GetPackratSlot().IsValid();
	}

	optional<MatcherResult> TryLoadCachedResult(const Matcher &matcher, MatchState &state);
	void StoreResult(const Matcher &matcher, MatchState &state, const MatcherResult &result) const;

private:
	optional_idx token_index_before;
	idx_t max_token_index_before = 0;
};

struct MatchStackFrame {
	MatchStackFrame(MatcherType kind_p, MatchInput input, ArenaAllocator::Position mark_p,
	                const PackratMatchState &packrat_p)
	    : kind(kind_p), input_matcher(input.matcher), state(input.state), mark(mark_p), packrat(packrat_p) {
	}
	MatcherType kind;
	const Matcher &input_matcher;
	MatchState &state;
	ArenaAllocator::Position mark;
	PackratMatchState packrat;
	optional_ptr<MatchStackFrame> parent;
};
namespace {

//! What the driver does after stepping a list frame
enum class ListStep : uint8_t {
	//! a child to match is in `next`
	DISPATCH_CHILD,
	//! the frame switched to another list (a choice region entered or resumed): step it again
	RESUME,
	//! the leading choice produced the first child result: continue with the children
	CHILDREN,
	//! every child of the current member matched
	MEMBER_MATCHED,
	//! `completed` holds the list's result
	COMPLETE
};

static idx_t FindChoiceChild(const ChoiceMatcher &matcher, MatchState &state, idx_t index, bool single_child) {
	if (!single_child && state.BuildParseResult()) {
		while (index < matcher.matchers.size()) {
			auto &child = matcher.matchers[index].get();
			if (child.IsAtomic() || child.first_set.MightMatch(state)) {
				break;
			}
			index++;
		}
	}
	return index;
}

//! An optional that matched nothing carries no rule, name or position, so every anonymous optional shares one
//! immutable result; an optional with a rule of its own still gets a result naming that rule
static MatcherResult MakeEmptyOptionalResult(MatchState &state) {
	if (!state.BuildParseResult()) {
		return MatcherResult::Success();
	}
	if (state.rule) {
		return state.AllocateParseResult<OptionalParseResult>();
	}
	static NoDestructor<OptionalParseResult> shared_empty;
	return MatcherResult::Success(shared_empty.Get());
}

static MatcherResult MakeChoiceResult(const ChoiceMatcher &matcher, MatchState &state, const MatcherResult &child,
                                      idx_t index, optional_idx start_offset) {
	if (!child.HasParseResult()) {
		return MatcherResult::Success();
	}
	if (matcher.IsCollapsible() && child.GetParseResult()->GetRule()) {
		return child;
	}
	return state.AllocateParseResult<ChoiceParseResult>(*child.GetParseResult(), index, start_offset);
}

class ListMatchFrame final : public MatchStackFrame {
public:
	struct PendingList {
		PendingList(const ListMatcher &matcher, optional_ptr<PendingList> parent) : matcher(matcher), parent(parent) {
		}

		const ListMatcher &matcher;
		optional_ptr<PendingList> parent;
	};

	struct PendingChoice {
		PendingChoice(const ListMatcher &matcher, optional_ptr<PendingList> lists, optional_ptr<PendingChoice> parent,
		              idx_t index, bool single, ArenaAllocator::Position mark)
		    : matcher(matcher), lists(lists), parent(parent), index(index), single(single), mark(mark) {
		}

		const ListMatcher &matcher;
		optional_ptr<PendingList> lists;
		optional_ptr<PendingChoice> parent;
		idx_t index;
		bool single;
		ArenaAllocator::Position mark;
	};

public:
	ListMatchFrame(const ListMatcher &matcher_p, MatchState &state_p, ArenaAllocator::Position mark,
	               const PackratMatchState &packrat)
	    : MatchStackFrame(MatcherType::LIST, {matcher_p, state_p}, mark, packrat), matcher(matcher_p),
	      list_state(state_p) {
		saved_suggestion_size = SuppressSuggestions(matcher_p) ? list_state.context.suggestions.size() : 0;
		auto current = list_state.token_iterator.Current();
		if (current) {
			start_offset = optional_idx(current->offset);
		}
		InitializeListChain();
	}

public:
	void InitializeListChain() {
		auto current = list_state.token_iterator.Current();
		if (state.BuildParseResult() && (!current || current->type != TokenType::END_OF_INPUT_AUTOCOMPLETE)) {
			while (true) {
				auto chain = matcher.get().GetPreparedChain();
				if (chain && matcher.get().GetPreparedChainIndex() + 1 < chain->lists.size() &&
				    (!chain->has_optional_prefix || !chain->prefix_first_set.MightMatch(list_state))) {
					// the dispatched list's lookahead covers its chain members, which fail on entry otherwise
					pending = state.context.process_allocator.Make<PendingList>(matcher.get(), pending);
					matcher = chain->lists.back().get();
					continue;
				}

				auto child = matcher.get().GetChainChild();
				if (child && matcher.get().GetChainChildIndex() != 0 &&
				    matcher.get().matchers[0].get().Cast<OptionalMatcher>().GetChildMatcher().first_set.MightMatch(
				        list_state)) {
					break;
				}
				if (!child) {
					break;
				}
				pending = state.context.process_allocator.Make<PendingList>(matcher.get(), pending);
				matcher = *child;
			}
		}
	}

	bool HasPendingParent() const {
		return pending || choice_regions;
	}

	void EnterChoiceList(const ListMatcher &child) {
		D_ASSERT(first_choice && !child.IsPackratMemoized() && !child.suppress_suggestions);
		D_ASSERT(child_index == 0 && result_count == 0 && !results);
		D_ASSERT(list_state.token_iterator.Position() == state.token_iterator.Position());
		auto &arena = state.context.process_allocator;
		auto mark = arena.GetPosition();
		choice_regions =
		    arena.Make<PendingChoice>(matcher.get(), pending, choice_regions, choice_index, single_choice, mark);
		matcher = child;
		pending = nullptr;
		first_choice = nullptr;
		awaiting_child = false;
		list_state.added_suggestions = nullptr;
		list_state.rule = child.GetRule();
		InitializeListChain();
		InitializeFirstChoice();
	}

	void ResumeChoiceList() {
		D_ASSERT(choice_regions);
		// All ancestors entered before consuming their first child, so they share the frame's entry cursor.
		auto region = *choice_regions;
		matcher = region.matcher;
		pending = region.lists;
		choice_regions = region.parent;
		first_choice = matcher.get().GetFirstChoice();
		choice_index = region.index;
		single_choice = region.single;
		results = nullptr;
		result_count = 0;
		child_index = 0;
		awaiting_child = true;
		list_state.added_suggestions = nullptr;
		state.context.process_allocator.Rewind(region.mark);
	}

	void InitializeFirstChoice() {
		auto choice = matcher.get().GetFirstChoice();
		auto current = list_state.token_iterator.Current();
		if (!choice || !state.BuildParseResult() ||
		    (current && current->type == TokenType::END_OF_INPUT_AUTOCOMPLETE)) {
			return;
		}
		first_choice = choice;
		list_state.rule = choice->GetRule();
		auto selected = choice->SelectChild(list_state);
		single_choice = selected.IsValid();
		choice_index = single_choice ? selected.GetIndex() : 0;
	}

	static bool IsEmptyOptional(ParseResult &result) {
		return result.type == ParseResultType::OPTIONAL && !result.Cast<OptionalParseResult>().HasResult();
	}

	//! Return the first child directly when either a whole prepared group or this list has no remaining value.
	bool TryCollapseEmptyTail(ParseResult &first_result) {
		if (!matcher.get().IsCollapsible() || !state.BuildParseResult() || !first_result.GetRule() ||
		    IsEmptyOptional(first_result)) {
			return false;
		}
		auto current = list_state.token_iterator.Current();
		if (current && current->type == TokenType::END_OF_INPUT_AUTOCOMPLETE) {
			return false;
		}

		// only the chain child's result can stand in for the rule: a present prefix's result never does
		if (matcher.get().GetChainChild() && child_index != matcher.get().GetChainChildIndex()) {
			return false;
		}
		if (child_index != 0) {
			// Resuming a final child after its known-empty optional prefix. No prefix result was materialized.
			D_ASSERT(result_count == 0);
			return child_index + 1 == matcher.get().matchers.size();
		}
		auto chain = matcher.get().GetPreparedChain();
		if (chain && pending && pending->matcher.GetPreparedChain() == chain &&
		    (chain->tail_first_set.literals.empty() || !chain->tail_first_set.MightMatch(list_state))) {
			D_ASSERT(matcher.get().GetPreparedChainIndex() > pending->matcher.GetPreparedChainIndex());
			matcher = pending->matcher;
			pending = pending->parent;
			list_state.added_suggestions = nullptr;
			return true;
		}
		if (matcher.get().matchers.size() <= 1) {
			return false;
		}
		for (idx_t i = 1; i < matcher.get().matchers.size(); i++) {
			auto &child = matcher.get().matchers[i].get();
			if (child.Type() != MatcherType::OPTIONAL ||
			    child.Cast<OptionalMatcher>().GetChildMatcher().first_set.MightMatch(list_state)) {
				return false;
			}
		}
		return true;
	}

	//! Steps the leading choice: its alternative's result becomes the first child result
	ListStep StepFirstChoice(optional<MatcherResult> &child_result, optional<MatchInput> &next,
	                         MatcherResult &completed) {
		if (child_result) {
			awaiting_child = false;
			// Restore the choice's entry state after destroying the alternative's private state.
			list_state.added_suggestions = nullptr;
			list_state.rule = first_choice->GetRule();
			if (child_result->IsSuccess()) {
				child_result = MakeChoiceResult(*first_choice, list_state, *child_result, choice_index, start_offset);
				first_choice = nullptr;
				return ListStep::CHILDREN;
			}
			if (single_choice) {
				DiscardSuggestions();
				completed = MatcherResult::Failure();
				return ListStep::COMPLETE;
			}
			choice_index++;
			list_state.token_iterator.SetPosition(state.token_iterator);
			child_result.reset();
		}
		choice_index = FindChoiceChild(*first_choice, list_state, choice_index, single_choice);
		if (choice_index >= first_choice->matchers.size()) {
			DiscardSuggestions();
			completed = MatcherResult::Failure();
			return ListStep::COMPLETE;
		}
		auto &alternative = first_choice->matchers[choice_index].get();
		if (alternative.Type() == MatcherType::LIST && !alternative.IsPackratMemoized() &&
		    !alternative.Cast<ListMatcher>().suppress_suggestions &&
		    (!single_choice || alternative.first_set.MightMatch(list_state))) {
			EnterChoiceList(alternative.Cast<ListMatcher>());
			child_result.reset();
			return ListStep::RESUME;
		}
		awaiting_child = true;
		next.emplace(MatchInput {alternative, list_state});
		return ListStep::DISPATCH_CHILD;
	}

	//! Dispatches the next child of the current member; at the autocomplete cursor the member ends instead
	ListStep StepNextChild(optional<MatchInput> &next, MatcherResult &completed) {
		auto &current_matcher = matcher.get();
		while (child_index < current_matcher.matchers.size()) {
			auto &child_matcher = current_matcher.matchers[child_index].get();
			auto current = list_state.token_iterator.Current();
			bool at_autocomplete_cursor = current && current->type == TokenType::END_OF_INPUT_AUTOCOMPLETE;
			if (!at_autocomplete_cursor) {
				awaiting_child = true;
				next.emplace(MatchInput {child_matcher, list_state});
				return ListStep::DISPATCH_CHILD;
			}
			if (SuppressSuggestions(current_matcher)) {
				DiscardSuggestions();
				completed = MatcherResult::Failure();
				return ListStep::COMPLETE;
			}
			if (child_matcher.AddSuggestion(list_state) == SuggestionType::OPTIONAL) {
				child_index++;
				continue;
			}
			if (!HasPendingParent()) {
				state.token_iterator.SetPosition(list_state.token_iterator);
			}
			completed = MatcherResult::Failure();
			return ListStep::COMPLETE;
		}
		return ListStep::MEMBER_MATCHED;
	}

	//! Steps the children of the current member once: dispatches a child or completes the member
	ListStep StepMember(optional<MatcherResult> &child_result, optional<MatchInput> &next, MatcherResult &completed) {
		// a collapsed group tail moves the frame to the group's root first
		auto collapsed_tail = child_result && child_result->IsSuccess() && child_result->HasParseResult() &&
		                      result_count == 0 && TryCollapseEmptyTail(*child_result->GetParseResult());
		if (collapsed_tail) {
			D_ASSERT(result_count == 0);
			awaiting_child = false;
			if (!HasPendingParent()) {
				state.token_iterator.SetPosition(list_state.token_iterator);
			}
			DiscardSuggestions();
			child_result->GetParseResult()->collapsed = true;
			completed = *child_result;
			return ListStep::MEMBER_MATCHED;
		}
		if (child_result) {
			awaiting_child = false;
			if (!child_result->IsSuccess()) {
				DiscardSuggestions();
				completed = MatcherResult::Failure();
				return ListStep::COMPLETE;
			}
			if (child_result->HasParseResult()) {
				AppendResult(*child_result->GetParseResult());
			}
			child_index++;
		}
		auto step = StepNextChild(next, completed);
		if (step != ListStep::MEMBER_MATCHED) {
			return step;
		}
		if (!HasPendingParent()) {
			state.token_iterator.SetPosition(list_state.token_iterator);
		}
		completed = CompleteList();
		return ListStep::MEMBER_MATCHED;
	}

	//! A member completed: continue with the next member up, or with the group's root
	void ContinueWithPendingMember() {
		auto &current_matcher = matcher.get();
		list_state.rule = current_matcher.GetRule();
		list_state.added_suggestions = nullptr;
		auto chain = current_matcher.GetPreparedChain();
		if (chain && pending->matcher.GetPreparedChain() == chain) {
			D_ASSERT(current_matcher.GetPreparedChainIndex() > pending->matcher.GetPreparedChainIndex());
			matcher = chain->lists[current_matcher.GetPreparedChainIndex() - 1];
		} else {
			matcher = pending->matcher;
		}
		if (&matcher.get() == &pending->matcher) {
			pending = pending->parent;
		}
		// Completed inner lists retain their spans; ancestors need independent storage.
		results = nullptr;
		result_count = 0;
		child_index = matcher.get().GetChainChildIndex();
	}

	//! Steps the children of the current member and feeds completed members to their pending ancestors
	ListStep StepChildren(optional<MatcherResult> &child_result, optional<MatchInput> &next, MatcherResult &completed) {
		while (true) {
			auto step = StepMember(child_result, next, completed);
			if (step != ListStep::MEMBER_MATCHED) {
				return step;
			}
			if (!pending) {
				return ListStep::COMPLETE;
			}
			ContinueWithPendingMember();
			child_result = completed;
		}
	}

	bool Step(optional<MatcherResult> &child_result, optional<MatchInput> &next, MatcherResult &completed, bool &) {
		D_ASSERT(awaiting_child == child_result.has_value());
		auto step = ListStep::RESUME;
		while (step == ListStep::RESUME) {
			step = first_choice ? StepFirstChoice(child_result, next, completed) : ListStep::CHILDREN;
			if (step == ListStep::CHILDREN) {
				step = StepChildren(child_result, next, completed);
			}
			if (step == ListStep::COMPLETE && choice_regions) {
				// the alternative of a leading choice completed: the list continues with the choice's result
				ResumeChoiceList();
				child_result = completed;
				step = ListStep::RESUME;
			}
		}
		return step == ListStep::DISPATCH_CHILD;
	}

	void AppendResult(ParseResult &result) {
		if (!results) {
			results = state.context.allocator.AllocateChildren(matcher.get().matchers.size()).data();
		}
		D_ASSERT(result_count < matcher.get().matchers.size());
		new (results.get() + result_count) reference<ParseResult>(result);
		result_count++;
	}

	MatcherResult CompleteList() {
		auto &current_matcher = matcher.get();
		DiscardSuggestions();
		if (current_matcher.IsCollapsible()) {
			auto collapsible = FindCollapsibleResult();
			if (collapsible) {
				collapsible->collapsed = true;
				return MatcherResult::Success(collapsible);
			}
		}
		auto &result_state = HasPendingParent() ? list_state : state;
		if (HasPendingParent()) {
			result_state.rule = current_matcher.GetRule();
		}
		auto named_matcher = current_matcher.HasName() ? &current_matcher : nullptr;
		if (!results) {
			results = state.context.allocator.AllocateChildren(0).data();
		}
		return result_state.AllocateParseResult<ListParseResult>(
		    unsafe_array_ptr<reference<ParseResult>>(results.get(), result_count), named_matcher, start_offset);
	}

	//! The child that can stand in for this rule's own result, or nullptr when the rule has to build one
	optional_ptr<ParseResult> FindCollapsibleResult() const {
		optional_ptr<ParseResult> collapsible;
		for (idx_t i = 0; i < result_count; i++) {
			auto &child_result = results.get()[i].get();
			// an optional that matched nothing carries no value, so it does not stop the rule from collapsing
			if (IsEmptyOptional(child_result)) {
				continue;
			}

			// a second child with a result means the rule combines them rather than forwarding one of them
			if (collapsible) {
				return nullptr;
			}

			collapsible = child_result;
		}

		// only results that carry a rule of their own are collapsible into this one, since the result is
		// transformed by that rule
		if (collapsible && !collapsible->GetRule()) {
			return nullptr;
		}

		// null when no child produced a result, so a rule that matched empty still gets a result of its own
		return collapsible;
	}

	//! Rule-level suppression is ignored when suggestions are collected for a memoizable walk
	bool SuppressSuggestions(const ListMatcher &list_matcher) const {
		return list_matcher.suppress_suggestions && !list_state.context.memoizable_suggestions;
	}

	void DiscardSuggestions() {
		if (SuppressSuggestions(matcher.get())) {
			EraseSuggestions();
		}
	}

	DUCKDB_NOINLINE void EraseSuggestions() {
		if (list_state.context.suggestions.size() <= saved_suggestion_size) {
			return;
		}
		list_state.context.suggestions.erase(list_state.context.suggestions.begin() +
		                                         NumericCast<int64_t>(saved_suggestion_size),
		                                     list_state.context.suggestions.end());
	}

public:
	reference<const ListMatcher> matcher;
	MatchState list_state;
	//! Borrowed storage in the result arena, with at most one slot per grammar element.
	optional_ptr<reference<ParseResult>> results;
	idx_t result_count = 0;
	//! First-child ancestors share this cursor until their tails are reached.
	optional_ptr<PendingList> pending;
	//! Ordered-choice ancestors retain alternatives, but need no second cursor or result buffer.
	optional_ptr<PendingChoice> choice_regions;
	idx_t child_index = 0;
	idx_t saved_suggestion_size = 0;
	//! Before the first child commits, a prepared choice uses this list's speculative cursor.
	optional_ptr<const ChoiceMatcher> first_choice;
	idx_t choice_index = 0;
	bool single_choice = false;
	optional_idx start_offset;
	bool awaiting_child = false;
};
class ChoiceMatchFrame final : public MatchStackFrame {
public:
	ChoiceMatchFrame(const ChoiceMatcher &matcher_p, MatchState &state_p, ArenaAllocator::Position mark,
	                 const PackratMatchState &packrat)
	    : MatchStackFrame(MatcherType::CHOICE, {matcher_p, state_p}, mark, packrat), matcher(matcher_p) {
		auto selected = matcher.SelectChild(state);
		single_child = selected.IsValid();
		child_index = single_child ? selected.GetIndex() : 0;

		if (auto current = state.token_iterator.Current()) {
			start_offset = optional_idx(current->offset);
		}
	}

	bool Step(optional<MatcherResult> &child_result, optional<MatchInput> &next, MatcherResult &completed, bool &) {
		D_ASSERT(awaiting_child == child_result.has_value());
		if (child_result) {
			awaiting_child = false;
			if (!child_state) {
				throw InternalException("Choice matcher child state is missing");
			}
			if (child_result->IsSuccess()) {
				state.token_iterator.SetPosition(child_state->token_iterator);
				completed = MakeChoiceResult(matcher, state, *child_result, child_index, start_offset);
				return false;
			}
			if (single_child) {
				return false;
			}
			child_index++;
			child_state.reset();
		}
		child_index = FindChoiceChild(matcher, state, child_index, single_child);
		if (child_index >= matcher.matchers.size()) {
			return false;
		}
		child_state.emplace(state);
		awaiting_child = true;
		next.emplace(MatchInput {matcher.matchers[child_index].get(), *child_state});
		return true;
	}

public:
	const ChoiceMatcher &matcher;
	optional<MatchState> child_state;
	idx_t child_index = 0;
	bool single_child = false;
	optional_idx start_offset;
	bool awaiting_child = false;
};
class OptionalMatchFrame final : public MatchStackFrame {
public:
	OptionalMatchFrame(const OptionalMatcher &matcher_p, MatchState &state_p, ArenaAllocator::Position mark,
	                   const PackratMatchState &packrat)
	    : MatchStackFrame(MatcherType::OPTIONAL, {matcher_p, state_p}, mark, packrat), matcher(matcher_p),
	      child_state(state_p) {
		if (auto current = child_state.token_iterator.Current()) {
			start_offset = optional_idx(current->offset);
		}
	}

	bool Step(optional<MatcherResult> &child_result, optional<MatchInput> &next, MatcherResult &completed,
	          bool &child_checked) {
		D_ASSERT(awaiting_child == child_result.has_value());
		if (!child_result) {
			awaiting_child = true;
			next.emplace(MatchInput {matcher.GetChildMatcher(), child_state});
			// the optional's fast-empty test already tested the child's FIRST set
			child_checked = true;
			return true;
		}
		awaiting_child = false;
		if (!child_result->IsSuccess()) {
			completed = MakeEmptyOptionalResult(state);
			return false;
		}
		state.token_iterator.SetPosition(child_state.token_iterator);
		if (child_result->HasParseResult()) {
			completed = state.AllocateParseResult<OptionalParseResult>(child_result->GetParseResult(), start_offset);
		} else {
			completed = MatcherResult::Success();
		}
		return false;
	}

public:
	const OptionalMatcher &matcher;
	MatchState child_state;
	optional_idx start_offset;
	bool awaiting_child = false;
};
class RepeatMatchFrame final : public MatchStackFrame {
public:
	RepeatMatchFrame(const RepeatMatcher &matcher_p, MatchState &state_p, ArenaAllocator::Position mark,
	                 const PackratMatchState &packrat)
	    : RepeatMatchFrame(matcher_p, matcher_p, state_p, mark, packrat, false) {
	}
	//! A repetition inside an optional (zero or more) runs as one frame and produces the optional's result
	RepeatMatchFrame(const OptionalMatcher &optional, const RepeatMatcher &matcher_p, MatchState &state_p,
	                 ArenaAllocator::Position mark, const PackratMatchState &packrat)
	    : RepeatMatchFrame(optional, matcher_p, state_p, mark, packrat, true) {
	}

private:
	RepeatMatchFrame(const Matcher &input_matcher, const RepeatMatcher &matcher_p, MatchState &state_p,
	                 ArenaAllocator::Position mark, const PackratMatchState &packrat, bool optional_wrapper_p)
	    : MatchStackFrame(MatcherType::REPEAT, {input_matcher, state_p}, mark, packrat), matcher(matcher_p),
	      repeat_state(state_p), results(state_p.context.process_allocator), optional_wrapper(optional_wrapper_p) {
		if (auto current = repeat_state.token_iterator.Current()) {
			start_offset = optional_idx(current->offset);
		}
	}

public:
	//! The result of one or more repetitions
	MatcherResult CreateResult() {
		auto repeat =
		    state.AllocateParseResult<RepeatParseResult>(state.context.allocator.MakeChildren(results), start_offset);
		if (!optional_wrapper) {
			return repeat;
		}
		if (!repeat.HasParseResult()) {
			return MatcherResult::Success();
		}
		return state.AllocateParseResult<OptionalParseResult>(repeat.GetParseResult(), start_offset);
	}
	//! The result when the first repetition does not match
	MatcherResult NoMatch() {
		return optional_wrapper ? MakeEmptyOptionalResult(state) : MatcherResult::Failure();
	}

	bool Step(optional<MatcherResult> &child_result, optional<MatchInput> &next, MatcherResult &completed,
	          bool &child_checked) {
		D_ASSERT(awaiting_child == child_result.has_value());
		if (child_result) {
			awaiting_child = false;
			if (!child_result->IsSuccess()) {
				completed = matched_once ? CreateResult() : NoMatch();
				return false;
			}
			matched_once = true;
			if (child_result->HasParseResult()) {
				results.emplace_back(*child_result->GetParseResult());
			}
			state.token_iterator.SetPosition(repeat_state.token_iterator);
			auto current = repeat_state.token_iterator.Current();
			if (current && current->type == TokenType::END_OF_INPUT_AUTOCOMPLETE) {
				matcher.GetChildMatcher().AddSuggestion(state);
				completed = CreateResult();
				return false;
			}
		}
		awaiting_child = true;
		next.emplace(MatchInput {matcher.GetChildMatcher(), repeat_state});
		// the repetition's own test covers the first iteration
		child_checked = !matched_once;
		return true;
	}

public:
	const RepeatMatcher &matcher;
	MatchState repeat_state;
	arena_vector<reference<ParseResult>> results;
	bool matched_once = false;
	optional_idx start_offset;
	bool awaiting_child = false;
	//! the frame stands for the optional around the repetition
	bool optional_wrapper;
};

static_assert(std::is_trivially_destructible<ListMatchFrame>::value, "list frames are rewound, not destroyed");
static_assert(std::is_trivially_destructible<ChoiceMatchFrame>::value, "choice frames are rewound, not destroyed");
static_assert(std::is_trivially_destructible<OptionalMatchFrame>::value, "optional frames are rewound, not destroyed");

void DestroyFrame(MatchStackFrame &frame) {
	if (frame.kind == MatcherType::REPEAT) {
		static_cast<RepeatMatchFrame &>(frame).~RepeatMatchFrame();
	}
}

} // namespace

optional<MatcherResult> PackratMatchState::TryLoadCachedResult(const Matcher &matcher, MatchState &state) {
	D_ASSERT(IsEnabled(matcher, state));
	auto token_index = state.token_iterator.Position();
	auto cached_result = state.context.packrat_cache->Lookup(matcher.GetPackratSlot().GetIndex(), token_index);
	if (!cached_result) {
		token_index_before = token_index;
		max_token_index_before = state.GetMaxTokenIndex();
		return nullopt;
	}

	state.token_iterator.SetPosition(cached_result->token_index_after);
	state.context.max_token_index = MaxValue(state.context.max_token_index, cached_result->max_token_index_seen);
	if (cached_result->success) {
		return MatcherResult::Success(cached_result->result);
	}
	return MatcherResult::Failure();
}

void PackratMatchState::StoreResult(const Matcher &matcher, MatchState &state, const MatcherResult &result) const {
	if (!token_index_before.IsValid()) {
		return;
	}
	ParserPackratEntry cache_entry;
	cache_entry.success = result.IsSuccess();
	cache_entry.token_index_after = state.token_iterator.Position();
	cache_entry.max_token_index_seen = MaxValue(max_token_index_before, state.GetMaxTokenIndex());
	cache_entry.result = result.GetParseResult();
	state.context.packrat_cache->Store(matcher.GetPackratSlot().GetIndex(), token_index_before.GetIndex(), cache_entry);
}

MatcherResult MatchStack::ExecuteAtomicMatcher(MatchInput input) {
	auto &matcher = input.matcher;
	auto &state = input.state;
	D_ASSERT(matcher.IsAtomic());
	state.rule = matcher.GetRule();

	PackratMatchState packrat_state;
	if (PackratMatchState::IsEnabled(matcher, state)) {
		auto cached_result = packrat_state.TryLoadCachedResult(matcher, state);
		if (cached_result) {
			return *cached_result;
		}
	}

	auto result = static_cast<const AtomicMatcher &>(matcher).MatchAtomic(state);
	packrat_state.StoreResult(matcher, state, result);
	return result;
}

static bool RunsAsOptionalRepeat(const OptionalMatcher &optional) {
	auto &child = optional.GetChildMatcher();
	return child.Type() == MatcherType::REPEAT && !child.IsPackratMemoized() && !child.GetRule() && !optional.GetRule();
}

[[noreturn]] static void ThrowNotComposite(const Matcher &matcher) {
	throw InternalException("Matcher %s is neither atomic nor a list, choice, optional or repetition",
	                        matcher.GetPrintName());
}

optional<MatcherResult> MatchStack::MatchWithoutFrame(MatchInput child, bool checked) {
	if (child.matcher.IsAtomic()) {
		return ExecuteAtomicMatcher(child);
	}
	if (child.state.BuildParseResult() && !checked) {
		if (child.matcher.Type() == MatcherType::OPTIONAL &&
		    !child.matcher.Cast<OptionalMatcher>().GetChildMatcher().first_set.MightMatch(child.state)) {
			child.state.rule = child.matcher.GetRule();
			return MakeEmptyOptionalResult(child.state);
		}
		if (!child.matcher.first_set.MightMatch(child.state)) {
			return MatcherResult::Failure();
		}
	}
	return nullopt;
}

template <class FRAME>
MatcherResult MatchStack::RunFrame(FRAME &frame, idx_t depth) {
	optional<MatcherResult> child_result;
	bool child_checked = false;
	while (true) {
		optional<MatchInput> next;
		auto completed = MatcherResult::Failure();
		if (!frame.Step(child_result, next, completed, child_checked)) {
			return completed;
		}
		auto checked = child_checked;
		child_checked = false;
		auto decided = MatchWithoutFrame(*next, checked);
		child_result = decided ? *decided : Match(*next, depth + 1);
	}
}

MatcherResult MatchStack::Match(MatchInput input, idx_t depth) {
	if (depth >= MAX_RECURSION_DEPTH || StackDepth::Exceeded()) {
		MatchStack stack;
		return stack.ExecuteOnHeap(input);
	}
	auto &state = input.state;
	state.rule = input.matcher.GetRule();
	PackratMatchState packrat;
	if (PackratMatchState::IsEnabled(input.matcher, state)) {
		auto cached = packrat.TryLoadCachedResult(input.matcher, state);
		if (cached) {
			return *cached;
		}
	}
	auto &arena = state.context.process_allocator;
	auto mark = arena.GetPosition();
	auto result = MatcherResult::Failure();
	switch (input.matcher.Type()) {
	case MatcherType::LIST: {
		ListMatchFrame frame(input.matcher.Cast<ListMatcher>(), state, mark, packrat);
		frame.InitializeFirstChoice();
		result = RunFrame(frame, depth);
		break;
	}
	case MatcherType::CHOICE: {
		ChoiceMatchFrame frame(input.matcher.Cast<ChoiceMatcher>(), state, mark, packrat);
		result = RunFrame(frame, depth);
		break;
	}
	case MatcherType::OPTIONAL: {
		auto &optional = input.matcher.Cast<OptionalMatcher>();
		if (RunsAsOptionalRepeat(optional)) {
			RepeatMatchFrame frame(optional, optional.GetChildMatcher().Cast<RepeatMatcher>(), state, mark, packrat);
			result = RunFrame(frame, depth);
		} else {
			OptionalMatchFrame frame(optional, state, mark, packrat);
			result = RunFrame(frame, depth);
		}
		break;
	}
	case MatcherType::REPEAT: {
		RepeatMatchFrame frame(input.matcher.Cast<RepeatMatcher>(), state, mark, packrat);
		result = RunFrame(frame, depth);
		break;
	}
	default:
		ThrowNotComposite(input.matcher);
	}
	packrat.StoreResult(input.matcher, state, result);
	arena.Rewind(mark);
	return result;
}

optional<MatcherResult> MatchStack::PushFrame(MatchInput input) {
	input.state.rule = input.matcher.GetRule();
	PackratMatchState packrat;
	if (PackratMatchState::IsEnabled(input.matcher, input.state)) {
		auto cached = packrat.TryLoadCachedResult(input.matcher, input.state);
		if (cached) {
			return cached;
		}
	}
	auto &arena = input.state.context.process_allocator;
	auto mark = arena.GetPosition();
	optional_ptr<MatchStackFrame> frame;
	try {
		switch (input.matcher.Type()) {
		case MatcherType::LIST: {
			auto &list = *arena.Make<ListMatchFrame>(input.matcher.Cast<ListMatcher>(), input.state, mark, packrat);
			frame = list;
			list.InitializeFirstChoice();
			break;
		}
		case MatcherType::CHOICE:
			frame = arena.Make<ChoiceMatchFrame>(input.matcher.Cast<ChoiceMatcher>(), input.state, mark, packrat);
			break;
		case MatcherType::OPTIONAL: {
			auto &optional = input.matcher.Cast<OptionalMatcher>();
			if (RunsAsOptionalRepeat(optional)) {
				frame = arena.Make<RepeatMatchFrame>(optional, optional.GetChildMatcher().Cast<RepeatMatcher>(),
				                                     input.state, mark, packrat);
			} else {
				frame = arena.Make<OptionalMatchFrame>(optional, input.state, mark, packrat);
			}
			break;
		}
		case MatcherType::REPEAT:
			frame = arena.Make<RepeatMatchFrame>(input.matcher.Cast<RepeatMatcher>(), input.state, mark, packrat);
			break;
		default:
			ThrowNotComposite(input.matcher);
		}
	} catch (...) {
		if (frame) {
			DestroyFrame(*frame);
		}
		arena.Rewind(mark);
		throw;
	}
	frame->parent = top;
	top = frame;
	return nullopt;
}

void MatchStack::DestroyTopFrame() {
	D_ASSERT(top);
	auto &frame = *top;
	auto &arena = frame.state.context.process_allocator;
	auto mark = frame.mark;
	top = frame.parent;
	DestroyFrame(frame);
	arena.Rewind(mark);
}

// Each frame's Step returns whether it set `next` (a child to match) rather than `completed` (its result).
MatcherResult MatchStack::ExecuteFrames() {
	optional<MatcherResult> child_result;
	// the next child was covered by a lookahead test of its parent already
	bool child_checked = false;
	while (true) {
		auto &frame = *top;
		optional<MatchInput> next;
		auto completed = MatcherResult::Failure();
		bool has_child;
		switch (frame.kind) {
		case MatcherType::LIST:
			has_child = static_cast<ListMatchFrame &>(frame).Step(child_result, next, completed, child_checked);
			break;
		case MatcherType::CHOICE:
			has_child = static_cast<ChoiceMatchFrame &>(frame).Step(child_result, next, completed, child_checked);
			break;
		case MatcherType::OPTIONAL:
			has_child = static_cast<OptionalMatchFrame &>(frame).Step(child_result, next, completed, child_checked);
			break;
		case MatcherType::REPEAT:
			has_child = static_cast<RepeatMatchFrame &>(frame).Step(child_result, next, completed, child_checked);
			break;
		default:
			throw InternalException("Unsupported matcher frame");
		}
		if (has_child) {
			auto checked = child_checked;
			child_checked = false;
			auto decided = MatchWithoutFrame(*next, checked);
			// PushFrame returns the cached result when the packrat cache already holds it
			child_result = decided ? decided : PushFrame(*next);
			continue;
		}
		frame.packrat.StoreResult(frame.input_matcher, frame.state, completed);
		DestroyTopFrame();
		if (!top) {
			return completed;
		}
		child_result = completed;
	}
}

MatchStack::MatchStack() {
}

MatchStack::~MatchStack() {
	Clear();
}

void MatchStack::Clear() {
	// Child processes can reference state owned by their parents.
	while (top) {
		DestroyTopFrame();
	}
}

MatcherResult MatchStack::Execute(MatchInput input) {
	D_ASSERT(!top);
	if (input.matcher.IsAtomic()) {
		return ExecuteAtomicMatcher(input);
	}
	auto &arena = input.state.context.process_allocator;
	auto mark = arena.GetPosition();
	try {
		return Match(input, 0);
	} catch (...) {
		arena.Rewind(mark);
		throw;
	}
}

MatcherResult MatchStack::ExecuteOnHeap(MatchInput input) {
	D_ASSERT(!top);
	auto immediate = PushFrame(input);
	if (immediate) {
		return *immediate;
	}
	try {
		return ExecuteFrames();
	} catch (...) {
		Clear();
		throw;
	}
}

} // namespace duckdb
