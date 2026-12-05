#include "catch.hpp"
#include "duckdb/formats/byte_escaper.hpp"

#include <cctype>
#include <random>
#include <string>

using namespace duckdb;

namespace {

string EscaperField(std::mt19937 &rng, const char *alphabet, idx_t letters, idx_t max_size) {
	string field(rng() % max_size, 'a');
	for (auto &c : field) {
		c = alphabet[rng() % letters];
	}
	return field;
}

} // namespace

TEST_CASE("Byte sets hold ranges sharing low-nibble patterns", "[byte_escaper]") {
	ByteSet set;
	set.AddRange('\0', '\x1f');
	set.AddRange('\x7f', '\xff');
	set.Add('\\');
	set.Add('"');
	set.Add('|');
	const idx_t sizes[] = {1, 17, 64, 65, 200};
	for (unsigned value = 0; value < 256; value++) {
		const char byte = static_cast<char>(value);
		const bool expected = value < 0x20 || value >= 0x7f || byte == '\\' || byte == '"' || byte == '|';
		for (const idx_t size : sizes) {
			string field(size, 'a');
			field[size - 1] = byte;
			INFO("value " << value << " size " << size);
			REQUIRE(set.In(field) == expected);
			REQUIRE(set.Find(field, 0) == (expected ? size - 1 : size));
		}
	}
	ByteSet punctuation;
	punctuation.AddRange('!', '/');
	punctuation.AddRange(':', '@');
	punctuation.AddRange('[', '`');
	punctuation.AddRange('{', '~');
	for (unsigned value = 0; value < 256; value++) {
		const bool expected = value < 0x80 && ispunct(static_cast<int>(value));
		REQUIRE(punctuation.In(string(1, static_cast<char>(value))) == expected);
	}
}

TEST_CASE("Escaped bytes are sized and written with substitutions of any length", "[byte_escaper]") {
	std::mt19937 rng(11);
	const char alphabet[] = {'a', 'b', '|', '\n', '\r', '"'};
	const ByteSet specials("|\n\r");
	const auto substitute = [](char *out, char byte) {
		switch (byte) {
		case '|':
			out[0] = '\\';
			out[1] = '|';
			return out + 2;
		case '\n':
			memcpy(out, "<br>", 4);
			return out + 4;
		default:
			return out;
		}
	};
	const auto extra = [](char byte) -> int64_t {
		return byte == '|' ? 1 : byte == '\n' ? 3 : -1;
	};
	for (idx_t round = 0; round < 2000; round++) {
		const auto field = EscaperField(rng, alphabet, sizeof(alphabet), 300);
		string expected;
		for (const char c : field) {
			if (c == '|') {
				expected += "\\|";
			} else if (c == '\n') {
				expected += "<br>";
			} else if (c != '\r') {
				expected += c;
			}
		}
		INFO("round " << round);
		REQUIRE(EscapedSize(field, specials, extra) == expected.size());
		string written(expected.size(), '\0');
		REQUIRE(WriteEscaped(&written[0], field, specials, substitute) == written.data() + written.size());
		REQUIRE(written == expected);
	}
}

TEST_CASE("Specials are prefixed in place with or without a lead", "[byte_escaper]") {
	std::mt19937 rng(5);
	const char alphabet[] = {'a', ',', 'b', '\t'};
	for (idx_t round = 0; round < 2000; round++) {
		const auto field = EscaperField(rng, alphabet, sizeof(alphabet), 300);
		const idx_t lead = rng() % 3;
		const auto match = MatchAny(',');
		string expected;
		for (const char c : field) {
			if (c == ',') {
				expected += '\\';
			}
			expected += c;
		}
		const idx_t specials = CountSpecials(field, match);
		REQUIRE(field.size() + specials == expected.size());
		string written(expected.size(), '\0');
		REQUIRE(WritePrefixed(&written[0], field, match, '\\') == written.data() + written.size());
		REQUIRE(written == expected);
		string in_place = field;
		in_place.resize(lead + expected.size());
		PrefixInPlace(&in_place[0], field.size(), specials, lead, match, '\\');
		INFO("round " << round << " lead " << lead);
		REQUIRE(in_place.substr(lead) == expected);
	}
}

TEST_CASE("Rewrites consume escape sequences across block boundaries", "[byte_escaper]") {
	std::mt19937 rng(23);
	const char alphabet[] = {'a', '\\', 'b', '\\'};
	for (idx_t round = 0; round < 2000; round++) {
		const auto field = EscaperField(rng, alphabet, sizeof(alphabet), 300);
		string expected;
		for (idx_t i = 0; i < field.size(); i++) {
			if (field[i] == '\\' && i + 1 < field.size()) {
				i++;
			}
			expected += field[i];
		}
		string written(field.size(), '\0');
		const char *end = RewriteSpecials(&written[0], field, MatchAny('\\'), [&](char *&out, idx_t at) -> idx_t {
			if (at + 1 < field.size()) {
				*out++ = field[at + 1];
				return at + 2;
			}
			*out++ = '\\';
			return at + 1;
		});
		INFO("round " << round);
		REQUIRE(string(written.data(), static_cast<size_t>(end - written.data())) == expected);
	}
}
