#include "duckdb/parser/peg/matcher.hpp"
#include "duckdb/parser/peg/matcher_stack.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/matcher_factory.hpp"
#include "duckdb/parser/peg/matcher/list_matcher.hpp"
#include "duckdb/parser/peg/matcher/optional_matcher.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"

#include "duckdb/common/printer.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/string_map_set.hpp"
#include "duckdb/common/types/string_type.hpp"
#include "duckdb/parser/peg/keyword_helper.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"
#include "duckdb/parser/peg/peg_parser.hpp"
#include "duckdb/parser/peg/transformer/parse_result.hpp"
#include "utf8proc_wrapper.hpp"

#include <absl/strings/ascii.h>

#include <algorithm>

namespace duckdb {

MatcherResult Matcher::MatchParseResult(MatchState &state) const {
	MatchInput input {*this, state};
	MatchStack stack;
	return stack.Execute(input);
}

SuggestionType Matcher::AddSuggestion(MatchState &state) const {
	auto &context = state.context;
	if (context.memoizable_suggestions) {
		// the walk does not depend on the position, so each matcher needs to be walked only once
		auto key = std::make_pair(this, context.active_label.get());
		auto entry = context.walked_suggestions.find(key);
		if (entry != context.walked_suggestions.end()) {
			return entry->second;
		}
		auto result = AddLabelledSuggestion(state);
		context.walked_suggestions.emplace(key, result);
		return result;
	}
	if (!state.added_suggestions) {
		auto &scopes = context.suggestion_scopes;
		scopes.push_back(make_uniq<reference_set_t<const Matcher>>());
		state.added_suggestions = *scopes.back();
	}
	auto &added_suggestions = *state.added_suggestions;
	auto entry = added_suggestions.find(*this);
	if (entry != added_suggestions.end()) {
		return SuggestionType::MANDATORY;
	}
	added_suggestions.insert(*this);
	return AddLabelledSuggestion(state);
}

SuggestionType Matcher::AddLabelledSuggestion(MatchState &state) const {
	auto &context = state.context;
	if (label.empty() || context.active_label) {
		return AddSuggestionInternal(state);
	}
	context.active_label = label;
	if (context.memoizable_suggestions && !context.expand_labels) {
		// only the label is reported, so the rule is not walked; labelled rules never match empty input
		state.AddSuggestion(MatcherSuggestion(SuggestionState::SUGGEST_VARIABLE));
		context.active_label = nullptr;
		return SuggestionType::MANDATORY;
	}
	// suggestions added inside a labelled rule are summarised by its label
	auto result = AddSuggestionInternal(state);
	context.active_label = nullptr;
	return result;
}

string Matcher::GetPrintName() const {
	if (name.empty()) {
		return ToString();
	}
	return name;
}

void Matcher::Print() const {
	Printer::Print(ToString());
}

void ParseResult::ThrowCastError(ParseResultType target) const {
	throw InternalException("Failed to cast parse result of type %s to type %s for rule %s",
	                        ParseResultToString(target), ParseResultToString(type), Name());
}

void ParseResult::ThrowChildIndexError() {
	throw InternalException("Child index out of bounds");
}

void ParseResult::ThrowEmptyOptionalError() {
	throw InternalException("OptionalParseResult is null");
}

void MatchState::AddSuggestion(MatcherSuggestion suggestion) {
	suggestion.label = context.active_label;
	context.suggestions.push_back(std::move(suggestion));
}

MatcherAllocator::MatcherAllocator() = default;
MatcherAllocator::MatcherAllocator(MatcherAllocator &&) noexcept = default;
MatcherAllocator &MatcherAllocator::operator=(MatcherAllocator &&) noexcept = default;
MatcherAllocator::~MatcherAllocator() = default;

Matcher &MatcherAllocator::Allocate(unique_ptr<Matcher> matcher) {
	auto &result = *matcher;
	result.packrat_id = optional_idx(matchers.size());
	matchers.push_back(std::move(matcher));
	return result;
}

void MatcherAllocator::AssignPackratSlots() {
	packrat_slot_count = 0;
	for (auto &matcher : matchers) {
		matcher->packrat_slot = matcher->IsPackratMemoized() ? optional_idx(packrat_slot_count++) : optional_idx();
	}
}

static bool CanGroupList(const ListMatcher &list) {
	if (!list.IsCollapsible() || list.suppress_suggestions || list.matchers.empty() || !list.first_set.computed ||
	    list.first_set.nullable || !list.first_set.table) {
		return false;
	}

	const auto chain_child = list.GetChainChild();
	const idx_t child_index = chain_child ? list.GetChainChildIndex() : 0;
	for (idx_t i = 0; i < list.matchers.size(); i++) {
		if (i == child_index) {
			continue;
		}
		auto &child = list.matchers[i].get();
		if (child.Type() != MatcherType::OPTIONAL) {
			return false;
		}
		auto &first = child.Cast<OptionalMatcher>().GetChildMatcher().first_set;
		// Class predicates can make a group too broad. Keep this first version literal-only.
		if (!first.computed || first.any || first.nullable || first.class_mask || first.table != list.first_set.table) {
			return false;
		}
	}
	return true;
}

static bool SameFirstPredicate(const MatcherFirstSet &left, const MatcherFirstSet &right) {
	return left.computed && right.computed && left.nullable == right.nullable && left.table == right.table &&
	       left.Equals(right);
}

void MatcherAllocator::InitializeListChains() {
	// Clear borrowed links before releasing their owners or making any allocation that can throw.
	for (auto &matcher : matchers) {
		if (matcher->Type() == MatcherType::LIST) {
			matcher->Cast<ListMatcher>().InitializeListChain();
		}
	}
	list_chains.clear();
	vector<bool> eligible(matchers.size(), false);
	for (idx_t i = 0; i < matchers.size(); i++) {
		auto &matcher = *matchers[i];
		if (matcher.Type() == MatcherType::LIST) {
			auto &list = matcher.Cast<ListMatcher>();
			eligible[i] = CanGroupList(list);
		}
	}
	vector<optional_idx> next(matchers.size());
	vector<idx_t> parents(matchers.size(), 0);
	for (idx_t i = 0; i < matchers.size(); i++) {
		if (!eligible[i]) {
			continue;
		}
		auto &list = matchers[i]->Cast<ListMatcher>();
		auto child = list.GetChainChild();
		if (!child || !child->GetPackratId().IsValid()) {
			continue;
		}
		auto child_id = child->GetPackratId().GetIndex();
		if (child_id >= matchers.size() || matchers[child_id].get() != child.get() || !eligible[child_id] ||
		    (list.GetChainChildIndex() == 0 && !SameFirstPredicate(list.first_set, child->first_set))) {
			continue;
		}
		next[i] = optional_idx(child_id);
		parents[child_id]++;
	}
	for (idx_t i = 0; i < matchers.size(); i++) {
		if (!eligible[i] || parents[i] == 1) {
			continue;
		}
		vector<idx_t> members {i};
		auto current = i;
		while (next[current].IsValid() && parents[next[current].GetIndex()] == 1) {
			current = next[current].GetIndex();
			members.push_back(current);
		}
		if (members.size() < 2) {
			continue;
		}
		auto chain = make_uniq<ListMatchChain>();
		chain->tail_first_set.computed = true;
		chain->tail_first_set.table = matchers[i]->first_set.table;
		chain->prefix_first_set.computed = true;
		chain->prefix_first_set.table = matchers[i]->first_set.table;
		for (auto member : members) {
			auto &list = matchers[member]->Cast<ListMatcher>();
			chain->lists.push_back(list);

			const auto chain_child = list.GetChainChild();
			const idx_t child_index = chain_child ? list.GetChainChildIndex() : 0;
			for (idx_t child = 0; child < list.matchers.size(); child++) {
				if (child == child_index) {
					continue;
				}
				auto &first = list.matchers[child].get().Cast<OptionalMatcher>().GetChildMatcher().first_set;
				if (child < child_index) {
					chain->has_optional_prefix = true;
					chain->prefix_first_set.Merge(first);
				} else {
					chain->tail_first_set.Merge(first);
				}
			}
		}
		chain->tail_first_set.Finalize();
		chain->prefix_first_set.Finalize();
		// Publish the owner before installing borrowed pointers: vector growth can throw.
		auto chain_ptr = chain.get();
		list_chains.push_back(std::move(chain));
		for (idx_t index = 0; index < members.size(); index++) {
			auto &list = matchers[members[index]]->Cast<ListMatcher>();
			list.prepared_chain = chain_ptr;
			list.prepared_chain_index = index;
		}
	}
}

ParseResultAllocator::ParseResultAllocator() : ParseResultAllocator(Allocator::DefaultAllocator()) {
}

ParseResultAllocator::ParseResultAllocator(Allocator &allocator) : arena(allocator, PARSER_ARENA_INITIAL_CAPACITY) {
}

static void RewindToFirstChunk(ArenaAllocator &arena) {
	arena.Rewind(ArenaAllocator::Position {arena.GetTail(), 0});
}

ParserArenas::ParserArenas(Allocator &allocator)
    : results(allocator), processes(allocator, PARSER_ARENA_INITIAL_CAPACITY) {
}

void ParserArenas::ResetProcesses() {
	RewindToFirstChunk(processes);
}

void ParserArenas::Reset() {
	RewindToFirstChunk(results.GetArena());
	RewindToFirstChunk(processes);
}

std::string_view ParseResultAllocator::CopyText(std::string_view text) {
	auto data = AllocateText(text.size());
	std::copy(text.begin(), text.end(), data);
	return std::string_view(data, text.size());
}

std::string_view ParseResultAllocator::Lower(std::string_view text) {
	auto first = std::find_if(text.begin(), text.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
	if (first == text.end()) {
		return text;
	}
	auto data = AllocateText(text.size());
	absl::ascii_internal::AsciiStrToLower(data, text.data(), text.size());
	return std::string_view(data, text.size());
}

std::string_view ParseResultAllocator::Upper(std::string_view text) {
	auto first = std::find_if(text.begin(), text.end(), [](char c) { return c >= 'a' && c <= 'z'; });
	if (first == text.end()) {
		return text;
	}
	auto data = AllocateText(text.size());
	absl::ascii_internal::AsciiStrToUpper(data, text.data(), text.size());
	return std::string_view(data, text.size());
}

idx_t ParseResultAllocator::CopyUnquoted(std::string_view body, char quote, char *target) {
	idx_t size = 0;
	for (idx_t i = 0; i < body.size(); i++) {
		target[size++] = body[i];
		if (body[i] == quote && i + 1 < body.size() && body[i + 1] == quote) {
			i++;
		}
	}
	return size;
}

std::string_view ParseResultAllocator::Unquote(std::string_view body, char quote) {
	if (body.find(quote) == std::string_view::npos) {
		return body;
	}
	auto data = AllocateText(body.size());
	return FinishText(data, body.size(), CopyUnquoted(body, quote, data));
}

static uint32_t ReadUnicodeEscape(std::string_view text, idx_t &pos) {
	const idx_t digits = text[pos] == 'u' ? 4 : 8;
	if (pos + digits >= text.size()) {
		throw ParserException("invalid Unicode escape");
	}
	uint32_t code_point = 0;
	for (idx_t k = 1; k <= digits; k++) {
		if (!StringUtil::CharacterIsHex(text[pos + k])) {
			throw ParserException("invalid Unicode escape");
		}
		code_point = (code_point << 4) | StringUtil::GetHexValue(text[pos + k]);
	}
	pos += digits;
	return code_point;
}

static idx_t DecodeUnicodeEscape(std::string_view text, idx_t &pos, char *target) {
	auto code_point = ReadUnicodeEscape(text, pos);
	if (code_point >= 0xD800 && code_point <= 0xDBFF) {
		if (pos + 2 >= text.size() || text[pos + 1] != '\\' || (text[pos + 2] != 'u' && text[pos + 2] != 'U')) {
			throw ParserException("invalid Unicode surrogate pair");
		}
		pos += 2;
		const auto low = ReadUnicodeEscape(text, pos);
		if (low < 0xDC00 || low > 0xDFFF) {
			throw ParserException("invalid Unicode surrogate pair");
		}
		code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
	} else if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
		throw ParserException("invalid Unicode surrogate pair");
	}
	if (code_point == 0 || code_point > 0x10FFFF) {
		throw ParserException("invalid Unicode escape value");
	}
	int size = 0;
	Utf8Proc::CodepointToUtf8(static_cast<int>(code_point), size, target);
	return static_cast<idx_t>(size);
}

std::string_view ParseResultAllocator::DecodeEscapeString(std::string_view text) {
	auto data = AllocateText(text.size());
	idx_t size = 0;
	for (idx_t i = 0; i < text.size(); i++) {
		if (text[i] != '\\' || i + 1 == text.size()) {
			data[size++] = text[i];
			continue;
		}
		i++;
		switch (text[i]) {
		case 'b':
			data[size++] = '\b';
			break;
		case 'f':
			data[size++] = '\f';
			break;
		case '0':
		case '1':
		case '2':
		case '3':
		case '4':
		case '5':
		case '6':
		case '7': {
			uint32_t value = 0;
			idx_t end = i;
			while (end < text.size() && end - i < 3 && text[end] >= '0' && text[end] <= '7') {
				value = (value << 3) | static_cast<uint32_t>(text[end] - '0');
				end++;
			}
			data[size++] = static_cast<char>(value);
			i = end - 1;
			break;
		}
		case 'x': {
			uint32_t value = 0;
			idx_t end = i + 1;
			while (end < text.size() && end - i <= 2 && StringUtil::CharacterIsHex(text[end])) {
				value = (value << 4) | StringUtil::GetHexValue(text[end]);
				end++;
			}
			data[size++] = end > i + 1 ? static_cast<char>(value) : 'x';
			i = end - 1;
			break;
		}
		case 'u':
		case 'U':
			size += DecodeUnicodeEscape(text, i, data + size);
			break;
		case 'n':
			data[size++] = '\n';
			break;
		case 't':
			data[size++] = '\t';
			break;
		case 'r':
			data[size++] = '\r';
			break;
		case 'v':
			data[size++] = '\v';
			break;
		default:
			data[size++] = text[i];
			break;
		}
	}
	auto result = FinishText(data, text.size(), size);
	if (result.find('\0') != std::string_view::npos) {
		throw ParserException("Null character not permitted in escape string literal");
	}
	UnicodeInvalidReason reason;
	size_t pos;
	auto utf_validity = Utf8Proc::Analyze(result.data(), result.size(), &reason, &pos);
	if (utf_validity == UnicodeType::INVALID) {
		const char *reason_str =
		    reason == UnicodeInvalidReason::BYTE_MISMATCH ? "byte mismatch" : "invalid unicode codepoint";
		throw ParserException("Invalid UTF-8 in escape string literal at byte offset %d: %s", pos, reason_str);
	}
	return result;
}

} // namespace duckdb
