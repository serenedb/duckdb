#pragma once
#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"

namespace duckdb {

class ParserTokenizerBehavior : public TokenizerBehavior {
public:
	explicit ParserTokenizerBehavior(std::string_view sql);
	~ParserTokenizerBehavior() override = default;

	void PushToken(idx_t start, idx_t end, TokenType type, bool unterminated = false) override;
	void PushWordToken(idx_t start, idx_t end, TokenType type, const GrammarLiteralTable &table,
	                   LiteralInfo info) override;
	void OnStatementEnd(idx_t pos) override;
	void OnLastToken(const Tokenizer &tokenizer, TokenizeState state, std::string_view last_word,
	                 idx_t last_pos) override;
	void OnInvalidPrefixedInteger(idx_t start, idx_t end) override;

	//! A zero-length delimited identifier ("" or ``) - a fatal lexical error at parse time
	static bool IsEmptyQuotedIdentifier(std::string_view sql, idx_t start, idx_t end, TokenType type);
};

} // namespace duckdb
