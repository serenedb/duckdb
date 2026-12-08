#include "duckdb/main/parse_iterator.hpp"
#include "duckdb/main/database.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/token_iterator.hpp"
#include "duckdb/parser/peg/matcher.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/tokenizer/parser_tokenizer.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"

namespace duckdb {

ParseIterator::ParseIterator(ClientContext &context_p, std::string_view sql_p, bool apply_invalidation_policy_p,
                             optional_ptr<ClientContextLock> held_lock_p)
    : context(context_p), apply_invalidation_policy(apply_invalidation_policy_p), held_lock(held_lock_p) {
	try {
		sql = Parser::NormalizeSQLString(sql_p, stripped);
	} catch (std::exception &ex) {
		ApplyInvalidationPolicy(ErrorData(ex));
		throw;
	}
}

void ParseIterator::ApplyInvalidationPolicy(const ErrorData &error) {
	if (!apply_invalidation_policy) {
		return;
	}
	if (held_lock) {
		context.ApplyInvalidationPolicy(error);
		return;
	}
	// Parsing itself can run without the context lock, but the transaction state must not change underneath us
	auto lock = context.LockContext();
	context.ApplyInvalidationPolicy(error);
}

ParseIterator::~ParseIterator() = default;

ParseIterator::ParseIterator(ParseIterator &&) noexcept = default;

ClientContext &ParseIterator::GetClientContext() {
	return context;
}

bool ParseIterator::Peek() {
	// Already buffered from a prior Peek — just report it.
	if (current_statement) {
		return true;
	}
	if (exhausted) {
		return false;
	}
	try {
		return PeekInternal();
	} catch (std::exception &ex) {
		// Retrying would parse the failing statement again, and apply the policy again to whatever transaction is
		// active by then
		exhausted = true;
		// Rendering the error for display is left to the caller, since some render errors themselves
		ApplyInvalidationPolicy(ErrorData(ex));
		throw;
	}
}

bool ParseIterator::PeekInternal() {
	// parser options can change between statements of the same input (SET statements such as
	// integer_division), so each statement gets a parser with fresh options
	Parser parser(context.GetParserOptions());
	EnsureTokenized();
	if (!arenas) {
		arenas = make_uniq<ParserArenas>(BufferAllocator::Get(context));
	}
	// Walk the token cursor through the cached `tokens`, calling Parser::ParseTopLevelStatement
	// repeatedly. A nullptr return with cursor advanced means a separator-only TopLevelStatement
	// (e.g. between statements or trailing ';'s); we loop past it. A nullptr return with cursor
	// at end means the input is exhausted.
	while (true) {
		if (token_iterator->AtEnd()) {
			exhausted = true;
			return false;
		}
		auto stmt = parser.ParseTopLevelStatement(*token_iterator, *arenas);
		// ParseTopLevelStatement doesn't populate stmt->query (it operates on tokens, not the
		// source string). Mirror Parser::ParseQuery's slicing: a statement's text starts where the
		// previous one ended and runs through its own terminators, so comments before a statement
		// belong to it; the last statement runs to the end of the input.
		idx_t stmt_start = next_statement_offset;
		idx_t stmt_end = token_iterator->AtEnd() ? sql.size() : token_iterator->ConsumedEndOffset();
		next_statement_offset = stmt_end;
		if (stmt) {
			stmt->query = sql.substr(stmt_start, stmt_end - stmt_start);
			stmt->stmt_location = QueryLocation(0, stmt->query.size());
			if (stmt->type == StatementType::CREATE_STATEMENT) {
				auto &create = stmt->Cast<CreateStatement>();
				create.info->sql = stmt->query;
			}
			current_statement = std::move(stmt);
			return true;
		}
		if (token_iterator->AtEnd()) {
			exhausted = true;
			return false;
		}
		// separator-only TLS in the middle of the input — loop and try the next.
	}
}

void ParseIterator::EnsureTokenized() {
	if (!token_iterator) {
		// Tokenize the full input once. Subsequent Peek/HasMore calls walk through the iterator;
		// we never re-tokenize. Tokenization is grammar-free.
		ParserTokenizerBehavior behavior(sql);
		CompiledGrammar::Get(context).GetTokenizer().TokenizeInput(behavior);
		tokens = std::move(behavior.tokens);
		token_iterator = make_uniq<TokenIterator>(TokenIterator::FromTokenizer(tokens));
	}
}

bool ParseIterator::HasMore() {
	// A statement is already parsed and buffered by a prior Peek.
	if (current_statement) {
		return true;
	}
	if (exhausted) {
		return false;
	}
	EnsureTokenized();
	TokenIterator lookahead(*token_iterator);
	return lookahead.HasMoreStatements();
}

unique_ptr<SQLStatement> ParseIterator::GetStatement() {
	if (!current_statement) {
		return nullptr;
	}
	return std::move(current_statement);
}

} // namespace duckdb
