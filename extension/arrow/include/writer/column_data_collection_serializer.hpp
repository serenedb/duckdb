//===----------------------------------------------------------------------===//
//                         DuckDB - arrow
//
// writer/column_data_collection_serializer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "arrow_batch_stats.h"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/async_file_writer.hpp"
#include "duckdb/common/serializer/buffered_file_writer.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/formats/arrow_ipc.hpp"
#include "duckdb/function/table/arrow/arrow_duck_schema.hpp"
#include "duckdb/main/client_properties.hpp"
#include "ipc/codecs.hpp"

namespace duckdb {
class ArrowAppender;

namespace ext_arrow {

//! Encoded bytes of a message
struct ArrowIpcBytes {
	AllocatedData data;
	idx_t size = 0;
};

class ColumnDataCollectionSerializer {
public:
	ColumnDataCollectionSerializer(ClientProperties options, Allocator &allocator,
	                               ArrowIpcCompressionOptions compression = {}, bool track_body_size = false,
	                               bool contiguous_body = true);

	void Init(const ArrowSchema *schema, const vector<LogicalType> &logical_types);

	void SerializeSchema(const ArrowSchema *schema, idx_t reserved_size = 0);

	void SerializeFooter(ArrowSchemaWrapper schema, const vector<ArrowIpcBlock> &blocks);

	unique_ptr<ArrowAppender> NewAppender(idx_t capacity) const;

	idx_t Serialize(ArrowAppender &appender);

	idx_t Serialize(const ColumnDataCollection &buffer);

	ArrowIpcBlock Flush(BufferedFileWriter &writer);
	//! Hands the message to the async writer, which frees it once written
	ArrowIpcBlock Flush(AsyncFileWriter &writer);

	//! What the last serialized batch contributes to the file's record batch statistics, measured from the batch as
	//! written. Only set when tracking body sizes.
	const ArrowBatchMeasure &BatchMeasure() const {
		return batch_measure;
	}

	ArrowIpcBytes GetHeader();
	ArrowIpcBytes GetBody();
	//! The header and the contiguous body as one message
	ArrowIpcBytes GetMessage();

private:
	struct BodyPiece {
		const_data_ptr_t data;
		idx_t size;
		idx_t padded_size;
	};

	void SetHeader(const string &message);

	ClientProperties options;
	Allocator &allocator;
	ArrowIpcCompressionOptions compression;
	bool track_body_size;
	bool contiguous_body;
	unique_ptr<ArrowIpcEncoder> encoder;
	unique_ptr<ArrowIpcBodyCompressor> compressor;
	ArrowArrayWrapper array;
	ArrowIpcCollectedBatch collected;
	vector<ArrowIpcCompressedBuffer> compressed;
	vector<BodyPiece> body_pieces;
	idx_t body_length = 0;
	ArrowBatchMeasure batch_measure {};
	vector<LogicalType> types;
	unordered_map<idx_t, const shared_ptr<ArrowTypeExtensionData>> extension_types;
	ArrowIpcBytes header;
	ArrowIpcBytes body;
};

// The writer does not emit dictionary messages or support view layouts
ArrowSchemaWrapper CreateArrowIpcSchema(const vector<LogicalType> &types, const vector<Identifier> &names,
                                        ClientProperties &options);

} // namespace ext_arrow
} // namespace duckdb
