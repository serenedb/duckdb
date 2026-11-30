#include "ipc/codecs.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/task_executor.hpp"

#include <cstring>

namespace duckdb {
namespace ext_arrow {

namespace {

ArrowIpcCodec ParseArrowIpcCodec(const string &name) {
	const auto lname = StringUtil::Lower(name);
	if (lname == "uncompressed" || lname == "none") {
		return ArrowIpcCodec::NONE;
	}
	if (lname == "lz4" || lname == "lz4_frame") {
		return ArrowIpcCodec::LZ4_FRAME;
	}
	if (lname == "zstd") {
		return ArrowIpcCodec::ZSTD;
	}
	throw BinderException("Unsupported compression type \"%s\" for Arrow IPC, expected one of "
	                      "'uncompressed', 'zstd' or 'lz4'",
	                      name);
}

bool TryGetBlockCodec(ArrowIpcCodec type, BlockCodec &codec) {
	switch (type) {
	case ArrowIpcCodec::ZSTD:
		codec = BlockCodec::ZSTD;
		return true;
	case ArrowIpcCodec::LZ4_FRAME:
		codec = BlockCodec::LZ4_FRAME;
		return true;
	default:
		return false;
	}
}

BlockCodec BlockCodecOf(ArrowIpcCodec type) {
	BlockCodec codec;
	if (!TryGetBlockCodec(type, codec)) {
		throw InternalException("Arrow IPC body compressor without a codec");
	}
	return codec;
}

constexpr idx_t kParallelCompressBytes = 256 * 1024;

} // namespace

const char *ArrowIpcCodecName(ArrowIpcCodec codec) {
	switch (codec) {
	case ArrowIpcCodec::ZSTD:
		return "zstd";
	case ArrowIpcCodec::LZ4_FRAME:
		return "lz4";
	default:
		return "uncompressed";
	}
}

bool ArrowIpcCompressionOptions::TrySetOption(const string &name, const Value &value) {
	if (StringUtil::CIEquals(name, "compression")) {
		type = ParseArrowIpcCodec(value.ToString());
	} else if (StringUtil::CIEquals(name, "compression_level")) {
		level = value.GetValue<int64_t>();
	} else {
		return false;
	}
	return true;
}

void ArrowIpcCompressionOptions::Validate() const {
	if (!level) {
		return;
	}
	BlockCodec codec;
	if (!TryGetBlockCodec(type, codec)) {
		throw BinderException("COMPRESSION_LEVEL requires COMPRESSION to be set to 'zstd' or 'lz4'");
	}
	BlockCompressor::CheckLevel(codec, level);
}

ArrowIpcBodyCompressor::ArrowIpcBodyCompressor(optional_ptr<ClientContext> context, Allocator &allocator,
                                               const ArrowIpcCompressionOptions &options)
    : context(context), allocator(allocator), codec(BlockCodecOf(options.type)),
      level(BlockCompressor::CheckLevel(codec, options.level)), local(codec, level) {
}

ArrowIpcBodyCompressor::~ArrowIpcBodyCompressor() {
	if (executor) {
		executor->Join();
	}
}

void ArrowIpcBodyCompressor::Add(const_data_ptr_t src, idx_t size, ArrowIpcCompressedBuffer &dst) {
	if (!context || size < kParallelCompressBytes) {
		Compress(local, src, size, dst);
		return;
	}
	if (!executor) {
		executor = make_uniq<TaskExecutor>(*context);
	}
	executor->ScheduleTask(
	    [this, src, size, &dst]() {
		    auto compressor = Take();
		    Compress(*compressor, src, size, dst);
		    Return(std::move(compressor));
	    },
	    "ArrowCompressTask");
}

void ArrowIpcBodyCompressor::Wait() {
	if (!executor) {
		return;
	}
	auto running = std::move(executor);
	running->WorkOnTasks();
}

void ArrowIpcBodyCompressor::Compress(BlockCompressor &compressor, const_data_ptr_t src, idx_t size,
                                      ArrowIpcCompressedBuffer &dst) {
	const auto bound = MaxValue(compressor.MaxCompressedSize(size), size);
	dst.data = allocator.Allocate(sizeof(int64_t) + bound);
	const auto compressed = compressor.Compress(src, size, dst.data.get() + sizeof(int64_t), bound);
	int64_t prefix;
	if (compressed < size) {
		prefix = NumericCast<int64_t>(size);
		dst.size = sizeof(int64_t) + compressed;
	} else {
		prefix = -1;
		memcpy(dst.data.get() + sizeof(int64_t), src, size);
		dst.size = sizeof(int64_t) + size;
	}
	memcpy(dst.data.get(), &prefix, sizeof(prefix));
}

unique_ptr<BlockCompressor> ArrowIpcBodyCompressor::Take() {
	{
		lock_guard<mutex> guard(lock);
		if (!idle.empty()) {
			auto compressor = std::move(idle.back());
			idle.pop_back();
			return compressor;
		}
	}
	return make_uniq<BlockCompressor>(codec, level);
}

void ArrowIpcBodyCompressor::Return(unique_ptr<BlockCompressor> compressor) {
	lock_guard<mutex> guard(lock);
	idle.push_back(std::move(compressor));
}

} // namespace ext_arrow
} // namespace duckdb
