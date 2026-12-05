#include "duckdb/formats/row_remote.hpp"

#include "duckdb/storage/external_file_cache/caching_file_system_wrapper.hpp"

#include <cstring>

namespace duckdb {

namespace {

constexpr idx_t MAX_READ_BYTES = idx_t(1) << 30;

} // namespace

void ReadFileAt(Context &context, FileHandle &handle, const FileRead &read) {
	for (idx_t done = 0; done < read.size; done += MAX_READ_BYTES) {
		const auto size = MinValue<idx_t>(MAX_READ_BYTES, read.size - done);
		handle.Read(context, read.target + done, size, read.location + done);
	}
}

void ScheduleFileReads(TaskExecutor &executor, Context &context, FileHandle &handle, const vector<FileRead> &reads) {
	for (const auto &read : reads) {
		executor.ScheduleTask([&context, &handle, read]() { ReadFileAt(context, handle, read); }, "FileReadTask");
	}
}

void ReadConcurrently(Context &context, FileHandle &handle, const vector<FileRead> &reads) {
	TaskExecutor executor(context, TaskSchedulerType::ASYNC);
	ScheduleFileReads(executor, context, handle, reads);
	executor.WorkOnTasks();
}

RemoteRowSource::RemoteRowSource(Context &context_p, FileHandle &handle_p, idx_t size_p, Allocator &allocator_p)
    : context(context_p), handle(handle_p), size(size_p), allocator(allocator_p),
      cached(CachingFileSystemWrapper::CachingHandle(handle_p)) {
	if (cached && !cached->CacheAllowed()) {
		cached = nullptr;
	}
}

idx_t RemoteRowSource::Read(char *data, idx_t count, idx_t offset) const {
	const idx_t available = offset < size ? MinValue(count, size - offset) : 0;
	if (available > 0) {
		ReadFileAt(context, handle, FileRead {data_ptr_cast(data), available, offset});
	}
	return available;
}

unique_ptr<RowSourceCursor> RemoteRowSource::Cursor() {
	return make_uniq<RemoteRowCursor>(*this);
}

RemoteRowCursor::RemoteRowCursor(const RemoteRowSource &source_p) : source(source_p), stop(source_p.size) {
}

RemoteRowCursor::~RemoteRowCursor() {
	Discard(current);
	Discard(next);
}

bool RemoteRowCursor::Contains(const Batch &batch, idx_t position) {
	return position >= batch.begin && position < batch.end;
}

void RemoteRowCursor::Launch(Batch &batch, idx_t begin, idx_t wanted_end) {
	const idx_t limit = begin < stop ? stop : MinValue(begin + RemoteRowSource::FIRST_BATCH_BYTES, source.size);
	batch.begin = begin;
	batch.end = MinValue(MaxValue(begin + MinValue<idx_t>(next_batch_size, limit - begin), wanted_end), source.size);
	next_batch_size = MinValue<idx_t>(next_batch_size * 2, RemoteRowSource::MAX_BATCH_BYTES);
	if (source.cached) {
		const idx_t needed = wanted_end > begin ? MaxValue(wanted_end - begin, RemoteRowSource::CHUNK_BYTES) : 0;
		const auto asked = source.cached.get_mutable()->ReadAhead(batch.end - begin, begin, needed);
		if (asked.IsValid()) {
			batch.end = MinValue(MaxValue(asked.GetIndex(), wanted_end), batch.end);
			batch.cached = true;
			launched_batches++;
			return;
		}
	}
	batch.data = source.allocator.Allocate(batch.end - batch.begin);
	vector<FileRead> chunks;
	for (idx_t chunk = batch.begin; chunk < batch.end; chunk += RemoteRowSource::CHUNK_BYTES) {
		const auto size = MinValue<idx_t>(RemoteRowSource::CHUNK_BYTES, batch.end - chunk);
		chunks.push_back(FileRead {batch.data.get() + (chunk - batch.begin), size, chunk});
	}
	batch.executor = make_uniq<TaskExecutor>(source.context, TaskSchedulerType::ASYNC);
	ScheduleFileReads(*batch.executor, source.context, source.handle, chunks);
	launched_batches++;
}

void RemoteRowCursor::Await(Batch &batch) {
	if (batch.executor) {
		auto executor = std::move(batch.executor);
		executor->WorkOnTasks();
	}
}

void RemoteRowCursor::Discard(Batch &batch) {
	if (batch.executor) {
		auto executor = std::move(batch.executor);
		executor->CancelAndDrain();
	}
	batch = Batch();
}

void RemoteRowCursor::Advance(idx_t position, idx_t wanted_end) {
	if (Contains(next, position)) {
		Await(next);
		std::swap(current, next);
		Discard(next);
	} else {
		Discard(current);
		Discard(next);
		Launch(current, position, wanted_end);
		Await(current);
	}
	if (current.end < stop && launched_batches > 1) {
		Launch(next, current.end, 0);
	}
}

void RemoteRowCursor::Expect(idx_t begin, idx_t end) {
	stop = MinValue(MaxValue(end, begin), source.size);
	if (next.end > next.begin && (next.end <= begin || next.begin >= stop)) {
		Discard(next);
	}
	if (current.end > current.begin && (current.end <= begin || current.begin >= stop)) {
		Discard(current);
	}
}

idx_t RemoteRowCursor::Read(char *out, idx_t count, idx_t offset) {
	if (offset >= source.size) {
		return 0;
	}
	count = MinValue(count, source.size - offset);
	idx_t done = 0;
	while (done < count) {
		const idx_t position = offset + done;
		if (!Contains(current, position)) {
			Advance(position, offset + count);
		}
		const idx_t available = MinValue(current.end - position, count - done);
		if (current.cached) {
			source.cached.get_mutable()->Read(available, position).CopyTo(data_ptr_cast(out + done), available);
		} else {
			memcpy(out + done, current.data.get() + (position - current.begin), available);
		}
		done += available;
	}
	return count;
}

} // namespace duckdb
