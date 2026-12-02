#include "avro_binary.hpp"

#include "duckdb/formats/byte_cursor.hpp"
#include "duckdb/common/bswap.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/numeric_utils.hpp"

#define ZLIB_CONST
#include <zlib.h>

namespace duckdb {

namespace {

struct AvroHeaderErrors {
	[[noreturn]] static void Throw(const char *) {
		throw InvalidInputException("Avro file header has an invalid number");
	}
};

using HeaderCursor = ByteCursor<AvroHeaderErrors>;

int64_t ReadHeaderLong(HeaderCursor &reader) {
	return EncodingUtil::ZigZagDecode(reader.ReadVarint());
}

string ReadHeaderBytes(HeaderCursor &reader) {
	const auto length = ReadHeaderLong(reader);
	if (length < 0) {
		throw InvalidInputException("Avro file header has a negative length");
	}
	return string(reader.ReadBytes(static_cast<uint64_t>(length)));
}

void AppendLong(string &out, int64_t value) {
	uint8_t bytes[AVRO_MAX_VARINT_SIZE];
	const idx_t size = AvroWriteLong(value, bytes);
	out.append(const_char_ptr_cast(bytes), size);
}

void AppendBytes(string &out, const string &value) {
	AppendLong(out, NumericCast<int64_t>(value.size()));
	out += value;
}

uint32_t LoadBigEndian(const char *data) {
	return BSwapIfLE(Load<uint32_t>(const_data_ptr_cast(data)));
}

void StoreBigEndian(uint32_t value, data_ptr_t out) {
	Store<uint32_t>(BSwapIfLE(value), out);
}

[[noreturn]] void ThrowCorrupt(AvroCodec codec, const string &detail) {
	throw InvalidInputException("Avro %s block is corrupt: %s", string(AvroCodecName(codec)), detail);
}

BlockCodec AvroBlockCodec(AvroCodec codec) {
	switch (codec) {
	case AvroCodec::DEFLATE:
		return BlockCodec::DEFLATE;
	case AvroCodec::SNAPPY:
		return BlockCodec::SNAPPY;
	case AvroCodec::ZSTANDARD:
		return BlockCodec::ZSTD;
	default:
		throw InternalException("An Avro block without a codec reached the block codecs");
	}
}

} // namespace

AvroCodec AvroCodecFromName(std::string_view name) {
	if (name == "null") {
		return AvroCodec::NONE;
	}
	if (name == "deflate") {
		return AvroCodec::DEFLATE;
	}
	if (name == "snappy") {
		return AvroCodec::SNAPPY;
	}
	if (name == "zstandard") {
		return AvroCodec::ZSTANDARD;
	}
	throw InvalidInputException("Unknown codec %s, the supported codecs are null, deflate, snappy and zstandard",
	                            string(name));
}

std::string_view AvroCodecName(AvroCodec codec) {
	switch (codec) {
	case AvroCodec::NONE:
		return "null";
	case AvroCodec::DEFLATE:
		return "deflate";
	case AvroCodec::SNAPPY:
		return "snappy";
	case AvroCodec::ZSTANDARD:
		return "zstandard";
	}
	throw InternalException("Unknown Avro codec");
}

bool AvroParseHeader(const char *data, idx_t size, AvroHeader &header) {
	if (memcmp(data, AVRO_MAGIC, MinValue(size, AVRO_MAGIC_SIZE)) != 0) {
		throw InvalidInputException("Incorrect Avro container file magic number");
	}
	if (size < AVRO_MAGIC_SIZE) {
		return false;
	}
	HeaderCursor reader(const_data_ptr_cast(data + AVRO_MAGIC_SIZE), size - AVRO_MAGIC_SIZE);
	header.metadata.clear();
	try {
		while (true) {
			auto count = ReadHeaderLong(reader);
			if (count == 0) {
				break;
			}
			if (count < 0) {
				if (count == NumericLimits<int64_t>::Minimum()) {
					throw InvalidInputException("Avro file header has an invalid metadata count");
				}
				count = -count;
				ReadHeaderLong(reader);
			}
			for (int64_t i = 0; i < count; i++) {
				AvroMetadataEntry entry;
				entry.key = ReadHeaderBytes(reader);
				entry.value = ReadHeaderBytes(reader);
				header.metadata.push_back(std::move(entry));
			}
		}
	} catch (InvalidInputException &) {
		if (reader.RanOut()) {
			return false;
		}
		throw;
	}
	if (reader.Remaining() < AVRO_SYNC_SIZE) {
		return false;
	}
	memcpy(header.sync, reader.Data() + reader.Position(), AVRO_SYNC_SIZE);
	header.size = AVRO_MAGIC_SIZE + reader.Position() + AVRO_SYNC_SIZE;
	bool has_schema = false;
	header.codec = AvroCodec::NONE;
	for (auto &entry : header.metadata) {
		if (entry.key == "avro.schema") {
			header.schema = entry.value;
			has_schema = true;
		} else if (entry.key == "avro.codec") {
			header.codec = AvroCodecFromName(entry.value);
		}
	}
	if (!has_schema) {
		throw InvalidInputException("Avro file header has no \"avro.schema\"");
	}
	return true;
}

void AvroWriteHeader(const vector<AvroMetadataEntry> &metadata, const char *sync, string &out) {
	out.append(AVRO_MAGIC, AVRO_MAGIC_SIZE);
	if (!metadata.empty()) {
		AppendLong(out, NumericCast<int64_t>(metadata.size()));
		for (auto &entry : metadata) {
			AppendBytes(out, entry.key);
			AppendBytes(out, entry.value);
		}
	}
	AppendLong(out, 0);
	out.append(sync, AVRO_SYNC_SIZE);
}

AvroDecompressor::AvroDecompressor(Allocator &allocator_p) : allocator(allocator_p) {
}

idx_t AvroDecompressor::Decompress(AvroCodec codec, const char *data, idx_t size, AllocatedData &out) {
	auto compressed = size;
	if (codec == AvroCodec::SNAPPY) {
		if (size < sizeof(uint32_t)) {
			ThrowCorrupt(codec, "the block is shorter than its checksum");
		}
		compressed -= sizeof(uint32_t);
	}
	idx_t length;
	string error;
	if (!decompressor.TryDecompress(AvroBlockCodec(codec), const_data_ptr_cast(data), compressed, allocator,
	                                AVRO_PADDING, out, length, error)) {
		ThrowCorrupt(codec, error);
	}
	if (codec == AvroCodec::SNAPPY && crc32_z(0, out.get(), length) != LoadBigEndian(data + compressed)) {
		ThrowCorrupt(codec, "CRC32 checksum mismatch");
	}
	return length;
}

AvroCodec AvroCodecOption(const string &value) {
	const auto codec =
	    ParseBlockCodecOption(value, {BlockCodec::DEFLATE, BlockCodec::SNAPPY, BlockCodec::ZSTD}, "Avro");
	if (!codec) {
		return AvroCodec::NONE;
	}
	switch (*codec) {
	case BlockCodec::DEFLATE:
		return AvroCodec::DEFLATE;
	case BlockCodec::SNAPPY:
		return AvroCodec::SNAPPY;
	default:
		return AvroCodec::ZSTANDARD;
	}
}

int AvroCompressionLevel(AvroCodec codec, optional<int64_t> level) {
	return ParseBlockLevelOption(codec == AvroCodec::NONE ? optional<BlockCodec>() : AvroBlockCodec(codec), level);
}

AvroCompressor::AvroCompressor(Allocator &allocator_p, AvroCodec codec_p, int level)
    : allocator(allocator_p), codec(codec_p) {
	if (codec != AvroCodec::NONE) {
		compressor = make_uniq<BlockCompressor>(AvroBlockCodec(codec), level);
	}
}

data_ptr_t AvroCompressor::Reserve(idx_t need) {
	if (out.GetSize() < need) {
		out = allocator.Allocate(MaxValue(need, out.GetSize() * 2));
	}
	return out.get();
}

std::string_view AvroCompressor::Compress(const char *data, idx_t size) {
	if (!compressor) {
		return {data, size};
	}
	const auto checksum = codec == AvroCodec::SNAPPY ? sizeof(uint32_t) : 0;
	const auto bound = compressor->MaxCompressedSize(size);
	auto base = Reserve(bound + checksum);
	auto length = compressor->Compress(const_data_ptr_cast(data), size, base, bound);
	if (checksum) {
		StoreBigEndian(static_cast<uint32_t>(crc32_z(0, const_data_ptr_cast(data), size)), base + length);
		length += checksum;
	}
	return {const_char_ptr_cast(base), length};
}

} // namespace duckdb
