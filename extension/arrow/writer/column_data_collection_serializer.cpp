#include "writer/column_data_collection_serializer.hpp"

#include "duckdb/common/arrow/arrow_appender.hpp"
#include "duckdb/common/bswap.hpp"
#include "duckdb/common/numeric_utils.hpp"

#include <cstring>
#include <utility>

namespace duckdb {

namespace ext_arrow {

namespace {

void CheckEncodableField(const ArrowSchema &field, const char *column) {
	if (field.dictionary) {
		throw NotImplementedException("Arrow IPC output does not support ENUM values in column \"%s\", cast it to "
		                              "VARCHAR",
		                              column);
	}
	const string format(field.format);
	if (format == "vu" || format == "vz" || format == "+vl" || format == "+vL") {
		throw NotImplementedException("Arrow IPC output does not support the Arrow view type \"%s\" in column "
		                              "\"%s\", reset arrow_output_version or the arrow view settings",
		                              field.format, column);
	}
	for (int64_t i = 0; i < field.n_children; i++) {
		CheckEncodableField(*field.children[i], column);
	}
}

ArrowIpcBytes CopyBytes(Allocator &allocator, const string &bytes) {
	ArrowIpcBytes result;
	result.size = bytes.size();
	result.data = allocator.Allocate(MaxValue<idx_t>(result.size, 1));
	memcpy(result.data.get(), bytes.data(), result.size);
	return result;
}

} // namespace

ArrowSchemaWrapper CreateArrowIpcSchema(const vector<LogicalType> &types, const vector<Identifier> &names,
                                        ClientProperties &options) {
	ArrowSchemaWrapper schema;
	ArrowConverter::ToArrowSchema(schema.get(), types, IdentifiersToStrings(names), options);
	for (int64_t i = 0; i < schema->n_children; i++) {
		CheckEncodableField(*schema->children[i], schema->children[i]->name);
	}
	return schema;
}

ColumnDataCollectionSerializer::ColumnDataCollectionSerializer(ClientProperties options, Allocator &allocator,
                                                               ArrowIpcCompressionOptions compression,
                                                               bool track_body_size, bool contiguous_body)
    : options(std::move(options)), allocator(allocator), compression(compression), track_body_size(track_body_size),
      contiguous_body(contiguous_body) {
}

void ColumnDataCollectionSerializer::Init(const ArrowSchema *schema, const vector<LogicalType> &logical_types) {
	header = ArrowIpcBytes();
	body = ArrowIpcBytes();
	encoder = make_uniq<ArrowIpcEncoder>(*schema);
	compressor.reset();
	if (compression.type != ArrowIpcCodec::NONE) {
		compressor = make_uniq<ArrowIpcBodyCompressor>(options.client_context, allocator, compression);
	}
	types = logical_types;
	extension_types = ArrowTypeExtensionData::GetExtensionTypes(*options.client_context, logical_types);
}

unique_ptr<ArrowAppender> ColumnDataCollectionSerializer::NewAppender(idx_t capacity) const {
	return make_uniq<ArrowAppender>(types, capacity, options, extension_types);
}

void ColumnDataCollectionSerializer::SetHeader(const string &message) {
	header = CopyBytes(allocator, message);
}

void ColumnDataCollectionSerializer::SerializeSchema(const ArrowSchema *schema, idx_t reserved_size) {
	body = ArrowIpcBytes();
	body_length = 0;
	auto message = ArrowIpcEncoder::EncodeSchema(*schema, compression.type != ArrowIpcCodec::NONE);
	if (reserved_size) {
		if (reserved_size < message.size()) {
			throw InternalException("Arrow IPC schema does not fit in its reserved message");
		}
		// Include padding in the message length to keep record batch offsets unchanged
		message.resize(reserved_size, '\0');
		const auto length = BSwapIfBE(NumericCast<int32_t>(reserved_size - 2 * sizeof(int32_t)));
		memcpy(&message[sizeof(int32_t)], &length, sizeof(length));
	}
	SetHeader(message);
}

void ColumnDataCollectionSerializer::SerializeFooter(ArrowSchemaWrapper schema, const vector<ArrowIpcBlock> &blocks) {
	body = ArrowIpcBytes();
	body_length = 0;
	SetHeader(ArrowIpcEncoder::EncodeFooter(*schema.get(), blocks, compression.type != ArrowIpcCodec::NONE));
}

idx_t ColumnDataCollectionSerializer::Serialize(ArrowAppender &appender) {
	array.reset();
	auto finalized = appender.Finalize();
	array.arrow_array = finalized;
	body = ArrowIpcBytes();
	body_pieces.clear();

	encoder->Collect(array.arrow_array, collected);
	if (track_body_size) {
		// Measured as written: uncompressed buffer sizes, the dropped bitmaps at size 0
		ArrowBatchStatsMeasure(collected, &batch_measure);
	}
	const auto count = collected.buffers.size();
	vector<ArrowIpcBufferSpan> spans(count);
	body_pieces.reserve(count);
	body_length = 0;
	const auto add_piece = [&](idx_t i, const_data_ptr_t data, idx_t size) {
		const auto padded = AlignValue<idx_t>(size);
		spans[i] = {NumericCast<int64_t>(body_length), NumericCast<int64_t>(size)};
		body_pieces.push_back({data, size, padded});
		body_length += padded;
	};
	if (compressor) {
		compressed.clear();
		compressed.resize(count);
		for (idx_t i = 0; i < count; i++) {
			const auto &buffer = collected.buffers[i];
			if (buffer.size > 0) {
				compressor->Add(buffer.data, buffer.size, compressed[i]);
			}
		}
		compressor->Wait();
		for (idx_t i = 0; i < count; i++) {
			add_piece(i, compressed[i].data.get(), compressed[i].size);
		}
	} else {
		for (idx_t i = 0; i < count; i++) {
			add_piece(i, collected.buffers[i].data, collected.buffers[i].size);
		}
	}
	SetHeader(ArrowIpcEncoder::EncodeBatch(collected, spans, compression.type, NumericCast<int64_t>(body_length)));

	if (contiguous_body) {
		body.size = body_length;
		body.data = allocator.Allocate(MaxValue<idx_t>(body_length, 1));
		auto target = body.data.get();
		for (const auto &piece : body_pieces) {
			if (piece.size > 0) {
				memcpy(target, piece.data, piece.size);
			}
			memset(target + piece.size, 0, piece.padded_size - piece.size);
			target += piece.padded_size;
		}
		body_pieces.clear();
		compressed.clear();
		array.reset();
	}
	return 1;
}

idx_t ColumnDataCollectionSerializer::Serialize(const ColumnDataCollection &buffer) {
	if (buffer.Count() == 0) {
		return 0;
	}
	auto appender = NewAppender(buffer.Count());
	for (auto &chunk : buffer.Chunks()) {
		appender->Append(chunk, 0, chunk.size(), chunk.size());
	}
	return Serialize(*appender);
}

namespace {

struct ArrowBodyHolder {
	ArrowArrayWrapper array;
	vector<ArrowIpcCompressedBuffer> compressed;
};

class ArrowBodyPiece final : public AsyncWriteBuffer {
public:
	ArrowBodyPiece(shared_ptr<ArrowBodyHolder> holder_p, const_data_ptr_t data, idx_t size)
	    : holder(std::move(holder_p)), data(data), size(size) {
	}

	data_ptr_t Ptr() override {
		return const_cast<data_ptr_t>(data);
	}
	idx_t Size() const override {
		return size;
	}

private:
	shared_ptr<ArrowBodyHolder> holder;
	const_data_ptr_t data;
	idx_t size;
};

constexpr idx_t kOwnedPieceBytes = 64 * 1024;
constexpr uint8_t kPadding[8] = {};

} // namespace

ArrowIpcBlock ColumnDataCollectionSerializer::Flush(AsyncFileWriter &writer) {
	ArrowIpcBlock block {NumericCast<int64_t>(writer.GetTotalWritten()), NumericCast<int32_t>(header.size), 0,
	                     NumericCast<int64_t>(contiguous_body ? body.size : body_length)};
	auto batch = writer.StartBatch();
	writer.WriteData(header.data.get(), header.size);
	if (contiguous_body) {
		if (body.size > 0) {
			writer.WriteData(body.data.get(), body.size);
		}
		batch.Finish();
		return block;
	}
	auto holder = make_shared_ptr<ArrowBodyHolder>();
	holder->array = std::move(array);
	holder->compressed = std::move(compressed);
	for (const auto &piece : body_pieces) {
		if (piece.size >= kOwnedPieceBytes) {
			writer.WriteData(make_uniq<ArrowBodyPiece>(holder, piece.data, piece.size));
		} else if (piece.size > 0) {
			writer.WriteData(piece.data, piece.size);
		}
		if (piece.padded_size > piece.size) {
			writer.WriteData(kPadding, piece.padded_size - piece.size);
		}
	}
	body_pieces.clear();
	compressed.clear();
	batch.Finish();
	return block;
}

ArrowIpcBlock ColumnDataCollectionSerializer::Flush(BufferedFileWriter &writer) {
	ArrowIpcBlock block {NumericCast<int64_t>(writer.GetTotalWritten()), NumericCast<int32_t>(header.size), 0,
	                     NumericCast<int64_t>(body_length)};
	writer.WriteData(header.data.get(), header.size);
	if (contiguous_body) {
		if (body.size > 0) {
			writer.WriteData(body.data.get(), body.size);
		}
		return block;
	}
	for (const auto &piece : body_pieces) {
		if (piece.size > 0) {
			writer.WriteData(piece.data, piece.size);
		}
		if (piece.padded_size > piece.size) {
			writer.WriteData(kPadding, piece.padded_size - piece.size);
		}
	}
	body_pieces.clear();
	compressed.clear();
	array.reset();
	return block;
}

ArrowIpcBytes ColumnDataCollectionSerializer::GetHeader() {
	auto result = std::move(header);
	header = ArrowIpcBytes();
	return result;
}

ArrowIpcBytes ColumnDataCollectionSerializer::GetBody() {
	auto result = std::move(body);
	body = ArrowIpcBytes();
	return result;
}

ArrowIpcBytes ColumnDataCollectionSerializer::GetMessage() {
	ArrowIpcBytes message;
	message.size = header.size + body.size;
	message.data = allocator.Allocate(MaxValue<idx_t>(message.size, 1));
	memcpy(message.data.get(), header.data.get(), header.size);
	if (body.size > 0) {
		memcpy(message.data.get() + header.size, body.data.get(), body.size);
	}
	header = ArrowIpcBytes();
	body = ArrowIpcBytes();
	return message;
}

} // namespace ext_arrow
} // namespace duckdb
