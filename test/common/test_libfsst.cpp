#include "catch.hpp"
#include "libfsst.hpp"

#include <algorithm>
#include <string>
#include <vector>

using std::string;
using std::vector;

namespace {

vector<string> KernelCorpus() {
	vector<string> strings;
	uint64_t state = 0xBB67AE8584CAA73BULL;
	const auto next = [&]() {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		return state;
	};
	for (uint64_t i = 0; i < 1500; i++) {
		string s = "https://example.org/catalog/item-" + std::to_string(i % 300) + "/";
		const auto tail = next() % 60;
		for (uint64_t k = 0; k < tail; k++) {
			s += static_cast<char>(next() % 256);
		}
		strings.push_back(std::move(s));
	}
	strings.emplace_back(511, 'z');
	strings.emplace_back();
	strings.emplace_back(1, 'h');
	return strings;
}

struct Batch {
	explicit Batch(vector<string> &strings) {
		for (auto &s : strings) {
			lengths.push_back(s.size());
			pointers.push_back(reinterpret_cast<libfsst::u8 *>(s.data()));
			total += s.size();
		}
	}
	vector<size_t> lengths;
	vector<libfsst::u8 *> pointers;
	size_t total = 0;
};

vector<string> CompressEachAlone(duckdb_fsst_encoder_t *encoder, vector<string> &strings) {
	vector<string> compressed;
	for (auto &s : strings) {
		size_t length = s.size();
		auto *input = reinterpret_cast<unsigned char *>(s.data());
		vector<unsigned char> out(2 * length + 7);
		size_t out_length = 0;
		unsigned char *out_string = nullptr;
		REQUIRE(duckdb_fsst_compress(encoder, 1, &length, &input, out.size(), out.data(), &out_length, &out_string) ==
		        1);
		compressed.emplace_back(reinterpret_cast<const char *>(out_string), out_length);
	}
	return compressed;
}

vector<string> CompressSimd(duckdb_fsst_encoder_t *encoder, vector<string> &strings, size_t size, int unroll) {
	auto &e = *reinterpret_cast<libfsst::Encoder *>(encoder);
	Batch in(strings);
	constexpr libfsst::u8 UNTOUCHED = 0xA5;
	vector<libfsst::u8> out(size + 2 * in.total, UNTOUCHED);
	vector<size_t> out_lengths(strings.size());
	vector<libfsst::u8 *> out_strings(strings.size());
	const auto count =
	    libfsst::compressSIMD(*e.symbolTable, e.simdbuf, strings.size(), in.lengths.data(), in.pointers.data(), size,
	                          out.data(), out_lengths.data(), out_strings.data(), unroll);
	REQUIRE(count <= strings.size());
	vector<string> compressed;
	auto *next = out.data();
	for (size_t i = 0; i < count; i++) {
		REQUIRE(out_strings[i] == next);
		next += out_lengths[i];
		compressed.emplace_back(reinterpret_cast<const char *>(out_strings[i]), out_lengths[i]);
	}
	REQUIRE(next <= out.data() + size);
	REQUIRE(std::all_of(out.begin() + static_cast<std::ptrdiff_t>(size), out.end(),
	                    [](const libfsst::u8 byte) { return byte == UNTOUCHED; }));
	return compressed;
}

size_t StringsThatFit(const vector<string> &strings, const vector<string> &compressed, size_t size) {
	size_t used = 0;
	for (size_t i = 0; i < strings.size(); i++) {
		if (2 * strings[i].size() + 7 > size - used) {
			return i;
		}
		used += compressed[i].size();
	}
	return strings.size();
}

size_t RoomBefore(const vector<string> &strings, const vector<string> &compressed, size_t stop) {
	size_t size = 2 * strings[stop].size() + 6;
	for (size_t i = 0; i < stop; i++) {
		size += compressed[i].size();
	}
	return size;
}

vector<string> Prefix(const vector<string> &strings, size_t count) {
	return vector<string>(strings.begin(), strings.begin() + static_cast<std::ptrdiff_t>(count));
}

vector<string> Decompress(duckdb_fsst_encoder_t *encoder, const vector<string> &strings,
                          const vector<string> &compressed) {
	auto decoder = duckdb_fsst_decoder(encoder);
	vector<string> decompressed;
	for (size_t i = 0; i < compressed.size(); i++) {
		string out(strings[i].size() + 16, '\0');
		const auto length = duckdb_fsst_decompress(&decoder, compressed[i].size(),
		                                           reinterpret_cast<const unsigned char *>(compressed[i].data()),
		                                           out.size(), reinterpret_cast<unsigned char *>(out.data()));
		out.resize(std::min<size_t>(length, out.size()));
		decompressed.push_back(std::move(out));
	}
	return decompressed;
}

} // namespace

TEST_CASE("FSST encodes SIMD batches as each string alone, at any kernel unroll", "[fsst]") {
	auto strings = KernelCorpus();
	Batch in(strings);
	auto *encoder = duckdb_fsst_create(strings.size(), in.lengths.data(), in.pointers.data(), 0);
	REQUIRE(encoder);
	const auto expected = CompressEachAlone(encoder, strings);

	vector<string> sparse(600);
	for (size_t i = 0; i < 20; i++) {
		sparse[i * 29 + 4] = strings[i * 71];
	}
	sparse[511] = strings[1500];
	REQUIRE(sparse[511].size() == 511);
	const auto sparse_expected = CompressEachAlone(encoder, sparse);
	const auto sparse_size = 2 * Batch(sparse).total + 7;

	auto few = Prefix(strings, 25);
	const auto few_expected = Prefix(expected, 25);
	const auto few_stop = StringsThatFit(few, few_expected, RoomBefore(few, few_expected, 10));
	REQUIRE(few_stop > 0);
	const auto few_room = RoomBefore(few, few_expected, few_stop);
	REQUIRE(StringsThatFit(few, few_expected, few_room) == few_stop);

	const auto stop = StringsThatFit(strings, expected, RoomBefore(strings, expected, 700));
	REQUIRE(stop > 512);
	const auto room = RoomBefore(strings, expected, stop);
	REQUIRE(StringsThatFit(strings, expected, room) == stop);

	for (int unroll : {1, 2, 3}) {
		CHECK(CompressSimd(encoder, sparse, sparse_size, unroll) == sparse_expected);
		CHECK(CompressSimd(encoder, few, few_room, unroll) == Prefix(few_expected, few_stop));
		CHECK(CompressSimd(encoder, few, few_room + 1, unroll) ==
		      Prefix(few_expected, StringsThatFit(few, few_expected, few_room + 1)));
		if (!libfsst::fsst_hasAVX512()) {
			continue;
		}
		CHECK(CompressSimd(encoder, strings, 2 * in.total + 7, unroll) == expected);
		CHECK(CompressSimd(encoder, strings, room, unroll) == Prefix(expected, stop));
	}
	duckdb_fsst_destroy(encoder);
}

TEST_CASE("FSST's SIMD batches of incompressible strings stay inside a buffer of their own size", "[fsst]") {
	vector<string> sample(200, string(100, 'a'));
	Batch sample_in(sample);
	auto *encoder = duckdb_fsst_create(sample.size(), sample_in.lengths.data(), sample_in.pointers.data(), 0);
	REQUIRE(encoder);

	vector<string> strings;
	for (size_t i = 0; i < 1020; i++) {
		string s;
		for (size_t k = 0; k < 511; k++) {
			s += static_cast<char>(0x80 + (i * 7 + k) % 100);
		}
		strings.push_back(std::move(s));
	}
	const auto expected = CompressEachAlone(encoder, strings);
	REQUIRE(expected[0].size() == 2 * strings[0].size());

	const auto size = Batch(strings).total + 8;
	const auto fitting = StringsThatFit(strings, expected, size);
	REQUIRE(fitting == 510);
	for (int unroll : {1, 2, 3}) {
		if (libfsst::fsst_hasAVX512()) {
			CHECK(CompressSimd(encoder, strings, size, unroll) == Prefix(expected, fitting));
		}
	}
	duckdb_fsst_destroy(encoder);
}

TEST_CASE("FSST's symbols never contain the byte that ends a string", "[fsst]") {
	constexpr size_t SAMPLED_LINE = 37;
	for (int rarest : {100, 200}) {
		const string sequence = {10, 11, 12, 13, 14, 15, 16, static_cast<char>(rarest)};
		string filler;
		for (int byte = 0; byte < 256; byte++) {
			if (byte != rarest) {
				filler.append(byte >= sequence.front() && byte <= sequence[6] ? 5 : 42, static_cast<char>(byte));
			}
		}
		uint64_t state = 0x6A09E667F3BCC909ULL;
		for (size_t i = filler.size() - 1; i > 0; i--) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			std::swap(filler[i], filler[state % (i + 1)]);
		}
		vector<string> strings;
		for (size_t offset = 0; offset < filler.size(); offset += 36) {
			if (strings.size() == SAMPLED_LINE) {
				string repeated;
				for (int i = 0; i < 40; i++) {
					repeated += sequence;
				}
				strings.push_back(std::move(repeated));
			}
			strings.push_back(filler.substr(offset, 36));
		}
		strings.push_back(sequence.substr(0, 7));

		Batch in(strings);
		auto *encoder = duckdb_fsst_create(strings.size(), in.lengths.data(), in.pointers.data(), 0);
		REQUIRE(encoder);
		REQUIRE(reinterpret_cast<libfsst::Encoder *>(encoder)->symbolTable->terminator == rarest);
		CHECK(Decompress(encoder, strings, CompressEachAlone(encoder, strings)) == strings);
		CHECK(Decompress(encoder, strings, CompressSimd(encoder, strings, 2 * in.total + 7, 3)) == strings);
		duckdb_fsst_destroy(encoder);
	}
}

TEST_CASE("FSST's C++ entry points encode as its C API, whatever their flags", "[fsst]") {
	auto strings = KernelCorpus();
	strings.emplace_back(2000, 'q');
	Batch in(strings);
	auto *encoder = duckdb_fsst_create(strings.size(), in.lengths.data(), in.pointers.data(), 0);
	REQUIRE(encoder);
	auto &e = *reinterpret_cast<libfsst::Encoder *>(encoder);
	for (size_t size : {2 * in.total + 7, size_t(5000)}) {
		vector<libfsst::u8> out(size);
		vector<size_t> out_lengths(strings.size());
		vector<libfsst::u8 *> out_strings(strings.size());
		const auto compressed = [&](size_t count) {
			vector<string> result;
			for (size_t i = 0; i < count; i++) {
				result.emplace_back(reinterpret_cast<const char *>(out_strings[i]), out_lengths[i]);
			}
			return result;
		};
		const auto count = duckdb_fsst_compress(encoder, strings.size(), in.lengths.data(), in.pointers.data(), size,
		                                        out.data(), out_lengths.data(), out_strings.data());
		CHECK((size == 5000 ? count < strings.size() : count == strings.size()));
		const auto expected = compressed(count);
		for (int simd : {0, 1, 2, 3}) {
			for (bool no_suffix_opt : {false, true}) {
				for (bool avoid_branch : {false, true}) {
					REQUIRE(libfsst::compressImpl(&e, strings.size(), in.lengths.data(), in.pointers.data(), size,
					                              out.data(), out_lengths.data(), out_strings.data(), no_suffix_opt,
					                              avoid_branch, simd) == count);
					CHECK(compressed(count) == expected);
				}
			}
			REQUIRE(libfsst::compressAuto(&e, strings.size(), in.lengths.data(), in.pointers.data(), size, out.data(),
			                              out_lengths.data(), out_strings.data(), simd) == count);
			CHECK(compressed(count) == expected);
		}
	}
	duckdb_fsst_destroy(encoder);
}
