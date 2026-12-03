#include "zstd_file_system.hpp"

#include <exception>
#include <utility>

#include "zstd.h"
#include "duckdb/common/assert.hpp"
#include "duckdb/common/enums/file_compression_type.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/formats/block_codecs.hpp"
#include "duckdb/common/shared_ptr_ipp.hpp"
#include "duckdb/common/string.hpp"

namespace duckdb {

namespace {

struct ZstdStreamWrapper : public StreamWrapper {
	CompressedFile *file = nullptr;
	unique_ptr<BlockStreamDecoder> decoder;

public:
	void Initialize(QueryContext context, CompressedFile &file_p, bool write) override {
		D_ASSERT(!write);
		file = &file_p;
		decoder = make_uniq<BlockStreamDecoder>(BlockCodec::ZSTD);
	}
	bool Read(StreamData &sd) override {
		const_data_ptr_t in = sd.in_buff_start;
		idx_t in_size = NumericCast<idx_t>(sd.in_buff_end - sd.in_buff_start);
		data_ptr_t out = sd.out_buff_end;
		idx_t out_size = NumericCast<idx_t>(sd.out_buff_limit - sd.out_buff_end);
		string error;
		if (!decoder->Decode(in, in_size, out, out_size, error)) {
			throw IOException(error);
		}
		sd.in_buff_start = const_cast<data_ptr_t>(in);
		sd.out_buff_end = out;
		return false;
	}
	void FinalizeRead(StreamData &) override {
		if (decoder->InStream()) {
			throw IOException("Unexpected end of ZSTD stream: %s", file->path);
		}
	}
	void Close() override {
		decoder.reset();
	}
};

class ZstdPieceCompressor : public PieceCompressor {
public:
	explicit ZstdPieceCompressor(int level) : compressor(BlockCodec::ZSTD, level) {
	}

	void Compress(std::span<const std::span<const data_t>> inputs, bool last, CompressedPiece &piece) override {
		idx_t total = 0;
		for (auto &input : inputs) {
			total += input.size();
		}
		piece.size = 0;
		piece.Reserve(compressor.MaxCompressedSize(total));
		piece.size = compressor.Compress(inputs, true, piece.data.get(), piece.capacity);
		piece.input_size = total;
		piece.last = last;
	}

private:
	BlockCompressor compressor;
};

class ZstdPiecedFile : public PiecedFile {
public:
	explicit ZstdPiecedFile(int level) : level(level) {
	}

	unique_ptr<PieceCompressor> CreateCompressor() const override {
		return make_uniq<ZstdPieceCompressor>(level);
	}

private:
	const int level;
};

class ZstdPieceDecompressor : public PieceDecompressor {
public:
	ZstdPieceDecompressor()
	    : scratch(make_unsafe_uniq_array_uninitialized<data_t>(duckdb_zstd::ZSTD_DStreamOutSize())) {
	}

	void DecompressAll(const_data_ptr_t piece, const PieceSpan &span, data_ptr_t out) override {
		string error;
		if (!decompressor.TryDecompress(BlockCodec::ZSTD, piece, span.size, out, span.output_size, error)) {
			throw IOException(error);
		}
	}
	void Begin(const_data_ptr_t piece, const PieceSpan &span) override {
		if (!decoder) {
			decoder = make_uniq<BlockStreamDecoder>(BlockCodec::ZSTD);
		} else {
			decoder->Reset();
		}
		input = piece;
		input_size = span.size;
	}
	void Continue(data_ptr_t out, idx_t count) override {
		while (count > 0) {
			const auto step = out ? count : MinValue<idx_t>(count, duckdb_zstd::ZSTD_DStreamOutSize());
			data_ptr_t target = out ? out : scratch.get();
			idx_t room = step;
			while (room > 0) {
				const auto before = room;
				const auto consumed = input_size;
				string error;
				if (!decoder->Decode(input, input_size, target, room, error)) {
					throw IOException(error);
				}
				if (room == before && input_size == consumed) {
					throw IOException("A ZSTD frame ends before its content size");
				}
			}
			count -= step;
			if (out) {
				out += step;
			}
		}
	}

private:
	unique_ptr<BlockStreamDecoder> decoder;
	unsafe_unique_array<data_t> scratch;
	const_data_ptr_t input = nullptr;
	idx_t input_size = 0;
	BlockDecompressor decompressor;
};

constexpr uint32_t ZSTD_SKIPPABLE_MAGIC = 0x184D2A50;
constexpr uint32_t ZSTD_SKIPPABLE_MASK = 0xFFFFFFF0;
constexpr idx_t ZSTD_SKIPPABLE_HEADER = 8;
constexpr idx_t ZSTD_PIECE_LIMIT = idx_t(1) << 26;

struct ZStdFileSystemHolder {
	ZStdFileSystem zstd_fs;
};

class ZStdFile : private ZStdFileSystemHolder, public CompressedFile {
public:
	ZStdFile(QueryContext context, unique_ptr<FileHandle> child_handle_p, const string &path, bool write)
	    : CompressedFile(zstd_fs, std::move(child_handle_p), path) {
		Initialize(context, write);
	}

	FileCompressionType GetFileCompressionType() override {
		return FileCompressionType::ZSTD;
	}
};

} // namespace

unique_ptr<FileHandle> ZStdFileSystem::OpenCompressedFile(QueryContext context, unique_ptr<FileHandle> handle,
                                                          bool write) {
	try {
		auto path = handle->path;
		return make_uniq<ZStdFile>(context, std::move(handle), path, write);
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

unique_ptr<StreamWrapper> ZStdFileSystem::CreateStream() {
	return make_uniq<ZstdStreamWrapper>();
}

unique_ptr<PiecedFile> ZStdFileSystem::CreatePieces(optional<int64_t> level) {
	return make_uniq<ZstdPiecedFile>(BlockCompressor::CheckLevel(BlockCodec::ZSTD, level));
}

bool ZStdFileSystem::FindPieces(const_data_ptr_t data, idx_t size, vector<PieceSpan> &pieces) {
	pieces.clear();
	idx_t offset = 0;
	idx_t output = 0;
	while (offset < size) {
		const auto remaining = size - offset;
		if (remaining >= ZSTD_SKIPPABLE_HEADER &&
		    (Load<uint32_t>(data + offset) & ZSTD_SKIPPABLE_MASK) == ZSTD_SKIPPABLE_MAGIC) {
			const auto skipped = ZSTD_SKIPPABLE_HEADER + Load<uint32_t>(data + offset + 4);
			if (skipped > remaining) {
				return false;
			}
			offset += skipped;
			continue;
		}
		const auto content = duckdb_zstd::ZSTD_getFrameContentSize(data + offset, remaining);
		if (content == ZSTD_CONTENTSIZE_UNKNOWN || content == ZSTD_CONTENTSIZE_ERROR || content > ZSTD_PIECE_LIMIT) {
			return false;
		}
		const auto compressed = duckdb_zstd::ZSTD_findFrameCompressedSize(data + offset, remaining);
		if (duckdb_zstd::ZSTD_isError(compressed)) {
			return false;
		}
		pieces.push_back(PieceSpan {offset, compressed, output, content});
		output += content;
		offset += compressed;
	}
	return true;
}

unique_ptr<PieceDecompressor> ZStdFileSystem::CreateDecompressor() {
	return make_uniq<ZstdPieceDecompressor>();
}

idx_t ZStdFileSystem::InBufferSize() {
	return duckdb_zstd::ZSTD_DStreamInSize();
}

idx_t ZStdFileSystem::OutBufferSize() {
	return duckdb_zstd::ZSTD_DStreamOutSize();
}

int64_t ZStdFileSystem::DefaultCompressionLevel() {
	return duckdb_zstd::ZSTD_defaultCLevel();
}

int64_t ZStdFileSystem::MaximumCompressionLevel() {
	return duckdb_zstd::ZSTD_maxCLevel();
}

} // namespace duckdb
