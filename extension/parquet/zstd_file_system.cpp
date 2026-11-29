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
#include "duckdb/logging/logger.hpp"

namespace duckdb {

namespace {

struct ZstdStreamWrapper : public StreamWrapper {
	~ZstdStreamWrapper() override;

	CompressedFile *file = nullptr;
	duckdb_zstd::ZSTD_DStream *zstd_stream_ptr = nullptr;
	bool in_frame = false;

public:
	void Initialize(QueryContext context, CompressedFile &file, bool write) override;
	bool Read(StreamData &stream_data) override;
	void FinalizeRead(StreamData &stream_data) override;

	void Close() override;
};

ZstdStreamWrapper::~ZstdStreamWrapper() {
	if (Exception::UncaughtException()) {
		return;
	}
	try {
		Close();
	} catch (std::exception &ex) {
		if (file && file->child_handle) {
			// FIXME: Make any log context available here.
			ErrorData data(ex);
			try {
				const auto logger = file->child_handle->logger;
				if (logger) {
					DUCKDB_LOG_ERROR(logger, "ZstdStreamWrapper::~ZstdStreamWrapper()\t\t" + data.Message());
				}
			} catch (...) { // NOLINT
			}
		}
	} catch (...) { // NOLINT
	}
}

void ZstdStreamWrapper::Initialize(QueryContext context, CompressedFile &file, bool write) {
	D_ASSERT(!zstd_stream_ptr);
	D_ASSERT(!write);
	this->file = &file;
	zstd_stream_ptr = duckdb_zstd::ZSTD_createDStream();
}

bool ZstdStreamWrapper::Read(StreamData &sd) {
	duckdb_zstd::ZSTD_inBuffer in_buffer;
	duckdb_zstd::ZSTD_outBuffer out_buffer;

	in_buffer.src = sd.in_buff_start;
	in_buffer.size = sd.in_buff_end - sd.in_buff_start;
	in_buffer.pos = 0;

	out_buffer.dst = sd.out_buff_end;
	out_buffer.size = sd.out_buff_limit - sd.out_buff_end;
	out_buffer.pos = 0;

	auto res = duckdb_zstd::ZSTD_decompressStream(zstd_stream_ptr, &out_buffer, &in_buffer);
	if (duckdb_zstd::ZSTD_isError(res)) {
		throw IOException(duckdb_zstd::ZSTD_getErrorName(res));
	}
	in_frame = res != 0;

	sd.in_buff_start = (data_ptr_t)in_buffer.src + in_buffer.pos;  // NOLINT
	sd.in_buff_end = (data_ptr_t)in_buffer.src + in_buffer.size;   // NOLINT
	sd.out_buff_end = (data_ptr_t)out_buffer.dst + out_buffer.pos; // NOLINT
	return false;
}

void ZstdStreamWrapper::FinalizeRead(StreamData &) {
	if (in_frame) {
		throw IOException("Unexpected end of ZSTD stream: %s", file->path);
	}
}

void ZstdStreamWrapper::Close() {
	if (zstd_stream_ptr) {
		duckdb_zstd::ZSTD_freeDStream(zstd_stream_ptr);
	}
	zstd_stream_ptr = nullptr;
}

void CheckZstd(size_t result) {
	if (duckdb_zstd::ZSTD_isError(result)) {
		throw IOException(duckdb_zstd::ZSTD_getErrorName(result));
	}
}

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
	~ZstdPieceDecompressor() override {
		if (context) {
			duckdb_zstd::ZSTD_freeDCtx(context);
		}
	}

	void DecompressAll(const_data_ptr_t piece, const PieceSpan &span, data_ptr_t out) override {
		string error;
		if (!decompressor.TryDecompress(BlockCodec::ZSTD, piece, span.size, out, span.output_size, error)) {
			throw IOException(error);
		}
	}

	void Begin(const_data_ptr_t piece, const PieceSpan &span) override {
		if (!context) {
			context = duckdb_zstd::ZSTD_createDCtx();
			if (!context) {
				throw OutOfMemoryException("Failed to create a ZSTD decompression context");
			}
		}
		CheckZstd(duckdb_zstd::ZSTD_DCtx_reset(context, duckdb_zstd::ZSTD_reset_session_only));
		input = {piece, span.size, 0};
	}

	void Continue(data_ptr_t out, idx_t count) override {
		while (count > 0) {
			const auto step = out ? count : MinValue<idx_t>(count, duckdb_zstd::ZSTD_DStreamOutSize());
			duckdb_zstd::ZSTD_outBuffer output {out ? out : scratch.get(), step, 0};
			while (output.pos < output.size) {
				const auto produced = output.pos;
				const auto consumed = input.pos;
				CheckZstd(duckdb_zstd::ZSTD_decompressStream(context, &output, &input));
				if (output.pos == produced && input.pos == consumed) {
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
	duckdb_zstd::ZSTD_DCtx *context = nullptr;
	unsafe_unique_array<data_t> scratch;
	duckdb_zstd::ZSTD_inBuffer input {nullptr, 0, 0};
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
