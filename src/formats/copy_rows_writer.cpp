#include "duckdb/formats/copy_rows_writer.hpp"

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/compressed_file_system.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/formats/copy_encoding.hpp"
#include "duckdb/formats/copy_file_writer.hpp"

#include <span>

namespace duckdb {
namespace {

constexpr size_t FLUSH_BYTES = size_t(1) << 20;
constexpr size_t BUFFER_CHUNK_MIN = size_t(64) << 10;
constexpr size_t BUFFER_CHUNK_MAX = size_t(1) << 20;

class ChunkPayload final : public AsyncWritePayload {
public:
	explicit ChunkPayload(message::Chunk *chunk) : chunk(chunk) {
	}
	~ChunkPayload() final {
		message::Chunk::Destroy(chunk);
	}

	data_ptr_t Ptr() final {
		return chunk->WritableData() + chunk->GetBegin();
	}
	idx_t Size() const final {
		return chunk->Size();
	}

private:
	message::Chunk *chunk;
};

struct CopyRowsCoder {
	CopyRowsCoder(ClientContext &context, const CopyRowsBindData &bind) : encoder(bind.MakeEncoder(context)) {
	}

	unique_ptr<CopyRowsEncoder> encoder;
	unique_ptr<PieceCompressor> compressor;
};

struct CopyRowsLocal final : public LocalFunctionData {
	CopyRowsLocal(ClientContext &context, const CopyRowsBindData &bind)
	    : coder(context, bind), buffer(BUFFER_CHUNK_MIN, BUFFER_CHUNK_MAX, BufferAllocator::Get(context)) {
	}

	CopyRowsCoder coder;
	message::Buffer buffer;
	size_t released = 0;
	idx_t rows = 0;
};

struct CopyRowsGlobal final : public CopyFileGlobalState {
	CopyRowsGlobal(ClientContext &context, const CopyRowsBindData &bind)
	    : allocator(BufferAllocator::Get(context)), encoding(bind.Encoding()) {
	}

	CopyFileWriter &File() final {
		return *file;
	}

	Allocator &allocator;
	unique_ptr<CopyFileWriter> file;
	const std::optional<TextEncoding> encoding;
	size_t strip = 0;
	atomic<bool> rows {false};
	mutex batch_coders_lock;
	vector<unique_ptr<CopyRowsCoder>> batch_coders;
	unique_ptr<CopyRowsLocal> document;
};

struct CopyRowsBatch final : public PreparedBatchData {
	unique_ptr<ColumnDataCollection> document;
	bool rows = false;
	idx_t row_count = 0;
	vector<unique_ptr<AsyncWritePayload>> payloads;
	unique_ptr<CompressedPiece> piece;
};

vector<std::span<const data_t>> Spans(const message::Chain &chain, size_t skip) {
	vector<std::span<const data_t>> spans;
	for (auto *chunk = chain.head; chunk; chunk = chunk->Next()) {
		const auto data = chunk->Data(chunk->GetEnd());
		const auto dropped = MinValue(skip, data.size());
		skip -= dropped;
		if (data.size() > dropped) {
			spans.push_back(data.subspan(dropped));
		}
	}
	return spans;
}

message::Chain Encoded(const CopyRowsGlobal &g, message::Chain chain, size_t strip) {
	message::Buffer buffer(BUFFER_CHUNK_MIN, BUFFER_CHUNK_MAX, g.allocator);
	message::Writer writer(buffer);
	CopyEncoder encoder(*g.encoding);
	for (const auto &span : Spans(chain, strip)) {
		encoder.Encode({const_char_ptr_cast(span.data()), span.size()}, writer);
	}
	writer.Commit(false);
	return std::move(buffer).ReleaseChain();
}

string TakeText(const CopyRowsGlobal &g, message::Buffer &buffer) {
	auto chain = buffer.ReleaseChain();
	if (g.encoding) {
		chain = Encoded(g, std::move(chain), 0);
	}
	string text;
	for (const auto &span : Spans(chain, 0)) {
		text.append(const_char_ptr_cast(span.data()), span.size());
	}
	return text;
}

void WriteFrame(CopyRowsGlobal &g, message::Buffer &buffer) {
	const auto frame = TakeText(g, buffer);
	if (!frame.empty()) {
		g.file->WriteFrame(const_data_ptr_cast(frame.data()), frame.size());
	}
}

void Prepare(const CopyRowsGlobal &g, unique_ptr<PieceCompressor> &compressor, message::Chain chain, idx_t rows,
             size_t strip, CopyRowsBatch &out) {
	out.rows = rows != 0 || chain.bytes != 0;
	if (chain.bytes == 0) {
		return;
	}
	if (g.encoding) {
		chain = Encoded(g, std::move(chain), strip);
		strip = 0;
	}
	if (g.file->Pieced()) {
		out.piece = g.file->Compress(Spans(chain, strip), compressor);
		return;
	}
	auto *chunk = std::exchange(chain.head, nullptr);
	chain.tail = nullptr;
	chain.bytes = 0;
	while (chunk) {
		auto *next = chunk->DetachNext();
		const auto dropped = MinValue(strip, chunk->Size());
		chunk->SetBegin(chunk->GetBegin() + dropped);
		strip -= dropped;
		if (chunk->Size() == 0) {
			message::Chunk::Destroy(chunk);
		} else {
			out.payloads.push_back(make_uniq<ChunkPayload>(chunk));
		}
		chunk = next;
	}
}

void Write(CopyRowsGlobal &g, CopyRowsBatch &prepared) {
	if (!prepared.rows) {
		return;
	}
	if (prepared.piece) {
		g.file->WriteRows(std::move(prepared.piece));
	} else {
		g.file->WriteRows(std::move(prepared.payloads));
	}
	g.rows.store(true, std::memory_order_relaxed);
}

void Flush(CopyRowsGlobal &g, CopyRowsLocal &l) {
	l.released = l.buffer.TotalCommitted();
	CopyRowsBatch prepared;
	Prepare(g, l.coder.compressor, l.buffer.ReleaseChain(), std::exchange(l.rows, 0), g.strip, prepared);
	Write(g, prepared);
}

unique_ptr<GlobalFunctionData> InitGlobal(ClientContext &context, const FunctionData &bind_data,
                                          const string &file_path) {
	auto &bind = bind_data.Cast<CopyRowsBindData>();
	auto g = make_uniq<CopyRowsGlobal>(context, bind);
	message::Buffer buffer(BUFFER_CHUNK_MIN, BUFFER_CHUNK_MAX, g->allocator);
	const auto separator = bind.RowSeparator();
	if (!separator.empty()) {
		message::Writer writer(buffer);
		writer.Write(separator);
		writer.Commit(false);
	}
	g->strip = separator.size();
	g->file = make_uniq<CopyFileWriter>(context, file_path, bind.Compression(), TakeText(*g, buffer),
	                                    bind.CompressionLevel());
	bind.WriteHeader(context, buffer);
	WriteFrame(*g, buffer);
	bind.WriteHeaderRows(context, buffer);
	CopyRowsBatch header_rows;
	unique_ptr<PieceCompressor> compressor;
	Prepare(*g, compressor, std::move(buffer).ReleaseChain(), 0, 0, header_rows);
	Write(*g, header_rows);
	return std::move(g);
}

unique_ptr<LocalFunctionData> InitLocal(ExecutionContext &context, const FunctionData &bind_data) {
	return make_uniq<CopyRowsLocal>(context.client, bind_data.Cast<CopyRowsBindData>());
}

void FlushFull(CopyRowsGlobal &g, CopyRowsLocal &l) {
	if (l.buffer.TotalCommitted() - l.released >= FLUSH_BYTES) {
		Flush(g, l);
	}
}

void AppendValues(CopyRowsGlobal &g, CopyRowsLocal &l, const Vector &values) {
	for (auto entry : values.Values<string_t>()) {
		if (!entry.IsValid()) {
			continue;
		}
		auto &value = entry.GetValue();
		if (value.GetSize() < FLUSH_BYTES) {
			message::Writer writer(l.buffer);
			writer.Write(std::string_view(value.GetData(), value.GetSize()));
			writer.Commit(false);
			FlushFull(g, l);
			continue;
		}
		Flush(g, l);
		g.file->WriteRows(const_data_ptr_cast(value.GetData()), value.GetSize(), l.coder.compressor);
		g.rows.store(true, std::memory_order_relaxed);
	}
}

void Append(const CopyRowsBindData &bind, CopyRowsGlobal &g, CopyRowsLocal &l, DataChunk &chunk) {
	l.rows += chunk.size();
	g.file->AddRows(chunk.size());
	if (bind.WritesValues()) {
		AppendValues(g, l, chunk.data[0]);
		return;
	}
	l.coder.encoder->Encode(chunk, l.buffer);
	FlushFull(g, l);
}

void Sink(ExecutionContext &, const FunctionData &bind_data, GlobalFunctionData &gstate, LocalFunctionData &lstate,
          DataChunk &input) {
	Append(bind_data.Cast<CopyRowsBindData>(), gstate.Cast<CopyRowsGlobal>(), lstate.Cast<CopyRowsLocal>(), input);
}

void Combine(ExecutionContext &, const FunctionData &, GlobalFunctionData &gstate, LocalFunctionData &lstate) {
	auto &l = lstate.Cast<CopyRowsLocal>();
	l.coder.encoder->Finish(l.buffer);
	Flush(gstate.Cast<CopyRowsGlobal>(), l);
}

void Finalize(ClientContext &, const FunctionData &bind_data, GlobalFunctionData &gstate) {
	auto &g = gstate.Cast<CopyRowsGlobal>();
	if (g.document) {
		g.document->coder.encoder->Finish(g.document->buffer);
		Flush(g, *g.document);
	}
	message::Buffer trailer(BUFFER_CHUNK_MIN, BUFFER_CHUNK_MAX, g.allocator);
	bind_data.Cast<CopyRowsBindData>().WriteTrailer(g.rows.load(std::memory_order_relaxed), trailer);
	WriteFrame(g, trailer);
	g.file->Close();
}

unique_ptr<CopyRowsCoder> TakeBatchCoder(ClientContext &context, const CopyRowsBindData &bind, CopyRowsGlobal &g) {
	{
		lock_guard<mutex> guard(g.batch_coders_lock);
		if (!g.batch_coders.empty()) {
			auto coder = std::move(g.batch_coders.back());
			g.batch_coders.pop_back();
			return coder;
		}
	}
	return make_uniq<CopyRowsCoder>(context, bind);
}

unique_ptr<PreparedBatchData> PrepareBatch(ClientContext &context, const FunctionData &bind_data,
                                           GlobalFunctionData &gstate, unique_ptr<ColumnDataCollection> collection) {
	auto &g = gstate.Cast<CopyRowsGlobal>();
	auto &bind = bind_data.Cast<CopyRowsBindData>();
	if (bind.WholeDocument() || (bind.WritesValues() && !g.file->Pieced())) {
		auto batch = make_uniq<CopyRowsBatch>();
		batch->document = std::move(collection);
		return std::move(batch);
	}
	auto coder = TakeBatchCoder(context, bind, g);
	message::Buffer buffer(BUFFER_CHUNK_MIN, BUFFER_CHUNK_MAX, g.allocator);
	for (auto &chunk : collection->Chunks()) {
		coder->encoder->Encode(chunk, buffer);
	}
	coder->encoder->Finish(buffer);
	auto batch = make_uniq<CopyRowsBatch>();
	batch->row_count = collection->Count();
	Prepare(g, coder->compressor, std::move(buffer).ReleaseChain(), collection->Count(), g.strip, *batch);
	lock_guard<mutex> guard(g.batch_coders_lock);
	g.batch_coders.push_back(std::move(coder));
	return std::move(batch);
}

void FlushBatch(ClientContext &context, const FunctionData &bind_data, GlobalFunctionData &gstate,
                PreparedBatchData &batch_p) {
	auto &g = gstate.Cast<CopyRowsGlobal>();
	auto &batch = batch_p.Cast<CopyRowsBatch>();
	if (!batch.document) {
		g.file->AddRows(batch.row_count);
		Write(g, batch);
		return;
	}
	auto &bind = bind_data.Cast<CopyRowsBindData>();
	if (!g.document) {
		g.document = make_uniq<CopyRowsLocal>(context, bind);
	}
	for (auto &chunk : batch.document->Chunks()) {
		Append(bind, g, *g.document, chunk);
	}
	Flush(g, *g.document);
}

optional_idx DesiredBatchSize(ClientContext &, const FunctionData &bind_data) {
	return bind_data.Cast<CopyRowsBindData>().DesiredBatchSize();
}

} // namespace

void SetCopyRowsCallbacks(CopyFunction &function) {
	function.copy_to_initialize_global = InitGlobal;
	function.copy_to_initialize_local = InitLocal;
	function.copy_to_sink = Sink;
	function.copy_to_combine = Combine;
	function.copy_to_finalize = Finalize;
	function.execution_mode = CopyFunction::ParallelUnlessOrdered;
	function.prepare_batch = PrepareBatch;
	function.flush_batch = FlushBatch;
	function.desired_batch_size = DesiredBatchSize;
	SetCopyFileCallbacks(function);
	function.parallel_sink = true;
}

} // namespace duckdb
