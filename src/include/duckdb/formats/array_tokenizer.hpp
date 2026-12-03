//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/array_tokenizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/constants.hpp"
#include "duckdb/formats/byte_escaper.hpp"

#include <string_view>

namespace duckdb {

inline bool ArraySpace(char c) {
	return c == ' ' || (c >= '\t' && c <= '\r');
}

inline std::string_view TrimArraySpace(std::string_view text) {
	idx_t begin = 0;
	idx_t end = text.size();
	while (begin < end && ArraySpace(text[begin])) {
		begin++;
	}
	while (end > begin && ArraySpace(text[end - 1])) {
		end--;
	}
	return text.substr(begin, end - begin);
}

inline idx_t SkipArrayQuoted(std::string_view text, idx_t pos) {
	const char quote = text[pos];
	const auto match = MatchAny(quote, '\\');
	for (pos++;;) {
		pos = FindSpecial(text, pos, match);
		if (pos >= text.size()) {
			return DConstants::INVALID_INDEX;
		}
		if (text[pos] == quote) {
			return pos + 1;
		}
		if (pos + 1 >= text.size()) {
			return DConstants::INVALID_INDEX;
		}
		pos += 2;
	}
}

struct DuckDBListGrammar {
	static constexpr idx_t MAX_DEPTH = 256;

	static char Closer(char c) {
		return c == '[' ? ']' : c == '{' ? '}' : c == '(' ? ')' : '\0';
	}

	static idx_t SkipGroup(std::string_view text, idx_t pos) {
		char inline_closers[MAX_DEPTH];
		std::string spilled;
		char *closers = inline_closers;
		idx_t depth = 0;
		idx_t escape_at = DConstants::INVALID_INDEX;
		const auto match = MatchAny('"', '\'', '[', '{', '(', ']', '}', ')', '\\');
		while (true) {
			pos = FindSpecial(text, pos, match);
			if (pos >= text.size()) {
				return DConstants::INVALID_INDEX;
			}
			const char c = text[pos];
			if (c == '"' || c == '\'') {
				if (escape_at == pos) {
					pos++;
					continue;
				}
				pos = SkipArrayQuoted(text, pos);
				if (pos == DConstants::INVALID_INDEX) {
					return pos;
				}
				continue;
			}
			if (const char closer = Closer(c)) {
				if (depth == MAX_DEPTH && closers == inline_closers) {
					spilled.assign(inline_closers, MAX_DEPTH);
				}
				if (depth >= MAX_DEPTH) {
					spilled.push_back(closer);
					closers = &spilled[0];
				} else {
					closers[depth] = closer;
				}
				depth++;
			} else if (c == '\\') {
				escape_at = pos + 1;
			} else if (c == closers[depth - 1]) {
				if (--depth == 0) {
					return pos + 1;
				}
				if (depth >= MAX_DEPTH) {
					spilled.pop_back();
					closers = &spilled[0];
				}
			}
			pos++;
		}
	}
};

//! Splits DuckDB list text, `[a, b]` or `{a, b}` with surrounding whitespace. Each element is
//! handed to `emit` with its surrounding whitespace trimmed and its quotes kept; an empty slot
//! is an empty view.
template <class EMIT, class CHECK>
bool SplitDuckDBList(std::string_view text, char custom_delimiter, EMIT &&emit, CHECK &&check) {
	constexpr idx_t CHECK_BYTES = idx_t(1) << 20;
	idx_t pos = 0;
	while (pos < text.size() && ArraySpace(text[pos])) {
		pos++;
	}
	if (pos == text.size() || (text[pos] != '[' && text[pos] != '{')) {
		return false;
	}
	const char close = text[pos] == '[' ? ']' : '}';
	const char delimiter = text[pos] == '[' ? ',' : custom_delimiter;
	pos++;
	const auto match = MatchAny(delimiter, close, '"', '\'', '[', '{', '(', '\\');
	bool seen = false;
	idx_t checked = pos;
	idx_t escape_at = DConstants::INVALID_INDEX;
	while (true) {
		const idx_t begin = pos;
		while (true) {
			pos = FindSpecial(text, pos, match);
			if (pos >= text.size()) {
				return false;
			}
			const char c = text[pos];
			if (c == delimiter || c == close) {
				break;
			}
			if (c == '"' || c == '\'') {
				if (escape_at == pos) {
					pos++;
					continue;
				}
				pos = SkipArrayQuoted(text, pos);
			} else if (c == '\\') {
				escape_at = ++pos;
				continue;
			} else {
				pos = DuckDBListGrammar::SkipGroup(text, pos);
			}
			if (pos == DConstants::INVALID_INDEX) {
				return false;
			}
		}
		const auto element = TrimArraySpace(text.substr(begin, pos - begin));
		if (text[pos] != close || !element.empty() || seen) {
			emit(element);
			seen = true;
		}
		if (text[pos] == close) {
			break;
		}
		if (pos - checked >= CHECK_BYTES) {
			check();
			checked = pos;
		}
		const bool carried = escape_at == pos;
		pos++;
		if (carried) {
			idx_t next = pos;
			while (next < text.size() && ArraySpace(text[next])) {
				next++;
			}
			escape_at = next;
		}
	}
	pos++;
	while (pos < text.size() && ArraySpace(text[pos])) {
		pos++;
	}
	return pos == text.size();
}

struct PostgresArrayGrammar {
	static idx_t SkipGroup(std::string_view text, idx_t pos) {
		idx_t depth = 0;
		const auto match = MatchAny('"', '{', '}');
		while (true) {
			pos = FindSpecial(text, pos, match);
			if (pos >= text.size()) {
				return DConstants::INVALID_INDEX;
			}
			const char c = text[pos];
			if (c == '"') {
				pos = SkipArrayQuoted(text, pos);
				if (pos == DConstants::INVALID_INDEX) {
					return pos;
				}
				continue;
			}
			if (c == '{') {
				depth++;
			} else if (--depth == 0) {
				return pos + 1;
			}
			pos++;
		}
	}
};

//! Splits the body of a PostgreSQL array, the text inside its braces. Each element is a nested
//! `{...}` group (emitted with group = true), a quoted string or a plain run; it is handed to
//! `emit` trimmed, with its quotes and escapes kept. Empty or blank text has no elements.
template <class EMIT>
bool SplitPostgresArray(std::string_view body, char delimiter, EMIT &&emit) {
	idx_t pos = 0;
	const idx_t size = body.size();
	while (pos < size && ArraySpace(body[pos])) {
		pos++;
	}
	if (pos == size) {
		return true;
	}
	const auto plain = MatchAny(delimiter, '\\');
	while (true) {
		while (pos < size && ArraySpace(body[pos])) {
			pos++;
		}
		const idx_t begin = pos;
		bool group = false;
		if (pos < size && body[pos] == '{') {
			group = true;
			pos = PostgresArrayGrammar::SkipGroup(body, pos);
		} else if (pos < size && body[pos] == '"') {
			pos = SkipArrayQuoted(body, pos);
		} else {
			while (true) {
				pos = FindSpecial(body, pos, plain);
				if (pos >= size || body[pos] == delimiter) {
					break;
				}
				pos = pos + 1 < size ? pos + 2 : pos + 1;
			}
		}
		if (pos == DConstants::INVALID_INDEX) {
			return false;
		}
		pos = MinValue(pos, size);
		idx_t end = pos;
		while (end > begin && ArraySpace(body[end - 1])) {
			end--;
		}
		emit(body.substr(begin, end - begin), group);
		while (pos < size && ArraySpace(body[pos])) {
			pos++;
		}
		if (pos >= size) {
			return true;
		}
		if (body[pos] != delimiter) {
			return false;
		}
		pos++;
	}
}

} // namespace duckdb
