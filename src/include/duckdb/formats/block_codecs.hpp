//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/block_codecs.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/unique_ptr.hpp"

struct z_stream_s;

namespace duckdb {

enum class BlockCodec : uint8_t { GZIP };

data_ptr_t GrowAllocatedData(Allocator &allocator, AllocatedData &data, idx_t used, idx_t size, idx_t padding = 0);

struct ZstdFrame {
	idx_t compressed = 0;
	idx_t content = 0;
};

bool TryGetZstdFrame(const_data_ptr_t data, idx_t size, ZstdFrame &frame);
idx_t ZstdStreamInSize();
idx_t ZstdStreamOutSize();

class BlockDecompressor {
public:
	BlockDecompressor();
	~BlockDecompressor();
	BlockDecompressor(const BlockDecompressor &) = delete;
	BlockDecompressor &operator=(const BlockDecompressor &) = delete;

	bool TryDecompress(BlockCodec codec, const_data_ptr_t src, idx_t src_size, data_ptr_t dst, idx_t dst_size,
	                   string &error);
	bool TryDecompress(BlockCodec codec, const_data_ptr_t src, idx_t src_size, data_ptr_t dst, idx_t dst_size,
	                   idx_t &size, string &error);
	bool TryDecompress(BlockCodec codec, const_data_ptr_t src, idx_t src_size, Allocator &allocator, idx_t padding,
	                   AllocatedData &out, idx_t &size, string &error);

private:
	class Output;

	bool Decompress(BlockCodec codec, const_data_ptr_t src, idx_t src_size, Output &out, string &error);
	bool Inflate(int window_bits, const_data_ptr_t src, idx_t src_size, Output &out, string &error);

private:
	unique_ptr<z_stream_s> zlib;
};

} // namespace duckdb
