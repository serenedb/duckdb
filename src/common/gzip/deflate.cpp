#include "duckdb/common/gzip/deflate.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/limits.hpp"

#include <cstring>
#include <new>

#define ZLIB_CONST
#include <zlib.h>

namespace duckdb {

namespace {

constexpr int ZLIB_MEMORY_LEVEL = 8;

uint32_t ZLibSize(idx_t size) {
	return static_cast<uint32_t>(MinValue<idx_t>(size, NumericLimits<uint32_t>::Maximum()));
}

const char *ZLibError(const z_stream &stream, int ret) {
	return stream.msg ? stream.msg : zError(ret);
}

void CheckZLibInit(const z_stream &stream, int ret) {
	if (ret == Z_MEM_ERROR) {
		throw std::bad_alloc();
	}
	if (ret != Z_OK) {
		throw InternalException("Failed to initialize zlib: %s", ZLibError(stream, ret));
	}
}

} // namespace

uint32_t GZipCRC32(uint32_t crc, const void *data, idx_t size) {
	if (size == 0) {
		return crc;
	}
	return static_cast<uint32_t>(crc32_z(crc, static_cast<const unsigned char *>(data), static_cast<size_t>(size)));
}

struct DeflateDecompressor::Impl {
	z_stream stream {};
};

DeflateDecompressor::DeflateDecompressor() : impl(make_uniq<Impl>()) {
	CheckZLibInit(impl->stream, inflateInit2(&impl->stream, -MAX_WBITS));
}

DeflateDecompressor::~DeflateDecompressor() {
	inflateEnd(&impl->stream);
}

void DeflateDecompressor::Reset() {
	inflateReset(&impl->stream);
	error = nullptr;
}

InflateStatus DeflateDecompressor::Inflate(const uint8_t *&in, const uint8_t *in_end, uint8_t *&out, uint8_t *out_end) {
	auto &stream = impl->stream;
	uint8_t no_output;
	while (true) {
		stream.next_in = in;
		stream.avail_in = ZLibSize(static_cast<idx_t>(in_end - in));
		stream.next_out = out ? out : &no_output;
		stream.avail_out = ZLibSize(static_cast<idx_t>(out_end - out));
		auto ret = inflate(&stream, Z_FINISH);
		in = stream.next_in;
		if (out) {
			out = stream.next_out;
		}
		if (ret == Z_STREAM_END) {
			return InflateStatus::STREAM_END;
		}
		if (ret != Z_OK && ret != Z_BUF_ERROR) {
			error = ZLibError(stream, ret);
			return InflateStatus::DATA_ERROR;
		}
		if (out == out_end) {
			return InflateStatus::NEED_OUTPUT;
		}
		if (in == in_end && stream.avail_out > 0) {
			return InflateStatus::NEED_INPUT;
		}
	}
}

struct DeflateCompressor::Impl {
	z_stream stream {};
	unsafe_unique_array<uint8_t> output;
	idx_t output_size = 0;
	idx_t output_capacity = 0;
	bool finished = false;

	void Deflate(const uint8_t *input, idx_t input_size, int flush);
};

void DeflateCompressor::Impl::Deflate(const uint8_t *input, idx_t input_size, int flush) {
	auto input_end = input + input_size;
	stream.next_in = input;
	while (true) {
		auto remaining = static_cast<idx_t>(input_end - stream.next_in);
		if (remaining == 0 && flush == Z_NO_FLUSH) {
			return;
		}
		if (output_size == output_capacity) {
			auto new_capacity = MaxValue<idx_t>(output_capacity * 2, compressBound_z(static_cast<size_t>(remaining)));
			auto new_output = make_unsafe_uniq_array_uninitialized<uint8_t>(new_capacity);
			if (output_size > 0) {
				memcpy(new_output.get(), output.get(), output_size);
			}
			output = std::move(new_output);
			output_capacity = new_capacity;
		}
		stream.avail_in = ZLibSize(remaining);
		stream.next_out = output.get() + output_size;
		stream.avail_out = ZLibSize(output_capacity - output_size);
		auto avail_out = stream.avail_out;
		auto ret = deflate(&stream, stream.avail_in == remaining ? flush : Z_NO_FLUSH);
		output_size += avail_out - stream.avail_out;
		if (ret == Z_STREAM_END) {
			return;
		}
		if (ret != Z_OK) {
			throw InternalException("Failed to compress with zlib: %s", ZLibError(stream, ret));
		}
	}
}

DeflateCompressor::DeflateCompressor(int level) : impl(make_uniq<Impl>()) {
	CheckZLibInit(impl->stream,
	              deflateInit2(&impl->stream, level, Z_DEFLATED, -MAX_WBITS, ZLIB_MEMORY_LEVEL, Z_DEFAULT_STRATEGY));
}

DeflateCompressor::~DeflateCompressor() {
	deflateEnd(&impl->stream);
}

idx_t DeflateCompressor::MaxCompressedSize(idx_t input_size) {
	return compressBound_z(static_cast<size_t>(input_size));
}

idx_t DeflateCompressor::Compress(const uint8_t *input, idx_t input_size, uint8_t *out) {
	auto &stream = impl->stream;
	auto input_end = input + input_size;
	auto out_end = out + MaxCompressedSize(input_size);
	stream.next_in = input;
	stream.next_out = out;
	while (true) {
		auto remaining = static_cast<idx_t>(input_end - stream.next_in);
		stream.avail_in = ZLibSize(remaining);
		stream.avail_out = ZLibSize(static_cast<idx_t>(out_end - stream.next_out));
		auto ret = deflate(&stream, stream.avail_in == remaining ? Z_FINISH : Z_NO_FLUSH);
		if (ret == Z_STREAM_END) {
			return static_cast<idx_t>(stream.next_out - out);
		}
		if (ret != Z_OK) {
			throw InternalException("Failed to compress with zlib: %s", ZLibError(stream, ret));
		}
	}
}

void DeflateCompressor::Write(const uint8_t *input, idx_t input_size) {
	impl->Deflate(input, input_size, Z_NO_FLUSH);
}

void DeflateCompressor::Finish() {
	if (impl->finished) {
		return;
	}
	impl->Deflate(nullptr, 0, Z_FINISH);
	impl->finished = true;
}

uint8_t *DeflateCompressor::Output() {
	return impl->output.get();
}

idx_t DeflateCompressor::OutputSize() const {
	return impl->output_size;
}

void DeflateCompressor::ClearOutput() {
	impl->output_size = 0;
}

} // namespace duckdb
