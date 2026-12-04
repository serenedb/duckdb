//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parallel/executor_task.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parallel/task.hpp"
#include "duckdb/common/optional_ptr.hpp"

namespace duckdb {
class Event;
class PhysicalOperator;
class ThreadContext;

//! Execute a task within an executor, including exception handling
//! This should be used within queries
class ExecutorTask : public Task {
public:
	//! Bounds the PROCESS_PARTIAL slices of the tasks the constructing thread executes, for the lifetime of the scope:
	//! a result collector pipeline task processes chunk_count chunks, other pipeline tasks keep the scheduler's slice
	//! and all others make one step
	class PartialChunkBound {
	public:
		explicit PartialChunkBound(idx_t chunk_count);
		~PartialChunkBound();

	private:
		idx_t previous;
	};

	ExecutorTask(Executor &executor, shared_ptr<Event> event);
	ExecutorTask(ClientContext &context, shared_ptr<Event> event, const PhysicalOperator &op);
	~ExecutorTask() override;

public:
	void Deschedule() override;
	void Reschedule() override;

public:
	Executor &executor;
	shared_ptr<Event> event;
	unique_ptr<ThreadContext> thread_context;
	optional_ptr<const PhysicalOperator> op;

private:
	ClientContext &context;

public:
	virtual TaskExecutionResult ExecuteTask(TaskExecutionMode mode) = 0;
	TaskExecutionResult Execute(TaskExecutionMode mode) override;

protected:
	//! The bound of the calling thread's scope, the maximum outside of one
	static idx_t GetPartialChunkBound();

private:
	static bool SliceEnds(TaskExecutionMode mode);
};

} // namespace duckdb
