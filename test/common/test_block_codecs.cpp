#include "catch.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/bswap.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/message_buffer.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/formats/block_codecs.hpp"
#include "test_exception_matcher.hpp"

#include <span>

using namespace duckdb;

namespace {

const BlockCodec ALL_CODECS[] = {BlockCodec::DEFLATE, BlockCodec::GZIP,      BlockCodec::SNAPPY, BlockCodec::ZSTD,
                                 BlockCodec::LZ4,     BlockCodec::LZ4_FRAME, BlockCodec::BROTLI};

string BlockInput() {
	string input;
	for (idx_t i = 0; i < 50000; i++) {
		input += to_string(i * 7919 % 100003) + (i % 5 == 0 ? "\n" : ",");
	}
	return input;
}

string Compress(BlockCompressor &compressor, std::span<const std::span<const data_t>> inputs, bool finish) {
	idx_t total = 0;
	for (auto &input : inputs) {
		total += input.size();
	}
	string output(compressor.MaxCompressedSize(total), '\0');
	output.resize(compressor.Compress(inputs, finish, data_ptr_cast(&output[0]), output.size()));
	return output;
}

string Compress(BlockCodec codec, const string &input) {
	BlockCompressor compressor(codec);
	const std::span<const data_t> whole(const_data_ptr_cast(input.data()), input.size());
	return Compress(compressor, std::span<const std::span<const data_t>>(&whole, 1), true);
}

bool Decompress(BlockDecompressor &decompressor, BlockCodec codec, const string &compressed, idx_t compressed_size,
                string &output, string &error) {
	return decompressor.TryDecompress(codec, const_data_ptr_cast(compressed.data()), compressed_size,
	                                  data_ptr_cast(&output[0]), output.size(), error);
}

bool DecompressGrowing(BlockDecompressor &decompressor, BlockCodec codec, const string &compressed, AllocatedData &out,
                       string &output, string &error) {
	idx_t size = 0;
	if (!decompressor.TryDecompress(codec, const_data_ptr_cast(compressed.data()), compressed.size(),
	                                Allocator::DefaultAllocator(), 0, out, size, error)) {
		return false;
	}
	output.assign(const_char_ptr_cast(out.get()), size);
	return true;
}

string HadoopLz4Size(idx_t size) {
	const auto stored = BSwapIfLE(NumericCast<uint32_t>(size));
	return string(const_char_ptr_cast(&stored), sizeof(stored));
}

string HadoopLz4Chunk(const string &input) {
	const auto chunk = Compress(BlockCodec::LZ4, input);
	return HadoopLz4Size(chunk.size()) + chunk;
}

} // namespace

TEST_CASE("Block codecs decompress what they compress into its exact size and nothing else", "[formats]") {
	const auto input = BlockInput();
	for (auto codec : ALL_CODECS) {
		CAPTURE(static_cast<int>(codec));
		const auto compressed = Compress(codec, input);
		REQUIRE(compressed.size() < input.size());

		BlockDecompressor decompressor;
		string error;
		string output(input.size(), '\0');
		REQUIRE(Decompress(decompressor, codec, compressed, compressed.size(), output, error));
		REQUIRE(output == input);

		string shorter(input.size() - 1, '\0');
		REQUIRE_FALSE(Decompress(decompressor, codec, compressed, compressed.size(), shorter, error));
		REQUIRE_FALSE(error.empty());

		error.clear();
		string longer(input.size() + 1, '\0');
		REQUIRE_FALSE(Decompress(decompressor, codec, compressed, compressed.size(), longer, error));
		REQUIRE_FALSE(error.empty());

		error.clear();
		REQUIRE_FALSE(Decompress(decompressor, codec, compressed, compressed.size() / 2, output, error));
		REQUIRE_FALSE(error.empty());

		REQUIRE(Decompress(decompressor, codec, compressed, compressed.size(), output, error));
		REQUIRE(output == input);
	}
}

TEST_CASE("Block codecs compress at both ends of their level range and refuse a level outside it", "[formats]") {
	struct LevelRange {
		BlockCodec codec;
		int64_t fastest;
		int64_t smallest;
	};
	const LevelRange ranges[] = {{BlockCodec::DEFLATE, 0, 9},         {BlockCodec::GZIP, 0, 9},
	                             {BlockCodec::ZSTD, -131072, 22},     {BlockCodec::LZ4, -65536, 12},
	                             {BlockCodec::LZ4_FRAME, -65536, 12}, {BlockCodec::BROTLI, 0, 11}};
	const auto input = BlockInput();
	const std::span<const data_t> whole(const_data_ptr_cast(input.data()), input.size());
	for (auto &range : ranges) {
		CAPTURE(static_cast<int>(range.codec));
		REQUIRE(BlockCompressor::TakesLevel(range.codec));
		REQUIRE(BlockCompressor::CheckLevel(range.codec, nullopt) == BlockCompressor::DEFAULT_LEVEL);
		for (const auto level : {range.fastest - 1, range.smallest + 1}) {
			REQUIRE_THROWS_MATCHES(BlockCompressor::CheckLevel(range.codec, level), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT,
			                                        Catch::Contains("must be between " + to_string(range.fastest) +
			                                                        " and " + to_string(range.smallest))));
		}
		string sizes[2];
		for (idx_t i = 0; i < 2; i++) {
			const auto level = i == 0 ? range.fastest : range.smallest;
			BlockCompressor compressor(range.codec, BlockCompressor::CheckLevel(range.codec, level));
			const auto compressed = Compress(compressor, std::span<const std::span<const data_t>>(&whole, 1), true);
			BlockDecompressor decompressor;
			string error;
			string output(input.size(), '\0');
			REQUIRE(Decompress(decompressor, range.codec, compressed, compressed.size(), output, error));
			REQUIRE(output == input);
			sizes[i] = compressed;
		}
		REQUIRE(sizes[0].size() > sizes[1].size());
	}
	REQUIRE_FALSE(BlockCompressor::TakesLevel(BlockCodec::SNAPPY));
	REQUIRE_FALSE(BlockCompressor::TakesLevel(BlockCodec::LZ4_HADOOP));
}

TEST_CASE("Block codecs decompress into a buffer that grows and ends with zeroed padding", "[formats]") {
	const auto input = BlockInput();
	for (auto codec : ALL_CODECS) {
		CAPTURE(static_cast<int>(codec));
		const auto compressed = Compress(codec, input);
		BlockDecompressor decompressor;
		AllocatedData out;
		idx_t size = 0;
		string error;
		if (codec == BlockCodec::LZ4) {
			REQUIRE_THROWS_MATCHES(
			    decompressor.TryDecompress(codec, const_data_ptr_cast(compressed.data()), compressed.size(),
			                               Allocator::DefaultAllocator(), 8, out, size, error),
			    std::exception,
			    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("only into a buffer of its known size")));
			continue;
		}
		for (idx_t padding : {idx_t(0), idx_t(8)}) {
			REQUIRE(decompressor.TryDecompress(codec, const_data_ptr_cast(compressed.data()), compressed.size(),
			                                   Allocator::DefaultAllocator(), padding, out, size, error));
			REQUIRE(string(const_char_ptr_cast(out.get()), size) == input);
			REQUIRE(out.GetSize() >= size + padding);
			for (idx_t i = 0; i < padding; i++) {
				REQUIRE(out.get()[size + i] == 0);
			}
		}
		REQUIRE_FALSE(decompressor.TryDecompress(codec, const_data_ptr_cast(compressed.data()), compressed.size() / 2,
		                                         Allocator::DefaultAllocator(), 0, out, size, error));
		REQUIRE_FALSE(error.empty());
	}
}

TEST_CASE("Block codecs compress inputs in pieces, and a deflate block can stay open", "[formats]") {
	const auto input = BlockInput();
	const std::span<const data_t> halves[] = {{const_data_ptr_cast(input.data()), 1000},
	                                          {const_data_ptr_cast(input.data()) + 1000, input.size() - 1000}};
	for (auto codec : {BlockCodec::DEFLATE, BlockCodec::GZIP, BlockCodec::ZSTD}) {
		CAPTURE(static_cast<int>(codec));
		BlockCompressor compressor(codec);
		const auto compressed = Compress(compressor, halves, true);
		BlockDecompressor decompressor;
		string error;
		string output(input.size(), '\0');
		REQUIRE(Decompress(decompressor, codec, compressed, compressed.size(), output, error));
		REQUIRE(output == input);
		const auto empty = Compress(compressor, {}, true);
		string nothing;
		REQUIRE(Decompress(decompressor, codec, empty, empty.size(), nothing, error));
	}

	BlockCompressor deflate(BlockCodec::DEFLATE);
	const auto open = Compress(deflate, halves, false);
	BlockDecompressor decompressor;
	string error;
	string output(input.size(), '\0');
	REQUIRE_FALSE(Decompress(decompressor, BlockCodec::DEFLATE, open, open.size(), output, error));
	REQUIRE(error == "the compressed data ends early");

	BlockCompressor snappy(BlockCodec::SNAPPY);
	string unused(snappy.MaxCompressedSize(input.size()), '\0');
	REQUIRE_THROWS_MATCHES(
	    snappy.Compress(halves, true, data_ptr_cast(&unused[0]), unused.size()), std::exception,
	    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("compresses one input at a time")));
	REQUIRE_THROWS_MATCHES(
	    snappy.Compress(halves, false, data_ptr_cast(&unused[0]), unused.size()), std::exception,
	    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("can end without finishing its stream")));
}

TEST_CASE("Block codecs report input that is not their format", "[formats]") {
	string garbage(64, '\xFF');
	garbage[0] = '\x11';
	for (auto codec : ALL_CODECS) {
		CAPTURE(static_cast<int>(codec));
		BlockDecompressor decompressor;
		string error;
		string output(1000, '\0');
		REQUIRE_FALSE(Decompress(decompressor, codec, garbage, garbage.size(), output, error));
		REQUIRE_FALSE(error.empty());
		if (codec == BlockCodec::LZ4) {
			continue;
		}
		error.clear();
		AllocatedData out;
		REQUIRE_FALSE(DecompressGrowing(decompressor, codec, garbage, out, output, error));
		REQUIRE_FALSE(error.empty());
	}
}

TEST_CASE("Block codecs read concatenated frames and gzip members", "[formats]") {
	const auto input = BlockInput();
	const auto half = input.size() / 2;
	for (auto codec : {BlockCodec::GZIP, BlockCodec::ZSTD, BlockCodec::LZ4_FRAME}) {
		CAPTURE(static_cast<int>(codec));
		const auto compressed = Compress(codec, input.substr(0, half)) + Compress(codec, input.substr(half));
		BlockDecompressor decompressor;
		string error;
		string output(input.size(), '\0');
		REQUIRE(Decompress(decompressor, codec, compressed, compressed.size(), output, error));
		REQUIRE(output == input);
		AllocatedData out;
		for (idx_t round = 0; round < 2; round++) {
			output.clear();
			REQUIRE(DecompressGrowing(decompressor, codec, compressed, out, output, error));
			REQUIRE(output == input);
		}
	}
}

TEST_CASE("Hadoop LZ4 reads its blocks, and one raw LZ4 block when the framing does not fit", "[formats]") {
	const auto input = BlockInput();
	const auto first = input.substr(0, input.size() / 2);
	const auto second = input.substr(first.size());
	const auto two_blocks =
	    HadoopLz4Size(first.size()) + HadoopLz4Chunk(first) + HadoopLz4Size(second.size()) + HadoopLz4Chunk(second);
	const auto two_chunks = HadoopLz4Size(input.size()) + HadoopLz4Chunk(first) + HadoopLz4Chunk(second);
	const auto ended = two_blocks + HadoopLz4Size(0);
	const auto raw = Compress(BlockCodec::LZ4, input);
	BlockDecompressor decompressor;
	string error;
	for (auto &compressed : {two_blocks, two_chunks, ended, raw}) {
		string output(input.size(), '\0');
		REQUIRE(Decompress(decompressor, BlockCodec::LZ4_HADOOP, compressed, compressed.size(), output, error));
		REQUIRE(output == input);

		string shorter(input.size() - 1, '\0');
		REQUIRE_FALSE(Decompress(decompressor, BlockCodec::LZ4_HADOOP, compressed, compressed.size(), shorter, error));
		REQUIRE_FALSE(error.empty());

		error.clear();
		REQUIRE_FALSE(
		    Decompress(decompressor, BlockCodec::LZ4_HADOOP, compressed, compressed.size() - 1, output, error));
		REQUIRE_FALSE(error.empty());
		error.clear();
	}

	const auto understated =
	    HadoopLz4Size(first.size() - 1) + HadoopLz4Chunk(first) + HadoopLz4Size(second.size()) + HadoopLz4Chunk(second);
	string output(input.size(), '\0');
	REQUIRE_FALSE(Decompress(decompressor, BlockCodec::LZ4_HADOOP, understated, understated.size(), output, error));
	REQUIRE_FALSE(error.empty());

	string nothing;
	const auto empty_block = HadoopLz4Size(0);
	const auto twice = empty_block + empty_block;
	REQUIRE(Decompress(decompressor, BlockCodec::LZ4_HADOOP, string(), 0, nothing, error));
	REQUIRE(Decompress(decompressor, BlockCodec::LZ4_HADOOP, empty_block, empty_block.size(), nothing, error));
	REQUIRE_FALSE(Decompress(decompressor, BlockCodec::LZ4_HADOOP, twice, twice.size(), nothing, error));

	AllocatedData out;
	REQUIRE_THROWS_MATCHES(
	    DecompressGrowing(decompressor, BlockCodec::LZ4_HADOOP, two_blocks, out, output, error), std::exception,
	    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("only into a buffer of its known size")));
	BlockCompressor compressor(BlockCodec::LZ4_HADOOP);
	REQUIRE_THROWS_MATCHES(compressor.MaxCompressedSize(input.size()), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Unknown block codec")));
}

TEST_CASE("Block codecs grow the output for data that compresses many times over", "[formats]") {
	string input(8 * 1024 * 1024, 'a');
	for (idx_t i = 0; i < input.size(); i += 4096) {
		input[i] = char('b' + i / 4096 % 20);
	}
	const string small(1000, 'c');
	for (auto codec : ALL_CODECS) {
		if (codec == BlockCodec::LZ4) {
			continue;
		}
		CAPTURE(static_cast<int>(codec));
		const auto compressed = Compress(codec, input);
		REQUIRE(compressed.size() * 16 < input.size());
		BlockDecompressor decompressor;
		AllocatedData out;
		string output;
		string error;
		REQUIRE(DecompressGrowing(decompressor, codec, compressed, out, output, error));
		REQUIRE(output == input);
		REQUIRE(DecompressGrowing(decompressor, codec, Compress(codec, small), out, output, error));
		REQUIRE(output == small);
		REQUIRE(out.GetSize() >= input.size());
	}
}

namespace {

const BlockCodec STREAM_CODECS[] = {BlockCodec::GZIP, BlockCodec::ZLIB,      BlockCodec::DEFLATE,
                                    BlockCodec::ZSTD, BlockCodec::LZ4_FRAME, BlockCodec::BROTLI};

string Drain(message::Buffer &buffer) {
	string bytes;
	const auto chain = buffer.ReleaseChain();
	for (auto *chunk = chain.head; chunk; chunk = chunk->Next()) {
		const auto data = chunk->Data(chunk->GetEnd());
		bytes.append(const_char_ptr_cast(data.data()), data.size());
	}
	return bytes;
}

string StreamEncode(BlockCodec codec, const string &input, idx_t piece) {
	BlockStreamEncoder encoder(codec, BlockCompressor::DEFAULT_LEVEL);
	message::Buffer buffer(4096, 1 << 20);
	for (idx_t offset = 0; offset < input.size(); offset += piece) {
		const auto size = MinValue(piece, input.size() - offset);
		message::Writer writer(buffer);
		encoder.Encode({const_data_ptr_cast(input.data()) + offset, size}, false, writer);
		writer.Commit(false);
	}
	message::Writer writer(buffer);
	encoder.Encode({}, true, writer);
	writer.Commit(false);
	return Drain(buffer);
}

string StreamEncodeAll(BlockCodec codec, const string &input) {
	BlockStreamEncoder encoder(codec, BlockCompressor::DEFAULT_LEVEL);
	message::Buffer buffer(4096, 1 << 20);
	message::Writer writer(buffer);
	encoder.EncodeAll({const_data_ptr_cast(input.data()), input.size()}, writer);
	writer.Commit(false);
	return Drain(buffer);
}

struct Decoded {
	string output;
	string error;
	idx_t trailing = 0;
	bool in_stream = false;
};

Decoded StreamDecode(BlockCodec codec, const string &input, idx_t in_piece, idx_t out_piece) {
	BlockStreamDecoder decoder(codec);
	Decoded result;
	string out(out_piece, '\0');
	for (idx_t offset = 0; offset < input.size() || offset == 0;) {
		const auto size = MinValue(in_piece, input.size() - offset);
		const_data_ptr_t in = const_data_ptr_cast(input.data()) + offset;
		idx_t in_size = size;
		while (true) {
			data_ptr_t dst = data_ptr_cast(&out[0]);
			idx_t room = out.size();
			if (!decoder.Decode(in, in_size, dst, room, result.error)) {
				return result;
			}
			result.output.append(out.data(), out.size() - room);
			if (decoder.Ended() || (in_size == 0 && room != 0)) {
				break;
			}
		}
		offset += size - in_size;
		if (decoder.Ended()) {
			result.trailing = input.size() - offset;
			break;
		}
		if (size == 0) {
			break;
		}
	}
	result.in_stream = decoder.InStream();
	return result;
}

} // namespace

TEST_CASE("Stream codecs decode what they encode across any split of input and output", "[formats]") {
	const auto input = BlockInput();
	for (const auto codec : STREAM_CODECS) {
		const auto streamed = StreamEncode(codec, input, 1000);
		const auto whole = StreamEncodeAll(codec, input);
		for (const auto &encoded : {streamed, whole}) {
			for (const auto in_piece : {idx_t(1), idx_t(7), idx_t(4096), encoded.size()}) {
				for (const auto out_piece : {idx_t(1), idx_t(100), idx_t(65536)}) {
					if (in_piece == 1 && out_piece == 1 && codec == BlockCodec::BROTLI) {
						continue;
					}
					const auto decoded = StreamDecode(codec, encoded, in_piece, out_piece);
					INFO(static_cast<int>(codec) << " " << in_piece << " " << out_piece << " " << decoded.error);
					REQUIRE(decoded.error.empty());
					REQUIRE(decoded.output == input);
					REQUIRE(!decoded.in_stream);
				}
			}
			string block_error;
			BlockDecompressor decompressor;
			string out(input.size(), '\0');
			REQUIRE(decompressor.TryDecompress(codec, const_data_ptr_cast(encoded.data()), encoded.size(),
			                                   data_ptr_cast(&out[0]), out.size(), block_error));
			REQUIRE(out == input);
		}
	}
	REQUIRE(StreamDecode(BlockCodec::GZIP, StreamEncode(BlockCodec::GZIP, "", 1), 1, 1).output.empty());
}

TEST_CASE("Stream decoders find truncation, corruption, gzip members and data after the end", "[formats]") {
	const auto input = BlockInput();
	for (const auto codec : STREAM_CODECS) {
		const auto encoded = StreamEncodeAll(codec, input);
		const auto half = StreamDecode(codec, encoded.substr(0, encoded.size() / 2), 4096, 65536);
		REQUIRE(half.error.empty());
		REQUIRE(half.in_stream);
		const auto noise = StreamDecode(codec, string(1000, 'x'), 4096, 65536);
		REQUIRE((!noise.error.empty() || noise.in_stream));
	}
	const auto first = StreamEncodeAll(BlockCodec::GZIP, "first,");
	const auto second = StreamEncodeAll(BlockCodec::GZIP, "second");
	const auto members = StreamDecode(BlockCodec::GZIP, first + second, 3, 2);
	REQUIRE(members.error.empty());
	REQUIRE(members.output == "first,second");
	REQUIRE(!members.in_stream);

	const auto zlib = StreamEncodeAll(BlockCodec::ZLIB, input);
	const auto trailing = StreamDecode(BlockCodec::ZLIB, zlib + "tail", 4096, 65536);
	REQUIRE(trailing.output == input);
	REQUIRE(trailing.trailing == 4);

	const auto raw = StreamEncodeAll(BlockCodec::DEFLATE, input);
	const auto sniffed = StreamDecode(BlockCodec::ZLIB, raw, 4096, 65536);
	REQUIRE(sniffed.error.empty());
	REQUIRE(sniffed.output == input);

	const auto frames = StreamEncodeAll(BlockCodec::ZSTD, "a") + StreamEncodeAll(BlockCodec::ZSTD, "b");
	REQUIRE(StreamDecode(BlockCodec::ZSTD, frames, 1, 1).output == "ab");

	const auto snappy = StreamEncode(BlockCodec::SNAPPY, input, 1000);
	string out(input.size(), '\0');
	string error;
	BlockDecompressor decompressor;
	REQUIRE(decompressor.TryDecompress(BlockCodec::SNAPPY, const_data_ptr_cast(snappy.data()), snappy.size(),
	                                   data_ptr_cast(&out[0]), out.size(), error));
	REQUIRE(out == input);
	REQUIRE_THROWS_MATCHES(BlockStreamDecoder(BlockCodec::SNAPPY), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("has no stream decoder")));
}

TEST_CASE("A gzip stream holds an input of more bytes than zlib takes in one call", "[formats][.]") {
	const idx_t size = (idx_t(1) << 32) + 1000;
	const std::unique_ptr<void, decltype(&free)> zeros(calloc(size, 1), free);
	REQUIRE(zeros.get() != nullptr);
	BlockStreamEncoder encoder(BlockCodec::GZIP, 1);
	message::Buffer buffer(4096, 1 << 20);
	message::Writer writer(buffer);
	encoder.Encode({static_cast<const_data_ptr_t>(zeros.get()), size}, true, writer);
	writer.Commit(false);
	const auto compressed = Drain(buffer);
	uint32_t size_in_trailer;
	memcpy(&size_in_trailer, compressed.data() + compressed.size() - sizeof(size_in_trailer), sizeof(size_in_trailer));
	REQUIRE(BSwapIfBE(size_in_trailer) == 1000);
}
