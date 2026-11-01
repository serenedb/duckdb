//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/gzip/deflate.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/winapi.hpp"
#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/unique_ptr.hpp"

namespace duckdb {

//! CRC-32 (IEEE 802.3, as used by gzip). Pass 0 as the initial value.
DUCKDB_API uint32_t GZipCRC32(uint32_t crc, const void *data, idx_t size);

enum class InflateStatus : uint8_t {
	//! All input was consumed, more input is required to make progress
	NEED_INPUT,
	//! The output buffer is full, call again with more output space
	NEED_OUTPUT,
	//! The final block was decoded. Input following the stream is not consumed.
	STREAM_END,
	//! The stream is corrupt: see ErrorMessage()
	DATA_ERROR
};

//! Streaming decoder for raw DEFLATE (RFC 1951) data
class DeflateDecompressor {
public:
	DUCKDB_API DeflateDecompressor();
	DUCKDB_API ~DeflateDecompressor();

	DeflateDecompressor(const DeflateDecompressor &) = delete;
	DeflateDecompressor &operator=(const DeflateDecompressor &) = delete;

public:
	//! Reset the decoder to decode a new stream
	DUCKDB_API void Reset();
	//! Decode from [in, in_end) into [out, out_end). Both pointers are advanced past the processed bytes.
	DUCKDB_API InflateStatus Inflate(const uint8_t *&in, const uint8_t *in_end, uint8_t *&out, uint8_t *out_end);

	const char *ErrorMessage() const {
		return error;
	}

private:
	struct Impl;
	unique_ptr<Impl> impl;
	const char *error = nullptr;
};

//! DEFLATE (RFC 1951) encoder
class DeflateCompressor {
public:
	//! level: 1 (fastest) to 9 (best compression)
	DUCKDB_API explicit DeflateCompressor(int level = 6);
	DUCKDB_API ~DeflateCompressor();

	DeflateCompressor(const DeflateCompressor &) = delete;
	DeflateCompressor &operator=(const DeflateCompressor &) = delete;

public:
	//! Upper bound on the compressed size of input_size bytes
	DUCKDB_API static idx_t MaxCompressedSize(idx_t input_size);

	//! One-shot: compresses the input as a complete DEFLATE stream into out (capacity MaxCompressedSize(size)).
	//! Returns the compressed size. Cannot be combined with Write/Finish.
	DUCKDB_API idx_t Compress(const uint8_t *input, idx_t input_size, uint8_t *out);

	//! Streaming: add input. Compressed data accumulates in the output buffer.
	DUCKDB_API void Write(const uint8_t *input, idx_t input_size);
	//! Streaming: flush all input and terminate the stream
	DUCKDB_API void Finish();
	//! Compressed bytes that have been produced and not yet released
	DUCKDB_API uint8_t *Output();
	DUCKDB_API idx_t OutputSize() const;
	//! Release the output, to be called after it was consumed
	DUCKDB_API void ClearOutput();

private:
	struct Impl;
	unique_ptr<Impl> impl;
};

} // namespace duckdb
