#include "duckdb/parallel/executor_task.hpp"
#include "duckdb/parallel/task_notifier.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/execution/executor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/thread_context.hpp"

namespace duckdb {

//! Trivially destructible, so no thread_local destructor is registered
static thread_local idx_t partial_chunk_bound = NumericLimits<idx_t>::Maximum(); // NOLINT

ExecutorTask::PartialChunkBound::PartialChunkBound(idx_t chunk_count) : previous(partial_chunk_bound) {
	partial_chunk_bound = chunk_count;
}

ExecutorTask::PartialChunkBound::~PartialChunkBound() {
	partial_chunk_bound = previous;
}

idx_t ExecutorTask::GetPartialChunkBound() {
	return partial_chunk_bound;
}

bool ExecutorTask::SliceEnds(TaskExecutionMode mode) {
	if (mode == TaskExecutionMode::PROCESS_ALL) {
		return false;
	}
	return partial_chunk_bound != NumericLimits<idx_t>::Maximum() || TaskScheduler::ShouldYield();
}

ExecutorTask::ExecutorTask(Executor &executor_p, shared_ptr<Event> event_p)
    : executor(executor_p), event(std::move(event_p)), context(executor_p.context) {
	executor.RegisterTask();
}

ExecutorTask::ExecutorTask(ClientContext &context_p, shared_ptr<Event> event_p, const PhysicalOperator &op_p)
    : executor(Executor::Get(context_p)), event(std::move(event_p)), op(&op_p), context(context_p) {
	thread_context = make_uniq<ThreadContext>(context_p);
	executor.RegisterTask();
}

ExecutorTask::~ExecutorTask() {
	if (thread_context) {
		executor.Flush(*thread_context);
	}
	thread_context.reset();
	event.reset();
	executor.UnregisterTask();
}

void ExecutorTask::Deschedule() {
	auto this_ptr = shared_from_this();
	executor.AddToBeRescheduled(this_ptr);
}

void ExecutorTask::Reschedule() {
	auto this_ptr = shared_from_this();
	executor.RescheduleTask(this_ptr);
}

TaskExecutionResult ExecutorTask::Execute(TaskExecutionMode mode) {
	try {
		if (thread_context) {
			TaskExecutionResult result;
			do {
				TaskNotifier task_notifier {&context.GetContext()};
				thread_context->profiler.StartOperator(op);
				result = ExecuteTask(mode);
				thread_context->profiler.EndOperator(nullptr);
				executor.Flush(*thread_context);
			} while (result == TaskExecutionResult::TASK_NOT_FINISHED && !SliceEnds(mode));
			return result;
		} else {
			TaskNotifier task_notifier {&context.GetContext()};
			TaskExecutionResult result;
			do {
				result = ExecuteTask(mode);
			} while (result == TaskExecutionResult::TASK_NOT_FINISHED && !SliceEnds(mode));
			return result;
		}
	} catch (std::exception &ex) {
		executor.PushTaskError(ex);
	} catch (...) { // LCOV_EXCL_START
		executor.PushTaskError("Unknown exception in ExecutorTask::Execute");
	} // LCOV_EXCL_STOP
	return TaskExecutionResult::TASK_ERROR;
}

} // namespace duckdb
