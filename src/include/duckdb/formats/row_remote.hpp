//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/row_remote.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/formats/row_ranges.hpp"
#include "duckdb/parallel/task_executor.hpp"

namespace duckdb {

struct CachingFileHandle;

struct FileRead {
	data_ptr_t target;
	idx_t size;
	idx_t location;
};

void ReadFileAt(Context &context, FileHandle &handle, const FileRead &read);
void ScheduleFileReads(TaskExecutor &executor, Context &context, FileHandle &handle, const vector<FileRead> &reads);
void ReadConcurrently(Context &context, FileHandle &handle, const vector<FileRead> &reads);

class RemoteRowSource : public RowSource {
public:
	static constexpr idx_t FIRST_BATCH_BYTES = idx_t(1) << 20;
	static constexpr idx_t MAX_BATCH_BYTES = idx_t(1) << 27;
	static constexpr idx_t CHUNK_BYTES = idx_t(1) << 22;

	RemoteRowSource(Context &context, FileHandle &handle, idx_t size, Allocator &allocator);

	idx_t Read(char *data, idx_t count, idx_t offset) const override;
	unique_ptr<RowSourceCursor> Cursor() override;
	optional_idx End() const override {
		return size;
	}

public:
	Context &context;
	FileHandle &handle;
	const idx_t size;
	Allocator &allocator;
	optional_ptr<CachingFileHandle> cached;
};

class RemoteRowCursor : public RowSourceCursor {
public:
	explicit RemoteRowCursor(const RemoteRowSource &source);
	~RemoteRowCursor() override;
	RemoteRowCursor(const RemoteRowCursor &) = delete;
	RemoteRowCursor &operator=(const RemoteRowCursor &) = delete;

	idx_t Read(char *data, idx_t count, idx_t offset) override;
	void Expect(idx_t begin, idx_t end) override;

private:
	struct Batch {
		idx_t begin = 0;
		idx_t end = 0;
		AllocatedData data;
		unique_ptr<TaskExecutor> executor;
		bool cached = false;
	};

	static bool Contains(const Batch &batch, idx_t position);
	void Launch(Batch &batch, idx_t begin, idx_t wanted_end);
	static void Await(Batch &batch);
	static void Discard(Batch &batch);
	void Advance(idx_t position, idx_t wanted_end);

	const RemoteRowSource &source;
	idx_t next_batch_size = RemoteRowSource::FIRST_BATCH_BYTES;
	idx_t launched_batches = 0;
	idx_t stop;
	Batch current;
	Batch next;
};

} // namespace duckdb
