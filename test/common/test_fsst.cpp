#include "catch.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "fsst.h"
#include "fsst12.h"

#include <algorithm>
#include <cstring>
#include <string>

using namespace duckdb;

namespace {

struct FSSTEncoderDeleter {
	void operator()(duckdb_fsst_encoder_t *encoder) const {
		duckdb_fsst_destroy(encoder);
	}
};

vector<uint8_t> GreedyFSST(const vector<uint8_t> &input, const duckdb_fsst_decoder_t &decoder) {
	vector<uint8_t> result;
	for (idx_t offset = 0; offset < input.size();) {
		idx_t match_length = 0;
		uint8_t match_code = FSST_ESC;
		for (idx_t code = 0; code < FSST_ESC; code++) {
			auto length = decoder.len[code];
			if (length > match_length && length <= input.size() - offset &&
			    memcmp(input.data() + offset, &decoder.symbol[code], length) == 0) {
				match_length = length;
				match_code = NumericCast<uint8_t>(code);
			}
		}
		result.push_back(match_code);
		if (match_length == 0) {
			result.push_back(input[offset++]);
		} else {
			offset += match_length;
		}
	}
	return result;
}

vector<string> FsstCorpus() {
	vector<string> strings;
	uint64_t state = 0x9E3779B97F4A7C15ULL;
	const auto next = [&]() {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		return state;
	};
	for (uint64_t i = 0; i < 2000; i++) {
		string s = "https://example.org/catalog/item-" + std::to_string(i % 300) + "/";
		const auto tail = next() % 40;
		for (uint64_t k = 0; k < tail; k++) {
			s += static_cast<char>(next() % 256);
		}
		strings.push_back(std::move(s));
	}
	strings.emplace_back();
	strings.emplace_back(1, '\xff');
	strings.emplace_back(200, 'a');
	return strings;
}

struct FsstInputs {
	explicit FsstInputs(const vector<string> &strings) {
		for (auto &s : strings) {
			lengths.push_back(s.size());
			pointers.push_back(reinterpret_cast<const unsigned char *>(s.data()));
		}
	}
	vector<size_t> lengths;
	vector<const unsigned char *> pointers;
};

vector<string> FsstCompress(duckdb_fsst_encoder_t *encoder, vector<string> &strings, size_t size) {
	vector<size_t> lengths;
	vector<unsigned char *> pointers;
	for (auto &s : strings) {
		lengths.push_back(s.size());
		pointers.push_back(reinterpret_cast<unsigned char *>(s.data()));
	}
	vector<unsigned char> out(size);
	vector<size_t> out_lengths(strings.size());
	vector<unsigned char *> out_strings(strings.size());
	const auto count = duckdb_fsst_compress(encoder, strings.size(), lengths.data(), pointers.data(), out.size(),
	                                        out.data(), out_lengths.data(), out_strings.data());
	REQUIRE(count <= strings.size());
	vector<string> compressed;
	auto *next = out.data();
	for (size_t i = 0; i < count; i++) {
		REQUIRE(out_strings[i] == next);
		next += out_lengths[i];
		compressed.emplace_back(reinterpret_cast<const char *>(out_strings[i]), out_lengths[i]);
	}
	REQUIRE(next <= out.data() + out.size());
	return compressed;
}

vector<string> FsstCompressEachAlone(duckdb_fsst_encoder_t *encoder, const vector<string> &strings) {
	vector<string> compressed;
	for (auto &s : strings) {
		vector<string> one {s};
		auto alone = FsstCompress(encoder, one, 2 * s.size() + 7);
		REQUIRE(alone.size() == 1);
		compressed.push_back(std::move(alone[0]));
	}
	return compressed;
}

size_t FsstStringsThatFit(const vector<string> &strings, const vector<string> &compressed, size_t size) {
	size_t used = 0;
	for (size_t i = 0; i < strings.size(); i++) {
		if (2 * strings[i].size() + 7 > size - used) {
			return i;
		}
		used += compressed[i].size();
	}
	return strings.size();
}

size_t FsstRoomBefore(const vector<string> &strings, const vector<string> &compressed, size_t stop) {
	size_t size = 2 * strings[stop].size() + 6;
	for (size_t i = 0; i < stop; i++) {
		size += compressed[i].size();
	}
	return size;
}

vector<string> FsstRunsOfShortAndLongStrings() {
	const auto corpus = FsstCorpus();
	uint64_t state = 0x6A09E667F3BCC909ULL;
	const auto long_string = [&](size_t length) {
		string s;
		while (s.size() < length) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			s += "/item-" + std::to_string(state % 1000);
		}
		s.resize(length);
		return s;
	};
	vector<string> strings(corpus.begin(), corpus.begin() + 100);
	strings.push_back(long_string(512));
	strings.push_back(long_string(511));
	strings.insert(strings.end(), corpus.begin() + 100, corpus.begin() + 180);
	for (size_t length : {600, 2000, 5000}) {
		strings.push_back(long_string(length));
	}
	strings.insert(strings.end(), corpus.begin() + 180, corpus.end());
	return strings;
}

} // namespace

TEST_CASE("FSST uses the longest symbol across former chunk boundaries", "[fsst]") {
	const string pattern = "abcdefgh";
	vector<uint8_t> training(32768);
	for (idx_t i = 0; i < training.size(); i++) {
		training[i] = static_cast<uint8_t>(pattern[i % pattern.size()]);
	}
	auto training_size = training.size();
	auto training_ptr = training.data();
	unique_ptr<duckdb_fsst_encoder_t, FSSTEncoderDeleter> encoder(
	    duckdb_fsst_create(1, &training_size, &training_ptr, 0));
	REQUIRE(encoder);
	auto decoder = duckdb_fsst_decoder(encoder.get());

	// Ensure a multi-byte symbol crosses byte 511 in the long inputs.
	bool has_full_symbol = false;
	for (idx_t code = 0; code < FSST_ESC; code++) {
		if (decoder.len[code] == pattern.size() && memcmp(&decoder.symbol[code], pattern.data(), pattern.size()) == 0) {
			has_full_symbol = true;
		}
	}
	REQUIRE(has_full_symbol);

	for (idx_t length : {0, 1, 7, 8, 9, 510, 511, 512, 513, 520, 528, 1022, 1023, 1024, 1025, 4096}) {
		for (idx_t start = 0; start < pattern.size(); start++) {
			CAPTURE(length, start);
			// Keep the address valid for an empty input, too.
			vector<uint8_t> input(length ? length : 1);
			for (idx_t i = 0; i < length; i++) {
				input[i] = static_cast<uint8_t>(pattern[(i + start) % pattern.size()]);
			}
			auto input_ptr = input.data();
			auto input_size = input.size();
			if (length == 0) {
				input_size = 0;
			}
			vector<uint8_t> compressed(2 * length + 7);
			auto compressed_size = compressed.size();
			uint8_t *compressed_ptr = nullptr;
			REQUIRE(duckdb_fsst_compress(encoder.get(), 1, &input_size, &input_ptr, compressed.size(),
			                             compressed.data(), &compressed_size, &compressed_ptr) == 1);
			input.resize(length);
			compressed.resize(compressed_size);
			REQUIRE(compressed == GreedyFSST(input, decoder));

			vector<uint8_t> decoded(length + 8);
			REQUIRE(duckdb_fsst_decompress(&decoder, compressed.size(), compressed.data(), decoded.size(),
			                               decoded.data()) == length);
			decoded.resize(length);
			REQUIRE(decoded == input);
		}
	}
}

TEST_CASE("FSST decompresses the start of every string", "[fsst]") {
	const auto strings = FsstCorpus();
	FsstInputs in(strings);
	auto *encoder =
	    duckdb_fsst_create(strings.size(), in.lengths.data(), const_cast<unsigned char **>(in.pointers.data()), 0);
	REQUIRE(encoder);
	vector<unsigned char> out(1 << 20);
	vector<size_t> out_lengths(strings.size());
	vector<unsigned char *> out_strings(strings.size());
	REQUIRE(duckdb_fsst_compress(encoder, strings.size(), in.lengths.data(),
	                             const_cast<unsigned char **>(in.pointers.data()), out.size(), out.data(),
	                             out_lengths.data(), out_strings.data()) == strings.size());
	unsigned char table[FSST_MAXHEADER];
	const auto table_size = duckdb_fsst_export(encoder, table);
	duckdb_fsst_decoder_t decoder;
	REQUIRE(duckdb_fsst_import(&decoder, table, table_size) == table_size);
	vector<unsigned char> buffer(1024);
	for (size_t i = 0; i < strings.size(); i++) {
		const auto &expected = strings[i];
		for (size_t want : {size_t(0), size_t(1), size_t(3), size_t(8), size_t(9), size_t(33), expected.size(),
		                    expected.size() + 5}) {
			const auto written =
			    duckdb_fsst_decompress_prefix(&decoder, out_lengths[i], out_strings[i], want, buffer.data());
			REQUIRE(written <= want + 31);
			const auto have = MinValue(written, expected.size());
			REQUIRE(have >= MinValue(want, expected.size()));
			REQUIRE(string(reinterpret_cast<const char *>(buffer.data()), have) == expected.substr(0, have));
		}
	}
	const unsigned char escape_without_literal[] = {255};
	REQUIRE(duckdb_fsst_decompress_prefix(&decoder, 1, escape_without_literal, 8, buffer.data()) ==
	        DUCKDB_FSST_DECOMPRESS_INVALID_INPUT);
	duckdb_fsst_destroy(encoder);
}

TEST_CASE("FSST12 round trips through copies of its encoder and decoder", "[fsst]") {
	const auto strings = FsstCorpus();
	FsstInputs in(strings);
	auto *encoder = duckdb_fsst12_create(strings.size(), in.lengths.data(), in.pointers.data(), 0);
	REQUIRE(encoder);
	auto *copy = duckdb_fsst12_duplicate(encoder);
	REQUIRE(copy);
	vector<unsigned char> out(1 << 20);
	vector<size_t> out_lengths(strings.size());
	vector<unsigned char *> out_strings(strings.size());
	REQUIRE(duckdb_fsst12_compress(copy, strings.size(), in.lengths.data(), in.pointers.data(), out.size(), out.data(),
	                               out_lengths.data(), out_strings.data()) == strings.size());
	vector<unsigned char> table(FSST12_MAXHEADER);
	const auto table_size = duckdb_fsst12_export(encoder, table.data());
	duckdb_fsst12_decoder_t imported;
	REQUIRE(duckdb_fsst12_import(&imported, table.data(), table_size) == table_size);
	auto from_encoder = duckdb_fsst12_decoder(encoder);
	vector<unsigned char> buffer(1024);
	for (auto *decoder : {&imported, &from_encoder}) {
		for (size_t i = 0; i < strings.size(); i++) {
			const auto &expected = strings[i];
			const auto size =
			    duckdb_fsst12_decompress(decoder, out_lengths[i], out_strings[i], buffer.size(), buffer.data());
			REQUIRE(string(reinterpret_cast<const char *>(buffer.data()), size) == expected);
			for (size_t want : {size_t(1), size_t(7), size_t(16), expected.size(), expected.size() + 3}) {
				const auto written =
				    duckdb_fsst12_decompress_prefix(decoder, out_lengths[i], out_strings[i], want, buffer.data());
				REQUIRE(written <= want + 15);
				const auto have = MinValue(written, expected.size());
				REQUIRE(have >= MinValue(want, expected.size()));
				REQUIRE(string(reinterpret_cast<const char *>(buffer.data()), have) == expected.substr(0, have));
			}
		}
	}
	const unsigned char one_byte[] = {1};
	REQUIRE(duckdb_fsst12_decompress(&imported, 1, one_byte, buffer.size(), buffer.data()) ==
	        DUCKDB_FSST12_DECOMPRESS_INVALID_INPUT);
	REQUIRE(duckdb_fsst12_decompress_prefix(&imported, 1, one_byte, 8, buffer.data()) ==
	        DUCKDB_FSST12_DECOMPRESS_INVALID_INPUT);
	duckdb_fsst12_destroy(copy);
	duckdb_fsst12_destroy(encoder);
}

TEST_CASE("FSST12 refuses damaged symbol tables", "[fsst]") {
	const auto strings = FsstCorpus();
	FsstInputs in(strings);
	auto *encoder = duckdb_fsst12_create(strings.size(), in.lengths.data(), in.pointers.data(), 0);
	REQUIRE(encoder);
	vector<unsigned char> table(FSST12_MAXHEADER);
	const auto table_size = duckdb_fsst12_export(encoder, table.data());
	duckdb_fsst12_destroy(encoder);
	REQUIRE(table_size > 25);
	duckdb_fsst12_decoder_t decoder;
	REQUIRE(duckdb_fsst12_import(&decoder, table.data(), 23) == DUCKDB_FSST12_IMPORT_OUT_OF_BOUNDS);
	REQUIRE(duckdb_fsst12_import(&decoder, table.data(), 25) == DUCKDB_FSST12_IMPORT_OUT_OF_BOUNDS);
	REQUIRE(duckdb_fsst12_import(&decoder, table.data(), table_size - 1) == DUCKDB_FSST12_IMPORT_OUT_OF_BOUNDS);
	auto damaged = table;
	damaged[4] ^= 0x01;
	REQUIRE(duckdb_fsst12_import(&decoder, damaged.data(), table_size) == DUCKDB_FSST12_IMPORT_VERSION_MISMATCH);
	damaged = table;
	const uint16_t too_many = 4097;
	memcpy(damaged.data() + 8, &too_many, sizeof(too_many));
	REQUIRE(duckdb_fsst12_import(&decoder, damaged.data(), table_size) == DUCKDB_FSST12_IMPORT_OUT_OF_BOUNDS);
	damaged = table;
	damaged[24] = 0;
	REQUIRE(duckdb_fsst12_import(&decoder, damaged.data(), table_size) == DUCKDB_FSST12_IMPORT_OUT_OF_BOUNDS);
	damaged[24] = 9;
	REQUIRE(duckdb_fsst12_import(&decoder, damaged.data(), table_size) == DUCKDB_FSST12_IMPORT_OUT_OF_BOUNDS);
}

TEST_CASE("FSST12 decompresses into buffers shorter than the string", "[fsst]") {
	const auto strings = FsstCorpus();
	FsstInputs in(strings);
	auto *encoder = duckdb_fsst12_create(strings.size(), in.lengths.data(), in.pointers.data(), 0);
	REQUIRE(encoder);
	vector<unsigned char> out(1 << 20);
	vector<size_t> out_lengths(strings.size());
	vector<unsigned char *> out_strings(strings.size());
	REQUIRE(duckdb_fsst12_compress(encoder, strings.size(), in.lengths.data(), in.pointers.data(), out.size(),
	                               out.data(), out_lengths.data(), out_strings.data()) == strings.size());
	auto decoder = duckdb_fsst12_decoder(encoder);
	duckdb_fsst12_destroy(encoder);
	constexpr unsigned char CANARY = 0xAB;
	for (size_t i = 0; i < strings.size(); i++) {
		const auto &expected = strings[i];
		for (size_t size : {size_t(0), size_t(1), expected.size() / 2,
		                    expected.size() - MinValue<size_t>(expected.size(), 1), expected.size()}) {
			vector<unsigned char> buffer(size + 16, CANARY);
			const auto written =
			    duckdb_fsst12_decompress(&decoder, out_lengths[i], out_strings[i], size, buffer.data());
			REQUIRE(written == expected.size());
			const auto kept = MinValue(size, expected.size());
			REQUIRE(string(reinterpret_cast<const char *>(buffer.data()), kept) == expected.substr(0, kept));
			REQUIRE(std::all_of(buffer.begin() + kept, buffer.end(), [](unsigned char c) { return c == CANARY; }));
		}
	}
}

TEST_CASE("FSST12 refuses a symbol table that ends after its header", "[fsst]") {
	const auto strings = FsstCorpus();
	FsstInputs in(strings);
	auto *encoder = duckdb_fsst12_create(strings.size(), in.lengths.data(), in.pointers.data(), 0);
	REQUIRE(encoder);
	vector<unsigned char> table(FSST12_MAXHEADER);
	const auto table_size = duckdb_fsst12_export(encoder, table.data());
	duckdb_fsst12_destroy(encoder);
	REQUIRE(table_size > 24);
	duckdb_fsst12_decoder_t decoder;
	REQUIRE(duckdb_fsst12_import(&decoder, table.data(), 24) == DUCKDB_FSST12_IMPORT_OUT_OF_BOUNDS);
}

TEST_CASE("FSST refuses an escape that ends a block of four codes", "[fsst]") {
	const auto strings = FsstCorpus();
	FsstInputs in(strings);
	auto *encoder =
	    duckdb_fsst_create(strings.size(), in.lengths.data(), const_cast<unsigned char **>(in.pointers.data()), 0);
	REQUIRE(encoder);
	unsigned char table[FSST_MAXHEADER];
	const auto table_size = duckdb_fsst_export(encoder, table);
	duckdb_fsst_destroy(encoder);
	duckdb_fsst_decoder_t decoder;
	REQUIRE(duckdb_fsst_import(&decoder, table, table_size) == table_size);
	vector<unsigned char> buffer(64);
	const unsigned char escape_ending_a_block[] = {1, 2, 3, 255};
	REQUIRE(duckdb_fsst_decompress_prefix(&decoder, sizeof(escape_ending_a_block), escape_ending_a_block, 8,
	                                      buffer.data()) == DUCKDB_FSST_DECOMPRESS_INVALID_INPUT);
}

TEST_CASE("FSST encodes runs of short and long strings as it encodes each string alone", "[fsst]") {
	auto strings = FsstRunsOfShortAndLongStrings();
	FsstInputs in(strings);
	auto *encoder =
	    duckdb_fsst_create(strings.size(), in.lengths.data(), const_cast<unsigned char **>(in.pointers.data()), 0);
	REQUIRE(encoder);
	const auto expected = FsstCompressEachAlone(encoder, strings);
	size_t total = 0;
	for (auto &s : strings) {
		total += s.size();
	}
	const auto compressed = FsstCompress(encoder, strings, 2 * total + 7);
	REQUIRE(compressed.size() == strings.size());
	auto decoder = duckdb_fsst_decoder(encoder);
	duckdb_fsst_destroy(encoder);
	vector<unsigned char> buffer(5000 + 32);
	for (size_t i = 0; i < strings.size(); i++) {
		REQUIRE(compressed[i] == expected[i]);
		const auto size = duckdb_fsst_decompress(&decoder, compressed[i].size(),
		                                         reinterpret_cast<const unsigned char *>(compressed[i].data()),
		                                         buffer.size(), buffer.data());
		REQUIRE(string(reinterpret_cast<const char *>(buffer.data()), size) == strings[i]);
	}
}

TEST_CASE("FSST stops at the first string its output buffer may not hold", "[fsst]") {
	auto strings = FsstRunsOfShortAndLongStrings();
	FsstInputs in(strings);
	auto *encoder =
	    duckdb_fsst_create(strings.size(), in.lengths.data(), const_cast<unsigned char **>(in.pointers.data()), 0);
	REQUIRE(encoder);
	const auto expected = FsstCompressEachAlone(encoder, strings);
	for (size_t stop : {size_t(50), size_t(101), size_t(183)}) {
		const auto room = FsstRoomBefore(strings, expected, stop);
		REQUIRE(FsstStringsThatFit(strings, expected, room) == stop);
		REQUIRE(FsstStringsThatFit(strings, expected, room + 1) > stop);
		for (auto size : {room, room + 1}) {
			const auto compressed = FsstCompress(encoder, strings, size);
			REQUIRE(compressed.size() == FsstStringsThatFit(strings, expected, size));
			for (size_t i = 0; i < compressed.size(); i++) {
				REQUIRE(compressed[i] == expected[i]);
			}
		}
	}
	duckdb_fsst_destroy(encoder);
}

TEST_CASE("FSST compresses more long strings than one SIMD buffer holds", "[fsst]") {
	vector<string> strings;
	uint64_t state = 0x2545F4914F6CDD1DULL;
	for (uint64_t i = 0; i < 600; i++) {
		string s = "row-" + std::to_string(i) + "-";
		while (s.size() < 511) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			s += static_cast<char>('a' + state % 8);
		}
		strings.push_back(std::move(s));
	}
	FsstInputs in(strings);
	auto *encoder =
	    duckdb_fsst_create(strings.size(), in.lengths.data(), const_cast<unsigned char **>(in.pointers.data()), 0);
	REQUIRE(encoder);
	vector<unsigned char> out(2 * 600 * 512);
	vector<size_t> out_lengths(strings.size());
	vector<unsigned char *> out_strings(strings.size());
	REQUIRE(duckdb_fsst_compress(encoder, strings.size(), in.lengths.data(),
	                             const_cast<unsigned char **>(in.pointers.data()), out.size(), out.data(),
	                             out_lengths.data(), out_strings.data()) == strings.size());
	unsigned char table[FSST_MAXHEADER];
	const auto table_size = duckdb_fsst_export(encoder, table);
	duckdb_fsst_destroy(encoder);
	duckdb_fsst_decoder_t decoder;
	REQUIRE(duckdb_fsst_import(&decoder, table, table_size) == table_size);
	vector<unsigned char> buffer(1024);
	for (size_t i = 0; i < strings.size(); i++) {
		const auto size =
		    duckdb_fsst_decompress(&decoder, out_lengths[i], out_strings[i], buffer.size(), buffer.data());
		REQUIRE(string(reinterpret_cast<const char *>(buffer.data()), size) == strings[i]);
	}
}
