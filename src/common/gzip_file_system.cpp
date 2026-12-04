#include "duckdb/common/gzip_file_system.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/formats/block_codecs.hpp"

#define ZLIB_CONST
#include <zlib.h>

#include "duckdb/common/limits.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

namespace {

struct GZipStreamWrapper : public StreamWrapper {
	CompressedFile *file = nullptr;
	unique_ptr<BlockStreamDecoder> decoder;
	bool started = false;

public:
	void Initialize(QueryContext context, CompressedFile &file_p, bool write) override {
		D_ASSERT(!write);
		file = &file_p;
		decoder = make_uniq<BlockStreamDecoder>(BlockCodec::GZIP);
		if (file->ignore_checksums) {
			decoder->IgnoreChecksums();
		}
	}
	bool Read(StreamData &sd) override {
		if (sd.in_buff_start == sd.in_buff_end) {
			return false;
		}
		started = true;
		const_data_ptr_t in = sd.in_buff_start;
		idx_t in_size = NumericCast<idx_t>(sd.in_buff_end - sd.in_buff_start);
		data_ptr_t out = sd.out_buff_end;
		idx_t out_size = NumericCast<idx_t>(sd.out_buff_limit - sd.out_buff_end);
		string error;
		if (!decoder->Decode(in, in_size, out, out_size, error)) {
			if (error == "incorrect header check") {
				throw IOException("Input is not a GZIP stream: %s", file->path);
			}
			throw IOException("Failed to decode gzip stream %s: %s", file->path, error);
		}
		sd.in_buff_start = const_cast<data_ptr_t>(in);
		sd.out_buff_end = out;
		return false;
	}
	void FinalizeRead(StreamData &) override {
		if (!started) {
			throw IOException("Input is not a GZIP stream: %s", file->path);
		}
		if (decoder->InStream()) {
			throw IOException("Unexpected end of GZIP stream: %s", file->path);
		}
	}
	void IgnoreChecksums() override {
		if (decoder) {
			decoder->IgnoreChecksums();
		}
	}
	void Close() override {
		decoder.reset();
		file = nullptr;
	}
};

class GZipPieceCompressor : public PieceCompressor {
public:
	explicit GZipPieceCompressor(int level) : compressor(BlockCodec::DEFLATE, level) {
	}

	void Compress(std::span<const std::span<const data_t>> inputs, bool last, CompressedPiece &piece) override {
		idx_t total = 0;
		auto crc = crc32_z(0, nullptr, 0);
		for (auto &input : inputs) {
			total += input.size();
			crc = crc32_z(crc, input.data(), input.size());
		}
		piece.size = 0;
		piece.Reserve(compressor.MaxCompressedSize(total));
		piece.size = compressor.Compress(inputs, last, piece.data.get(), piece.capacity);
		piece.input_size = total;
		piece.input_crc = UnsafeNumericCast<uint32_t>(crc);
		piece.last = last;
	}

private:
	BlockCompressor compressor;
};

class GZipPiecedFile : public PiecedFile {
public:
	explicit GZipPiecedFile(int level) : level(level) {
	}

	unique_ptr<PieceCompressor> CreateCompressor() const override {
		return CreateCodecPieceCompressor(BlockCodec::DEFLATE, level, false, true);
	}
	string Head() const override {
		const unsigned char header[GZIP_HEADER_MINSIZE] = {0x1F, 0x8B, GZIP_COMPRESSION_DEFLATE, 0, 0, 0, 0, 0,
		                                                   0,    0xFF};
		return string(const_char_ptr_cast(header), GZIP_HEADER_MINSIZE);
	}
	void Append(const CompressedPiece &piece) override {
		crc = crc32_combine(crc, piece.input_crc, UnsafeNumericCast<z_off64_t>(piece.input_size));
		size += piece.input_size;
		ended = piece.last;
	}
	string Tail() const override {
		unsigned char footer[GZIP_FOOTER_SIZE];
		for (idx_t i = 0; i < sizeof(uint32_t); i++) {
			footer[i] = static_cast<unsigned char>(crc >> (8 * i));
			footer[sizeof(uint32_t) + i] = static_cast<unsigned char>(size >> (8 * i));
		}
		string tail = ended ? string() : string(const_char_ptr_cast(FINAL_BLOCK), sizeof(FINAL_BLOCK));
		return tail + string(const_char_ptr_cast(footer), GZIP_FOOTER_SIZE);
	}

private:
	static constexpr unsigned char FINAL_BLOCK[] = {0x03, 0x00};

	const int level;
	uLong crc = 0;
	idx_t size = 0;
	bool ended = false;
};

struct GZipFileSystemHolder {
	GZipFileSystem gzip_fs;
};

class GZipFile : private GZipFileSystemHolder, public CompressedFile {
public:
	GZipFile(QueryContext context, unique_ptr<FileHandle> child_handle_p, const string &path, bool write)
	    : CompressedFile(gzip_fs, std::move(child_handle_p), path) {
		Initialize(context, write);
	}
	FileCompressionType GetFileCompressionType() override {
		return FileCompressionType::GZIP;
	}
};

} // namespace

bool GZipFileSystem::CheckIsZip(const char *data, duckdb::idx_t size) {
	if (size < GZIP_HEADER_MINSIZE) {
		return false;
	}

	auto data_ptr = reinterpret_cast<const uint8_t *>(data);
	if (data_ptr[0] != 0x1F || data_ptr[1] != 0x8B) {
		return false;
	}

	if (data_ptr[2] != GZIP_COMPRESSION_DEFLATE) {
		return false;
	}

	return true;
}

string GZipFileSystem::UncompressGZIPString(const string &in) {
	return UncompressGZIPString(in.data(), in.size());
}

string GZipFileSystem::UncompressGZIPString(const char *data, idx_t size) {
	BlockDecompressor decompressor;
	AllocatedData decompressed;
	idx_t decompressed_size;
	string error;
	if (!decompressor.TryDecompress(BlockCodec::GZIP, const_data_ptr_cast(data), size, Allocator::DefaultAllocator(), 0,
	                                decompressed, decompressed_size, error)) {
		throw IOException("Failed to uncompress a GZIP stream: %s", error);
	}
	return string(const_char_ptr_cast(decompressed.get()), decompressed_size);
}

unique_ptr<FileHandle> GZipFileSystem::OpenCompressedFile(QueryContext context, unique_ptr<FileHandle> handle,
                                                          bool write) {
	try {
		auto path = handle->path;
		return make_uniq<GZipFile>(context, std::move(handle), path, write);
	} catch (...) {
		auto error = std::current_exception();
		if (handle) {
			try {
				handle->AbortWrite();
			} catch (...) { // NOLINT
			}
		}
		std::rethrow_exception(error);
	}
}

unique_ptr<StreamWrapper> GZipFileSystem::CreateStream() {
	return make_uniq<GZipStreamWrapper>();
}

unique_ptr<PiecedFile> GZipFileSystem::CreatePieces(optional<int64_t> level) {
	return make_uniq<GZipPiecedFile>(BlockCompressor::CheckLevel(BlockCodec::GZIP, level));
}

idx_t GZipFileSystem::InBufferSize() {
	return BUFFER_SIZE;
}

idx_t GZipFileSystem::OutBufferSize() {
	return BUFFER_SIZE;
}

} // namespace duckdb
