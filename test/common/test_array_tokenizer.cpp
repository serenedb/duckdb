#include "catch.hpp"
#include "duckdb/formats/array_tokenizer.hpp"

#include <random>
#include <string>
#include <vector>

using namespace duckdb;

namespace {

bool IsSpace(char c) {
	return c == ' ' || (c >= '\t' && c <= '\r');
}

struct DuckDBReference {
	const std::string &buf;
	idx_t pos = 0;
	bool escaped = false;

	bool SkipToCloseQuotes() {
		const char quote = buf[pos];
		pos++;
		while (pos < buf.size()) {
			bool set_escaped = false;
			if (buf[pos] == '\\') {
				if (!escaped) {
					set_escaped = true;
				}
			} else if (buf[pos] == quote && !escaped) {
				return true;
			}
			escaped = set_escaped;
			pos++;
		}
		return false;
	}

	bool SkipToClose() {
		std::vector<char> brackets;
		while (pos < buf.size()) {
			bool set_escaped = false;
			const char c = buf[pos];
			if (c == '"' || c == '\'') {
				if (!escaped && !SkipToCloseQuotes()) {
					return false;
				}
			} else if (c == '{') {
				brackets.push_back('}');
			} else if (c == '(') {
				brackets.push_back(')');
			} else if (c == '[') {
				brackets.push_back(']');
			} else if (c == brackets.back()) {
				brackets.pop_back();
				if (brackets.empty()) {
					return true;
				}
			} else if (c == '\\') {
				set_escaped = true;
			}
			escaped = set_escaped;
			pos++;
		}
		return false;
	}

	bool Transition(idx_t &start, idx_t &end) {
		bool set_escaped = false;
		const char c = buf[pos];
		if (c == '"' || c == '\'') {
			if (start == DConstants::INVALID_INDEX) {
				start = pos;
			}
			if (!escaped && !SkipToCloseQuotes()) {
				return false;
			}
			end = pos;
		} else if (c == '{' || c == '(' || c == '[') {
			if (start == DConstants::INVALID_INDEX) {
				start = pos;
			}
			if (!SkipToClose()) {
				return false;
			}
			end = pos;
		} else if (c == '\\') {
			if (start == DConstants::INVALID_INDEX) {
				start = pos;
			}
			set_escaped = true;
			end = pos;
		} else if (!IsSpace(c)) {
			if (start == DConstants::INVALID_INDEX) {
				start = pos;
			}
			end = pos;
		}
		escaped = set_escaped;
		pos++;
		return true;
	}

	void SkipWhitespace() {
		while (pos < buf.size() && IsSpace(buf[pos])) {
			pos++;
			escaped = false;
		}
	}

	bool Split(char custom_delimiter, std::vector<std::string> &out) {
		const idx_t len = buf.size();
		while (pos < len && IsSpace(buf[pos])) {
			pos++;
		}
		if (pos == len || (buf[pos] != '[' && buf[pos] != '{')) {
			return false;
		}
		const char close = buf[pos] == '[' ? ']' : '}';
		const char delimiter = buf[pos] == '[' ? ',' : custom_delimiter;
		pos++;
		while (pos < len && IsSpace(buf[pos])) {
			pos++;
		}
		bool seen = false;
		while (pos < len) {
			idx_t start = DConstants::INVALID_INDEX;
			idx_t end = 0;
			while (pos < len && buf[pos] != delimiter && buf[pos] != close) {
				if (!Transition(start, end)) {
					return false;
				}
			}
			if (pos == len) {
				return false;
			}
			if (buf[pos] != close || start != DConstants::INVALID_INDEX || seen) {
				out.push_back(start == DConstants::INVALID_INDEX ? std::string() : buf.substr(start, end + 1 - start));
				seen = true;
			}
			if (buf[pos] == close) {
				break;
			}
			pos++;
			SkipWhitespace();
		}
		pos++;
		while (pos < len && IsSpace(buf[pos])) {
			pos++;
		}
		return pos == len;
	}
};

using Parts = std::vector<std::string>;

std::string Slice(const std::string &buf, idx_t start, idx_t end, bool valid) {
	return valid ? buf.substr(start, end + 1 - start) : std::string();
}

bool MapReference(const std::string &buf, Parts &keys, Parts &values) {
	DuckDBReference r {buf};
	auto &pos = r.pos;
	const idx_t len = buf.size();
	r.SkipWhitespace();
	if (pos == len || buf[pos] != '{') {
		return false;
	}
	pos++;
	r.SkipWhitespace();
	if (pos == len) {
		return false;
	}
	if (buf[pos] == '}') {
		pos++;
		r.SkipWhitespace();
		return pos == len;
	}
	while (pos < len) {
		idx_t start = DConstants::INVALID_INDEX;
		idx_t end = 0;
		while (pos < len && buf[pos] != '=') {
			if (!r.Transition(start, end)) {
				return false;
			}
		}
		if (pos == len) {
			return false;
		}
		keys.push_back(Slice(buf, start, end, start != DConstants::INVALID_INDEX));
		start = DConstants::INVALID_INDEX;
		pos++;
		r.SkipWhitespace();
		while (pos < len && buf[pos] != ',' && buf[pos] != '}') {
			if (!r.Transition(start, end)) {
				return false;
			}
		}
		if (pos == len) {
			return false;
		}
		values.push_back(Slice(buf, start, end, start != DConstants::INVALID_INDEX));
		if (buf[pos] == '}') {
			break;
		}
		pos++;
		r.SkipWhitespace();
	}
	pos++;
	r.SkipWhitespace();
	return pos == len;
}

bool StructReference(const std::string &buf, Parts &keys, Parts &values) {
	DuckDBReference r {buf};
	auto &pos = r.pos;
	const idx_t len = buf.size();
	r.SkipWhitespace();
	if (pos == len || (buf[pos] != '{' && buf[pos] != '(')) {
		return false;
	}
	const char end_char = buf[pos] == '{' ? '}' : ')';
	pos++;
	r.SkipWhitespace();
	if (pos == len) {
		return false;
	}
	if (buf[pos] == end_char) {
		pos++;
		r.SkipWhitespace();
		return pos == len;
	}
	while (pos < len) {
		idx_t start = DConstants::INVALID_INDEX;
		idx_t end = 0;
		if (end_char == '}') {
			while (pos < len && buf[pos] != ':') {
				bool set_escaped = false;
				if (r.escaped) {
					if (start == DConstants::INVALID_INDEX) {
						start = pos;
					}
					end = pos;
				} else if (buf[pos] == '"' || buf[pos] == '\'') {
					if (start == DConstants::INVALID_INDEX) {
						start = pos;
					}
					if (!r.SkipToCloseQuotes()) {
						return false;
					}
					end = pos;
				} else if (buf[pos] == '\\') {
					if (start == DConstants::INVALID_INDEX) {
						start = pos;
					}
					set_escaped = true;
					end = pos;
				} else if (!IsSpace(buf[pos])) {
					if (start == DConstants::INVALID_INDEX) {
						start = pos;
					}
					end = pos;
				}
				r.escaped = set_escaped;
				pos++;
			}
			if (pos == len || start == DConstants::INVALID_INDEX) {
				return false;
			}
			keys.push_back(Slice(buf, start, end, true));
			start = DConstants::INVALID_INDEX;
			pos++;
			r.SkipWhitespace();
		}
		while (pos < len && buf[pos] != ',' && buf[pos] != end_char) {
			if (!r.Transition(start, end)) {
				return false;
			}
		}
		if (pos == len) {
			return false;
		}
		values.push_back(Slice(buf, start, end, start != DConstants::INVALID_INDEX));
		if (buf[pos] == end_char) {
			break;
		}
		pos++;
		r.SkipWhitespace();
		if (end_char == ')' && pos < len && buf[pos] == ')') {
			break;
		}
	}
	pos++;
	r.SkipWhitespace();
	return pos == len;
}

bool PostgresReference(std::string_view body, char delim, std::vector<std::pair<std::string, bool>> &out) {
	size_t i = 0;
	const size_t n = body.size();
	while (i < n && IsSpace(body[i])) {
		++i;
	}
	if (i == n) {
		return true;
	}
	while (true) {
		while (i < n && IsSpace(body[i])) {
			++i;
		}
		const size_t start = i;
		bool group = false;
		if (i < n && body[i] == '{') {
			group = true;
			int depth = 0;
			bool in_quote = false;
			for (; i < n; ++i) {
				const char c = body[i];
				if (in_quote) {
					if (c == '\\' && i + 1 < n) {
						++i;
					} else if (c == '"') {
						in_quote = false;
					}
				} else if (c == '"') {
					in_quote = true;
				} else if (c == '{') {
					++depth;
				} else if (c == '}' && --depth == 0) {
					++i;
					break;
				}
			}
			if (depth != 0) {
				return false;
			}
		} else if (i < n && body[i] == '"') {
			++i;
			bool closed = false;
			for (; i < n; ++i) {
				if (body[i] == '\\' && i + 1 < n) {
					++i;
				} else if (body[i] == '"') {
					++i;
					closed = true;
					break;
				}
			}
			if (!closed) {
				return false;
			}
		} else {
			for (; i < n && body[i] != delim; ++i) {
				if (body[i] == '\\' && i + 1 < n) {
					++i;
				}
			}
		}
		size_t end = i;
		while (end > start && IsSpace(body[end - 1])) {
			--end;
		}
		out.emplace_back(std::string(body.substr(start, end - start)), group);
		while (i < n && IsSpace(body[i])) {
			++i;
		}
		if (i >= n) {
			return true;
		}
		if (body[i] != delim) {
			return false;
		}
		++i;
	}
}

std::string RandomText(std::mt19937_64 &rng, const std::string &alphabet, idx_t max_size) {
	std::uniform_int_distribution<idx_t> size_dist(0, max_size);
	std::uniform_int_distribution<idx_t> char_dist(0, alphabet.size() - 1);
	std::string text(size_dist(rng), ' ');
	for (auto &c : text) {
		c = alphabet[char_dist(rng)];
	}
	return text;
}

} // namespace

TEST_CASE("The DuckDB list grammar splits as the scanner it replaced", "[array_tokenizer]") {
	std::mt19937_64 rng(42);
	const std::string alphabet = "[]{}()\"'\\,; a1\t";
	for (idx_t round = 0; round < 400000; round++) {
		std::string text = RandomText(rng, alphabet, 24);
		if (round % 2 == 0) {
			text = (round % 4 == 0 ? "[" : "{") + text + (round % 4 == 0 ? "]" : "}");
		}
		for (const char delimiter : {',', ';'}) {
			std::vector<std::string> expected;
			const bool expected_ok = DuckDBReference {text}.Split(delimiter, expected);
			std::vector<std::string> actual;
			const bool ok = SplitDuckDBList(
			    std::string_view(text), delimiter, [&](std::string_view element) { actual.emplace_back(element); },
			    [] {});
			INFO(text);
			REQUIRE(ok == expected_ok);
			if (ok) {
				REQUIRE(actual == expected);
			}
		}
	}
}

TEST_CASE("The PostgreSQL array grammar splits as the scanner it replaced", "[array_tokenizer]") {
	std::mt19937_64 rng(7);
	const std::string alphabet = "{}\"\\,; a1\t";
	for (idx_t round = 0; round < 400000; round++) {
		const std::string text = RandomText(rng, alphabet, 24);
		for (const char delimiter : {',', ';'}) {
			std::vector<std::pair<std::string, bool>> expected;
			const bool expected_ok = PostgresReference(text, delimiter, expected);
			std::vector<std::pair<std::string, bool>> actual;
			const bool ok =
			    SplitPostgresArray(std::string_view(text), delimiter, [&](std::string_view raw, bool group) {
				    actual.emplace_back(std::string(raw), group);
			    });
			INFO(text);
			REQUIRE(ok == expected_ok);
			if (ok) {
				REQUIRE(actual == expected);
			}
		}
	}
}

TEST_CASE("A deeply nested DuckDB list keeps its brackets past the inline stack", "[array_tokenizer]") {
	const std::string nested = std::string(300, '[') + std::string(300, ']');
	const std::string text = "[" + nested + ", x]";
	std::vector<std::string> expected;
	REQUIRE(DuckDBReference {text}.Split(',', expected));
	std::vector<std::string> actual;
	REQUIRE(SplitDuckDBList(
	    std::string_view(text), ',', [&](std::string_view element) { actual.emplace_back(element); }, [] {}));
	REQUIRE(actual == expected);
}

TEST_CASE("The DuckDB map grammar splits as the scanner it replaced", "[array_tokenizer]") {
	std::mt19937_64 rng(11);
	const std::string alphabet = "[]{}()\"'\\,= a1";
	for (idx_t round = 0; round < 400000; round++) {
		std::string text = RandomText(rng, alphabet, 24);
		if (round % 2 == 0) {
			text = "{" + text + "}";
		}
		Parts expected_keys;
		Parts expected_values;
		const bool expected_ok = MapReference(text, expected_keys, expected_values);
		Parts keys;
		Parts values;
		const bool ok = SplitDuckDBMap(
		    std::string_view(text),
		    [&](std::string_view key) {
			    keys.emplace_back(key);
			    return true;
		    },
		    [&](std::string_view value) { values.emplace_back(value); }, [] {});
		INFO(text);
		REQUIRE(ok == expected_ok);
		if (ok) {
			REQUIRE(keys == expected_keys);
			REQUIRE(values == expected_values);
		}
	}
}

TEST_CASE("The DuckDB struct grammar splits as the scanner it replaced", "[array_tokenizer]") {
	std::mt19937_64 rng(13);
	const std::string alphabet = "[]{}()\"'\\,: a1";
	for (idx_t round = 0; round < 400000; round++) {
		std::string text = RandomText(rng, alphabet, 24);
		if (round % 3 == 0) {
			text = "{" + text + "}";
		} else if (round % 3 == 1) {
			text = "(" + text + ")";
		}
		Parts expected_keys;
		Parts expected_values;
		const bool expected_ok = StructReference(text, expected_keys, expected_values);
		Parts keys;
		Parts values;
		const bool ok = SplitDuckDBStruct(
		    std::string_view(text),
		    [&](std::string_view key) {
			    keys.emplace_back(key);
			    return true;
		    },
		    [&](std::string_view value) {
			    values.emplace_back(value);
			    return true;
		    });
		INFO(text);
		REQUIRE(ok == expected_ok);
		if (ok) {
			REQUIRE(keys == expected_keys);
			REQUIRE(values == expected_values);
		}
	}
}
