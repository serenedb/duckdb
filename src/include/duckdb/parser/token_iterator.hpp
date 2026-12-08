//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/token_iterator.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/parser/peg/matcher_token.hpp"

namespace duckdb {
class TokenizerBehavior;

//! Iterates over an already-tokenized query, whose tokens outlive the iterator. Child iterators reference the same
//! tokens and carry an independent position for speculative parsing.
class TokenIterator {
public:
	//! The tokens the behavior produced, which keep the literal info the tokenizer cached on them
	DUCKDB_API explicit TokenIterator(TokenizerBehavior &behavior);
	DUCKDB_API explicit TokenIterator(vector<MatcherToken> &tokens);
	//! Tokens moved out of a tokenizer behavior, which keep the literal info the tokenizer cached on them
	DUCKDB_API static TokenIterator FromTokenizer(vector<MatcherToken> &tokens);
	TokenIterator(const TokenIterator &other) = default;
	TokenIterator &operator=(const TokenIterator &) = delete;

	DUCKDB_API bool AtEnd() const {
		auto current = Current();
		return !current || current->type == TokenType::END_OF_INPUT;
	}
	DUCKDB_API bool HasMoreStatements() const;
	DUCKDB_API idx_t Position() const {
		return position;
	}
	DUCKDB_API idx_t Size() const {
		return token_count;
	}
	DUCKDB_API idx_t EndOffset() const;
	//! Byte offset just past the last consumed token, or 0 if no token has been consumed yet
	DUCKDB_API idx_t ConsumedEndOffset() const;

	DUCKDB_API optional_ptr<const MatcherToken> Current() const {
		if (position >= token_count) {
			return nullptr;
		}
		return tokens[position];
	}
	LiteralInfo CurrentLiteralInfo(const GrammarLiteralTable &table) {
		return PeekLiteralInfo(table, 0);
	}
	//! The token "ahead" positions after the current one, or nullptr past the end
	optional_ptr<const MatcherToken> Peek(idx_t ahead) const {
		auto index = position + ahead;
		if (index >= token_count) {
			return nullptr;
		}
		return tokens[index];
	}
	LiteralInfo PeekLiteralInfo(const GrammarLiteralTable &table, idx_t ahead) {
		auto index = position + ahead;
		if (index >= token_count) {
			return LiteralInfo();
		}
		return tokens[index].GetLiteralInfo(table);
	}
	DUCKDB_API const MatcherToken &Previous() const;
	const MatcherToken &GetToken(idx_t index) const {
		if (index >= token_count) {
			ThrowIndexError(index);
		}
		return tokens[index];
	}

	void Advance(idx_t count = 1) {
		if (count > token_count - position) {
			ThrowAdvanceError(count);
		}
		position += count;
	}
	void SetPosition(idx_t position_p) {
		if (position_p > token_count) {
			ThrowPositionError(position_p);
		}
		position = position_p;
	}
	void SetPosition(const TokenIterator &other) {
		if (tokens != other.tokens) {
			ThrowCollectionError();
		}
		position = other.position;
	}
	void SetPreviousTokenType(TokenType type) {
		if (position == 0) {
			ThrowNoPreviousError();
		}
		tokens[position - 1].type = type;
	}
	DUCKDB_API void ThrowIndexError(idx_t index) const;
	DUCKDB_API void ThrowAdvanceError(idx_t count) const;
	DUCKDB_API void ThrowPositionError(idx_t position_p) const;
	DUCKDB_API void ThrowCollectionError() const;
	DUCKDB_API void ThrowNoPreviousError() const;

	DUCKDB_API string ToString() const;

private:
	TokenIterator(MatcherToken *tokens, idx_t token_count);

private:
	MatcherToken *tokens;
	idx_t token_count;
	idx_t position = 0;
};

} // namespace duckdb
