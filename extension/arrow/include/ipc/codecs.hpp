//===----------------------------------------------------------------------===//
//                         DuckDB - arrow
//
// ipc/codecs.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/formats/arrow_ipc.hpp"
#include "duckdb/formats/block_codecs.hpp"

namespace duckdb {

class ClientContext;
class TaskExecutor;
namespace ext_arrow {

//! How the bodies of RecordBatch messages are compressed when writing Arrow IPC
struct ArrowIpcCompressionOptions {
	ArrowIpcCodec type = ArrowIpcCodec::NONE;
	optional<int64_t> level;

	//! Applies a COMPRESSION or COMPRESSION_LEVEL option, returns false for any other name
	bool TrySetOption(const string &name, const Value &value);
	//! Throws if the level does not fit the codec, call once all are set
	void Validate() const;
};

const char *ArrowIpcCodecName(ArrowIpcCodec codec);

//! A buffer as a compressed body stores it: its uncompressed length (-1 when kept uncompressed), then its bytes
struct ArrowIpcCompressedBuffer {
	AllocatedData data;
	idx_t size = 0;
};

//! Compresses the buffers of record batches, large ones on the client's threads
class ArrowIpcBodyCompressor {
public:
	ArrowIpcBodyCompressor(optional_ptr<ClientContext> context, Allocator &allocator,
	                       const ArrowIpcCompressionOptions &options);
	~ArrowIpcBodyCompressor();

	//! Compresses src into dst, which is filled once Wait returns
	void Add(const_data_ptr_t src, idx_t size, ArrowIpcCompressedBuffer &dst);
	void Wait();

private:
	void Compress(BlockCompressor &compressor, const_data_ptr_t src, idx_t size, ArrowIpcCompressedBuffer &dst);
	unique_ptr<BlockCompressor> Take();
	void Return(unique_ptr<BlockCompressor> compressor);

	optional_ptr<ClientContext> context;
	Allocator &allocator;
	BlockCodec codec;
	int level;
	BlockCompressor local;
	unique_ptr<TaskExecutor> executor;
	mutex lock;
	vector<unique_ptr<BlockCompressor>> idle;
};

} // namespace ext_arrow
} // namespace duckdb
