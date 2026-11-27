#include "duckdb/common/gzip_file_system.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/formats/block_codecs.hpp"

#include "miniz_wrapper.hpp"

#include "duckdb/common/limits.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/logging/logger.hpp"

namespace duckdb {

namespace {

struct MiniZStreamWrapper : public StreamWrapper {
	~MiniZStreamWrapper() override;

	CompressedFile *file = nullptr;
	unique_ptr<z_stream> mz_stream_ptr;
	bool writing = false;
	uLong crc;
	idx_t total_size;
	bool started = false;
	bool in_member = false;
	bool member_ended = false;

public:
	void Initialize(QueryContext context, CompressedFile &file, bool write) override;

	bool Read(StreamData &stream_data) override;
	void FinalizeRead(StreamData &stream_data) override;
	void Write(CompressedFile &file, StreamData &stream_data, data_ptr_t buffer, int64_t nr_bytes) override;

	void Close() override;
	void AbortWrite() override;
	void FlushStream() const;
};

MiniZStreamWrapper::~MiniZStreamWrapper() {
	// avoid closing if destroyed during stack unwinding
	if (Exception::UncaughtException()) {
		return;
	}
	try {
		MiniZStreamWrapper::Close();
	} catch (std::exception &ex) {
		if (file && file->child_handle) {
			// FIXME: Make any log context available here.
			ErrorData data(ex);
			try {
				const auto logger = file->child_handle->logger;
				if (logger) {
					DUCKDB_LOG_ERROR(logger, "MiniZStreamWrapper::~MiniZStreamWrapper()\t\t" + data.Message())
				}
			} catch (...) { // NOLINT
			}
		}
	} catch (...) { // NOLINT
	}
}

void MiniZStreamWrapper::Initialize(QueryContext, CompressedFile &file, bool write) {
	D_ASSERT(mz_stream_ptr == nullptr);
	this->file = &file;
	mz_stream_ptr = make_uniq<z_stream>();
	memset(mz_stream_ptr.get(), 0, sizeof(z_stream));
	this->writing = write;

	// TODO use custom alloc/free methods in miniz to throw exceptions on OOM
	uint8_t gzip_hdr[GZIP_HEADER_MINSIZE];
	if (write) {
		crc = 0;
		total_size = 0;

		MiniZStream::InitializeGZIPHeader(gzip_hdr);
		file.child_handle->Write(context, gzip_hdr, GZIP_HEADER_MINSIZE);

		auto ret = deflateInit2(mz_stream_ptr.get(), Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 1, 0);
		if (ret != Z_OK) {
			throw InternalException("Failed to initialize miniz");
		}
	} else {
		auto read_count = GZipReadExact(context, *file.child_handle, gzip_hdr, GZIP_HEADER_MINSIZE);
		GZipFileSystem::VerifyGZIPHeader(gzip_hdr, read_count, &file);
		// Skip over the extra field if necessary
		if (gzip_hdr[3] & GZIP_FLAG_EXTRA) {
			uint8_t gzip_xlen[2];
			if (GZipReadExact(context, *file.child_handle, gzip_xlen, 2) != 2) {
				throw IOException("Input is not a GZIP stream: %s", file.path);
			}
			auto xlen = NumericCast<idx_t>((uint8_t)gzip_xlen[0] | (uint8_t)gzip_xlen[1] << 8);
			uint8_t skipped[512];
			while (xlen > 0) {
				const auto chunk = MinValue<idx_t>(xlen, sizeof(skipped));
				if (GZipReadExact(context, *file.child_handle, skipped, chunk) != chunk) {
					throw IOException("Input is not a GZIP stream: %s", file.path);
				}
				xlen -= chunk;
			}
		}
		// Skip over the file name if necessary
		if (gzip_hdr[3] & GZIP_FLAG_NAME) {
			GZipConsumeString(context, *file.child_handle);
		}
		// stream is now set to beginning of payload data
		InitializeInflator();
	}
}

void MiniZStreamWrapper::InitializeInflator() {
	auto ret = inflateInit2(mz_stream_ptr.get(), -MAX_WBITS);
	if (ret != Z_OK) {
		throw InternalException("Failed to initialize miniz");
	}
}

bool MiniZStreamWrapper::Read(StreamData &sd) {
	if (sd.in_buff_start == sd.in_buff_end) {
		return false;
	}
	auto &stream = *mz_stream_ptr;
	if (member_ended) {
		if (inflateReset(&stream) != Z_OK) {
			throw InternalException("Failed to initialize miniz");
		}
		member_ended = false;
	}
	started = true;
	stream.next_in = sd.in_buff_start;
	D_ASSERT(sd.in_buff_end - sd.in_buff_start < NumericLimits<int32_t>::Maximum());
	stream.avail_in = static_cast<uint32_t>(sd.in_buff_end - sd.in_buff_start);
	stream.next_out = data_ptr_cast(sd.out_buff_end);
	stream.avail_out = static_cast<uint32_t>(sd.out_buff_limit - sd.out_buff_end);
	const auto ret = inflate(&stream, Z_NO_FLUSH);
	if (ret != Z_OK && ret != Z_STREAM_END) {
		const string reason = stream.msg ? stream.msg : zError(ret);
		if (reason == "incorrect header check") {
			throw IOException("Input is not a GZIP stream: %s", file->path);
		}
		throw IOException("Failed to decode gzip stream %s: %s", file->path, reason);
	}
	in_member = ret == Z_OK;
	member_ended = ret == Z_STREAM_END;
	sd.in_buff_start = (data_ptr_t)stream.next_in; // NOLINT
	sd.in_buff_end = sd.in_buff_start + stream.avail_in;
	sd.out_buff_end = data_ptr_cast(stream.next_out);
	D_ASSERT(sd.out_buff_end + stream.avail_out == sd.out_buff_limit);
	return false;
}

void MiniZStreamWrapper::FinalizeRead(StreamData &) {
	if (!started) {
		throw IOException("Input is not a GZIP stream: %s", file->path);
	}
	if (in_member) {
		throw IOException("Unexpected end of GZIP stream: %s", file->path);
	}
}

void MiniZStreamWrapper::Write(CompressedFile &file, StreamData &sd, data_ptr_t uncompressed_data,
                               int64_t uncompressed_size) {
	// update the src and the total size
	crc = crc32(crc, reinterpret_cast<const unsigned char *>(uncompressed_data),
	            UnsafeNumericCast<size_t>(uncompressed_size));
	total_size += UnsafeNumericCast<idx_t>(uncompressed_size);

	auto remaining = uncompressed_size;
	while (remaining > 0) {
		auto output_remaining = UnsafeNumericCast<idx_t>((sd.out_buff.get() + sd.out_buf_size) - sd.out_buff_start);

		// miniz's avail_in is a platform-dependent unsigned int, cap ingestion bytes to avoid overflow.
		auto avail_in = MinValue<int64_t>(remaining, NumericLimits<unsigned int>::Maximum());

		mz_stream_ptr->next_in = reinterpret_cast<const unsigned char *>(uncompressed_data);
		mz_stream_ptr->avail_in = NumericCast<unsigned int>(avail_in);
		mz_stream_ptr->next_out = sd.out_buff_start;
		mz_stream_ptr->avail_out = NumericCast<unsigned int>(output_remaining);

		auto res = deflate(mz_stream_ptr.get(), Z_NO_FLUSH);
		if (res != Z_OK) {
			D_ASSERT(res != Z_STREAM_END);
			throw InternalException("Failed to compress GZIP block");
		}
		sd.out_buff_start += output_remaining - mz_stream_ptr->avail_out;
		if (mz_stream_ptr->avail_out == 0) {
			// no more output buffer available: flush
			file.child_handle->Write(file.context, sd.out_buff.get(),
			                         UnsafeNumericCast<idx_t>(sd.out_buff_start - sd.out_buff.get()));
			sd.out_buff_start = sd.out_buff.get();
		}
		auto written = NumericCast<idx_t>(avail_in - mz_stream_ptr->avail_in);
		uncompressed_data += written;
		remaining -= NumericCast<int64_t>(written);
	}
}

void MiniZStreamWrapper::FlushStream() const {
	auto &sd = file->stream_data;
	mz_stream_ptr->next_in = nullptr;
	mz_stream_ptr->avail_in = 0;
	while (true) {
		auto output_remaining = (sd.out_buff.get() + sd.out_buf_size) - sd.out_buff_start;
		mz_stream_ptr->next_out = sd.out_buff_start;
		mz_stream_ptr->avail_out = NumericCast<unsigned int>(output_remaining);

		auto res = deflate(mz_stream_ptr.get(), Z_FINISH);
		sd.out_buff_start += (output_remaining - mz_stream_ptr->avail_out);
		if (sd.out_buff_start > sd.out_buff.get()) {
			file->child_handle->Write(file->context, sd.out_buff.get(),
			                          UnsafeNumericCast<idx_t>(sd.out_buff_start - sd.out_buff.get()));
			sd.out_buff_start = sd.out_buff.get();
		}
		if (res == Z_STREAM_END) {
			break;
		}
		if (res != Z_OK) {
			throw InternalException("Failed to compress GZIP block");
		}
	}
}

void MiniZStreamWrapper::Close() {
	if (!mz_stream_ptr) {
		return;
	}
	if (writing) {
		// flush anything remaining in the stream
		FlushStream();

		// write the footer
		unsigned char gzip_footer[MiniZStream::GZIP_FOOTER_SIZE];
		MiniZStream::InitializeGZIPFooter(gzip_footer, crc, total_size);
		file->child_handle->Write(file->context, gzip_footer, MiniZStream::GZIP_FOOTER_SIZE);
	}
	AbortWrite();
}

void MiniZStreamWrapper::AbortWrite() {
	if (!mz_stream_ptr) {
		return;
	}
	if (writing) {
		deflateEnd(mz_stream_ptr.get());
	} else {
		inflateEnd(mz_stream_ptr.get());
	}
	mz_stream_ptr = nullptr;
	file = nullptr;
}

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
	return make_uniq<MiniZStreamWrapper>();
}

idx_t GZipFileSystem::InBufferSize() {
	return BUFFER_SIZE;
}

idx_t GZipFileSystem::OutBufferSize() {
	return BUFFER_SIZE;
}

} // namespace duckdb
