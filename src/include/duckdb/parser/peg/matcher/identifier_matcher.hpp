#pragma once

#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"
#include "duckdb/parser/peg/keyword_helper.hpp"
#include "duckdb/parser/peg/matcher.hpp"

namespace duckdb {

class IdentifierMatcher : public AtomicMatcher {
public:
	static constexpr MatcherType TYPE = MatcherType::VARIABLE;

public:
	IdentifierMatcher(SuggestionState suggestion_type, const PEGKeywordHelper &keyword_helper_p)
	    : AtomicMatcher(TYPE), suggestion_type(suggestion_type), literal_table(keyword_helper_p.GetLiteralTable()),
	      identifier_mask(keyword_helper_p.GetIdentifierMask(suggestion_type)) {
	}

	static bool IsQuoteDelimiter(char c) {
		return c == '"' || c == '`';
	}

	bool IsQuoted(std::string_view text) const {
		if (text.size() < 2) {
			return false;
		}
		return IsQuoteDelimiter(text.front()) && text.front() == text.back();
	}

	//! Strip the surrounding delimiters of a quoted text and un-double any escaped delimiters
	static std::string_view Unquote(MatchState &state, std::string_view text) {
		return state.context.allocator.Unquote(text.substr(1, text.size() - 2), text.front());
	}

	bool IsSingleQuoted(std::string_view text) const {
		if (text.front() == '\'' && text.back() == '\'') {
			return true;
		}
		return false;
	}

	bool IsIdentifier(std::string_view text) const {
		if (text.empty()) {
			return false;
		}
		if (IsSingleQuoted(text) && SupportsStringLiteral()) {
			return true;
		}
		if (IsQuoted(text)) {
			return true;
		}
		if (Tokenizer::CharacterIsInitialNumber(text[0])) {
			return false;
		}
		if (text.back() == '\'') {
			// a prefixed string literal such as x'41' or e'ab'
			return false;
		}
		return Tokenizer::CharacterIsKeyword(text[0]);
	}

	MatcherResult MatchAtomic(MatchState &state) const override {
		auto token = state.token_iterator.Current();
		if (!token) {
			return MatcherResult::Failure();
		}
		auto result_text = token->text;
		auto start_offset = optional_idx(token->offset);
		auto token_length = optional_idx(token->text.size());
		if (!MatchIdentifier(state)) {
			return MatcherResult::Failure();
		}
		state.token_iterator.SetPreviousTokenType(GetTokenType());
		if (!state.BuildParseResult()) {
			return MatcherResult::Success();
		}

		// a single-quoted token in a table or file-name position is a path, so it is unwrapped but never folded
		if (IsQuoted(result_text) || (IsSingleQuoted(result_text) && SupportsStringLiteral())) {
			result_text = Unquote(state, result_text);
		} else {
			result_text = state.FoldIdentifier(result_text);
		}
		return state.AllocateParseResult<IdentifierParseResult>(result_text, start_offset, token_length);
	}

	TokenType GetTokenType() const {
		switch (suggestion_type) {
		case SuggestionState::SUGGEST_CATALOG_NAME:
			return TokenType::CATALOG_NAME;
		case SuggestionState::SUGGEST_SCHEMA_NAME:
			return TokenType::SCHEMA_NAME;
		case SuggestionState::SUGGEST_TABLE_NAME:
			return TokenType::TABLE_NAME;
		case SuggestionState::SUGGEST_TYPE_NAME:
			return TokenType::TYPE_NAME;
		case SuggestionState::SUGGEST_COLUMN_NAME:
			return TokenType::COLUMN_NAME;
		case SuggestionState::SUGGEST_SCALAR_FUNCTION_NAME:
			return TokenType::SCALAR_FUNCTION;
		case SuggestionState::SUGGEST_TABLE_FUNCTION_NAME:
			return TokenType::TABLE_FUNCTION;
		case SuggestionState::SUGGEST_PRAGMA_NAME:
			return TokenType::PRAGMA_FUNCTION;
		case SuggestionState::SUGGEST_SETTING_NAME:
			return TokenType::SETTING_NAME;
		default:
			return TokenType::IDENTIFIER;
		}
	}

	bool SupportsStringLiteral() const {
		switch (suggestion_type) {
		case SuggestionState::SUGGEST_TABLE_NAME:
		case SuggestionState::SUGGEST_FILE_NAME:
			return true;
		default:
			return false;
		}
	}

	SuggestionType AddSuggestionInternal(MatchState &state) const override {
		state.AddSuggestion(MatcherSuggestion(suggestion_type));
		return SuggestionType::MANDATORY;
	}

	string ToString() const override {
		switch (suggestion_type) {
		case SuggestionState::SUGGEST_KEYWORD:
			return "KEYWORD";
		case SuggestionState::SUGGEST_CATALOG_NAME:
			return "CATALOG_NAME";
		case SuggestionState::SUGGEST_SCHEMA_NAME:
			return "SCHEMA_NAME";
		case SuggestionState::SUGGEST_TABLE_NAME:
			return "TABLE_NAME";
		case SuggestionState::SUGGEST_TYPE_NAME:
			return "TYPE_NAME";
		case SuggestionState::SUGGEST_COLUMN_NAME:
			return "COLUMN_NAME";
		case SuggestionState::SUGGEST_FILE_NAME:
			return "FILE_NAME";
		case SuggestionState::SUGGEST_SCALAR_FUNCTION_NAME:
			return "SCALAR_FUNCTION_NAME";
		case SuggestionState::SUGGEST_TABLE_FUNCTION_NAME:
			return "TABLE_FUNCTION_NAME";
		case SuggestionState::SUGGEST_PRAGMA_NAME:
			return "PRAGMA_NAME";
		case SuggestionState::SUGGEST_SETTING_NAME:
			return "SETTING_NAME";
		case SuggestionState::SUGGEST_VARIABLE:
			return "VARIABLE";
		default:
			return "?VARIABLE?";
		}
	}

	//! Non-keyword words, string literals where those stand for names, and the keywords the mask allows
	void InitializeFirstSet(MatcherFirstSet &first_set, const GrammarLiteralTable &table) const override {
		first_set.class_mask = MatcherTokenClass::IDENTIFIER;
		if (SupportsStringLiteral()) {
			first_set.class_mask |= MatcherTokenClass::STRING;
		}
		table.ForEachLiteral([&](const LiteralInfo &info) {
			if (info.IsKeyword() && info.HasAnyFlags(identifier_mask)) {
				first_set.AddLiteral(info.LiteralId());
			}
		});
		first_set.SetSingleToken();
	}

private:
	bool IsAllowedKeyword(TokenIterator &tokens) const {
		auto info = tokens.CurrentLiteralInfo(literal_table);
		return !info.IsKeyword() || info.HasAnyFlags(identifier_mask);
	}

	bool MatchIdentifier(MatchState &state) const {
		auto token = state.token_iterator.Current();
		if (!token) {
			return false;
		}
		auto &token_text = token->text;
		if (!IsAllowedKeyword(state.token_iterator) || !IsIdentifier(token_text)) {
			return false;
		}
		state.token_iterator.Advance();
		state.UpdateMaxTokenIndex();
		return true;
	}

	SuggestionState suggestion_type;
	const GrammarLiteralTable &literal_table;
	const keyword_categories_t identifier_mask;
};

class ReservedIdentifierMatcher : public IdentifierMatcher {
public:
	static constexpr MatcherType TYPE = MatcherType::VARIABLE;

public:
	ReservedIdentifierMatcher(SuggestionState suggestion_type, const PEGKeywordHelper &keyword_helper)
	    : IdentifierMatcher(suggestion_type, keyword_helper) {
	}

	MatcherResult MatchAtomic(MatchState &state) const override {
		auto token = state.token_iterator.Current();
		if (!token) {
			return MatcherResult::Failure();
		}
		auto result_text = token->text;
		auto start_offset = optional_idx(token->offset);
		auto token_length = optional_idx(token->text.size());
		if (!MatchReservedIdentifier(state)) {
			return MatcherResult::Failure();
		}
		state.token_iterator.SetPreviousTokenType(GetTokenType());
		if (!state.BuildParseResult()) {
			return MatcherResult::Success();
		}
		// unlike IdentifierMatcher this rule does not unwrap path literals, it only has to avoid folding them
		const bool is_path_literal = IsSingleQuoted(result_text) && SupportsStringLiteral();
		if (IsQuoted(result_text)) {
			result_text = Unquote(state, result_text);
		} else if (!is_path_literal) {
			result_text = state.FoldIdentifier(result_text);
		}
		return state.AllocateParseResult<IdentifierParseResult>(result_text, start_offset, token_length);
	}

	void InitializeFirstSet(MatcherFirstSet &first_set, const GrammarLiteralTable &table) const override {
		first_set.class_mask = MatcherTokenClass::WORD;
		if (SupportsStringLiteral()) {
			first_set.class_mask |= MatcherTokenClass::STRING;
		}
		first_set.SetSingleToken();
	}

private:
	bool MatchReservedIdentifier(MatchState &state) const {
		auto token = state.token_iterator.Current();
		if (!token) {
			return false;
		}
		auto &token_text = token->text;
		if (!IsIdentifier(token_text)) {
			return false;
		}
		state.token_iterator.Advance();
		state.UpdateMaxTokenIndex();
		return true;
	}
};

} // namespace duckdb
