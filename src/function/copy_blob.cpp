#include "duckdb/common/file_system.hpp"
#include "duckdb/formats/copy_file_writer.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/built_in_functions.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

//----------------------------------------------------------------------------------------------------------------------
// Bind
//----------------------------------------------------------------------------------------------------------------------
namespace {

struct WriteBlobBindData final : public TableFunctionData {
	FileCompressionType compression_type = FileCompressionType::AUTO_DETECT;
	optional<int64_t> compression_level;
};

string ParseStringOption(const Value &value, const Identifier &option_name) {
	if (value.IsNull()) {
		return string();
	}
	if (value.type().id() == LogicalTypeId::LIST) {
		auto &children = ListValue::GetChildren(value);
		if (children.size() != 1) {
			throw BinderException("%s expects a single argument as a string value", option_name);
		}
		return ParseStringOption(children[0], option_name);
	}
	if (value.type().id() != LogicalTypeId::VARCHAR) {
		throw BinderException("%s expects a string argument!", option_name);
	}
	return value.GetValue<string>();
}

unique_ptr<FunctionData> WriteBlobBind(ClientContext &context, CopyFunctionBindInput &input,
                                       const vector<Identifier> &names, const vector<LogicalType> &sql_types) {
	if (sql_types.size() != 1 || sql_types.back().id() != LogicalTypeId::BLOB) {
		throw BinderException("\"COPY (FORMAT BLOB)\" only supports a single BLOB column");
	}

	auto result = make_uniq<WriteBlobBindData>();

	for (auto &[option_name, option_values] : input.info.options) {
		if (option_name == "compression") {
			auto compression_str = ParseStringOption(option_values[0], option_name);
			result->compression_type = FileCompressionType(compression_str);
		} else if (option_name == "compression_level") {
			result->compression_level = option_values[0].GetValue<int64_t>();
		} else {
			throw BinderException("Unrecognized option for COPY (FORMAT BLOB): %s", SQLIdentifier(option_name));
		}
	}
	AppendCompressionExtension(input.file_extension, result->compression_type);

	return std::move(result);
}

//----------------------------------------------------------------------------------------------------------------------
// Global State
//----------------------------------------------------------------------------------------------------------------------
struct WriteBlobGlobalState final : public GlobalFunctionData {
	WriteBlobGlobalState(ClientContext &context, const string &file_path, const WriteBlobBindData &bind_data)
	    : file(context, file_path, bind_data.compression_type, string(), bind_data.compression_level) {
	}

	CopyFileWriter file;
};

unique_ptr<GlobalFunctionData> WriteBlobInitializeGlobal(ClientContext &context, FunctionData &bind_data,
                                                         const string &file_path) {
	return make_uniq<WriteBlobGlobalState>(context, file_path, bind_data.Cast<WriteBlobBindData>());
}

//----------------------------------------------------------------------------------------------------------------------
// Local State
//----------------------------------------------------------------------------------------------------------------------
constexpr idx_t BLOB_BUFFER_BYTES = idx_t(4) << 20;

struct WriteBlobLocalState final : public LocalFunctionData {
	string buffer;
	unique_ptr<PieceCompressor> compressor;
};

unique_ptr<LocalFunctionData> WriteBlobInitializeLocal(ExecutionContext &context, FunctionData &bind_data) {
	return make_uniq_base<LocalFunctionData, WriteBlobLocalState>();
}

void AppendBlobs(DataChunk &chunk, string &buffer) {
	D_ASSERT(chunk.ColumnCount() == 1);
	for (auto entry : chunk.data[0].Values<string_t>()) {
		if (entry.IsValid()) {
			auto &blob = entry.GetValue();
			buffer.append(blob.GetData(), blob.GetSize());
		}
	}
}

void WriteBuffer(WriteBlobGlobalState &state, WriteBlobLocalState &local) {
	if (local.buffer.empty()) {
		return;
	}
	state.file.WriteRows(const_data_ptr_cast(local.buffer.data()), local.buffer.size(), local.compressor);
	local.buffer.clear();
}

//----------------------------------------------------------------------------------------------------------------------
// Sink
//----------------------------------------------------------------------------------------------------------------------
void WriteBlobSink(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                   LocalFunctionData &lstate, DataChunk &input) {
	auto &local = lstate.Cast<WriteBlobLocalState>();
	AppendBlobs(input, local.buffer);
	if (local.buffer.size() >= BLOB_BUFFER_BYTES) {
		WriteBuffer(gstate.Cast<WriteBlobGlobalState>(), local);
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Prepare Batch
//----------------------------------------------------------------------------------------------------------------------
struct WriteBlobPreparedBatch final : public PreparedBatchData {
	string buffer;
	unique_ptr<CompressedPiece> piece;
};

unique_ptr<PreparedBatchData> WriteBlobPrepareBatch(ClientContext &context, FunctionData &bind_data,
                                                    GlobalFunctionData &gstate,
                                                    unique_ptr<ColumnDataCollection> collection) {
	auto &state = gstate.Cast<WriteBlobGlobalState>();
	auto result = make_uniq<WriteBlobPreparedBatch>();
	for (auto &chunk : collection->Chunks()) {
		AppendBlobs(chunk, result->buffer);
	}
	if (state.file.Pieced() && !result->buffer.empty()) {
		unique_ptr<PieceCompressor> compressor;
		const std::span<const data_t> rows(const_data_ptr_cast(result->buffer.data()), result->buffer.size());
		result->piece = state.file.Compress({&rows, 1}, compressor);
		result->buffer.clear();
	}
	return std::move(result);
}

//----------------------------------------------------------------------------------------------------------------------
// Flush Batch
//----------------------------------------------------------------------------------------------------------------------
void WriteBlobFlushBatch(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                         PreparedBatchData &batch) {
	auto &state = gstate.Cast<WriteBlobGlobalState>();
	auto &blob_batch = batch.Cast<WriteBlobPreparedBatch>();
	if (blob_batch.piece) {
		state.file.WriteRows(std::move(blob_batch.piece));
	} else if (!blob_batch.buffer.empty()) {
		state.file.WriteRows(const_data_ptr_cast(blob_batch.buffer.data()), blob_batch.buffer.size());
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Combine
//----------------------------------------------------------------------------------------------------------------------
void WriteBlobCombine(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
                      LocalFunctionData &lstate) {
	WriteBuffer(gstate.Cast<WriteBlobGlobalState>(), lstate.Cast<WriteBlobLocalState>());
}

//----------------------------------------------------------------------------------------------------------------------
// Finalize
//----------------------------------------------------------------------------------------------------------------------
void WriteBlobFinalize(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &gstate) {
	gstate.Cast<WriteBlobGlobalState>().file.Close();
}

} // namespace

//----------------------------------------------------------------------------------------------------------------------
// Register
//----------------------------------------------------------------------------------------------------------------------
void BuiltinFunctions::RegisterCopyFunctions() {
	CopyFunction info("blob");
	info.copy_to_bind = WriteBlobBind;
	info.copy_to_initialize_local = WriteBlobInitializeLocal;
	info.copy_to_initialize_global = WriteBlobInitializeGlobal;
	info.copy_to_sink = WriteBlobSink;
	info.copy_to_combine = WriteBlobCombine;
	info.copy_to_finalize = WriteBlobFinalize;
	info.execution_mode = CopyFunction::ParallelUnlessOrdered;
	info.prepare_batch = WriteBlobPrepareBatch;
	info.flush_batch = WriteBlobFlushBatch;
	info.extension = "blob";
	info.parallel_sink = true;

	AddFunction(info);
}

} // namespace duckdb
