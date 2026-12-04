#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_notifier.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"

namespace duckdb {

//! The wrapper the executor puts around every scheduled task
//! It owns the cancel check, the task notifier, the error handling and the task accounting, so that none of those
//! depend on what the task itself does
class TaskExecutorTask : public Task {
public:
	TaskExecutorTask(TaskExecutor &executor, unique_ptr<BaseExecutorTask> task_p)
	    : executor(executor), task(std::move(task_p)) {
	}

public:
	TaskExecutionResult Execute(TaskExecutionMode mode) override {
		FinishGuard guard(executor, task);
		if (IsStopped()) {
			return CancelTask();
		}
		TaskExecutionResult result;
		// A failed task-start notification must retire work before the guard publishes completion.
		bool task_body_started = false;
		try {
			TaskNotifier task_notifier {executor.context};
			task_body_started = true;
			do {
				result = task->ExecuteTaskStep();
			} while (result == TaskExecutionResult::TASK_NOT_FINISHED && !IsStopped() &&
			         !TaskScheduler::ShouldYield(mode));
		} catch (std::exception &ex) {
			executor.PushTaskError(ex);
			if (!task_body_started) {
				Retire();
			}
			return TaskExecutionResult::TASK_ERROR;
		} catch (...) { // LCOV_EXCL_START
			executor.PushTaskError("Unknown exception during task execution");
			if (!task_body_started) {
				Retire();
			}
			return TaskExecutionResult::TASK_ERROR;
		} // LCOV_EXCL_STOP
		if (result == TaskExecutionResult::TASK_NOT_FINISHED) {
			if (IsStopped()) {
				return CancelTask();
			}
			// yielded under PROCESS_PARTIAL: the scheduler re-enqueues this wrapper, keep the task's slot open
			guard.Dismiss();
			return TaskExecutionResult::TASK_NOT_FINISHED;
		}
		D_ASSERT(result == TaskExecutionResult::TASK_FINISHED);
		return TaskExecutionResult::TASK_FINISHED;
	}

	void Deschedule() override {
		throw InternalException("Tasks scheduled on a TaskExecutor cannot be descheduled");
	}

	void Reschedule() override {
		throw InternalException("Tasks scheduled on a TaskExecutor cannot be rescheduled");
	}

	string TaskType() const override {
		return task->TaskType();
	}

	//! Retire outstanding work without touching the executor's accounting
	void Retire() noexcept {
		try {
			CancelTask();
		} catch (...) {
			// Preserve the original exception if reporting a cancellation error fails.
		}
	}

	//! Hands the task back to a caller that could not start it
	unique_ptr<BaseExecutorTask> Release() {
		return std::move(task);
	}

private:
	//! Settles the executor's task counter on every exit path, so that a drain always terminates
	class FinishGuard {
	public:
		FinishGuard(TaskExecutor &executor, unique_ptr<BaseExecutorTask> &task) : executor(executor), task(task) {
		}
		~FinishGuard() {
			if (!dismissed) {
				task.reset();
				executor.FinishTask();
			}
		}
		//! Keep the task's slot open across a yield - the wrapper will run again and finish it later
		void Dismiss() {
			dismissed = true;
		}

	private:
		TaskExecutor &executor;
		unique_ptr<BaseExecutorTask> &task;
		bool dismissed = false;
	};

	//! Whether another task encountered an error or the executor was cancelled: the work left is not done anymore
	bool IsStopped() const {
		return executor.HasError() || executor.IsCancelled();
	}

	TaskExecutionResult CancelTask() {
		try {
			task->Cancel();
		} catch (std::exception &ex) {
			executor.PushTaskError(ex);
			return TaskExecutionResult::TASK_ERROR;
		} catch (...) { // LCOV_EXCL_START
			executor.PushTaskError("Unknown exception while cancelling a task");
			return TaskExecutionResult::TASK_ERROR;
		} // LCOV_EXCL_STOP
		return TaskExecutionResult::TASK_FINISHED;
	}

private:
	TaskExecutor &executor;
	unique_ptr<BaseExecutorTask> task;
};

TaskExecutor::TaskExecutor(TaskScheduler &scheduler, TaskSchedulerType type_p)
    : scheduler(scheduler), type(type_p), token(scheduler.CreateProducer()) {
}

TaskExecutor::TaskExecutor(TaskScheduler &scheduler, shared_ptr<SchedulerAccount> account, TaskSchedulerType type_p)
    : scheduler(scheduler), type(type_p), token(scheduler.CreateProducer(std::move(account))) {
}

static shared_ptr<SchedulerAccount> GetAccount(const Context &context) {
	auto client = context.TryGetClientContext();
	return client ? client->GetSchedulerAccount() : nullptr;
}

static TaskSchedulerType GetContextPool(const Context &context, TaskSchedulerType type) {
	auto client = context.TryGetClientContext();
	return client && type == TaskSchedulerType::ASYNC ? TaskScheduler::QueryAsyncPool(*client) : type;
}

TaskExecutor::TaskExecutor(ClientContext &context, TaskSchedulerType type_p)
    : TaskExecutor(context.GetContext(), type_p) {
}

TaskExecutor::TaskExecutor(Context &context_p, TaskSchedulerType type_p)
    : TaskExecutor(context_p.GetTaskScheduler(), GetAccount(context_p), GetContextPool(context_p, type_p)) {
	context = context_p;
}

TaskExecutor::~TaskExecutor() {
	// tasks can still be queued if we unwound between scheduling them and draining them
	// they hold a reference to this executor, so they must not outlive it
	try {
		CancelAndDrain();
	} catch (...) { // NOLINT
	}
}

void TaskExecutor::PushError(ErrorData error) {
	error_manager.PushError(std::move(error));
}

void TaskExecutor::PushTaskError(const std::exception &ex) {
	error_manager.PushTaskError([&]() { return ErrorData(ex); });
}

void TaskExecutor::PushTaskError(const char *message) {
	error_manager.PushTaskError([&]() { return ErrorData(message); });
}

bool TaskExecutor::HasError() {
	return error_manager.HasError();
}

void TaskExecutor::ThrowError() {
	error_manager.ThrowException();
}

ErrorData TaskExecutor::GetError() {
	return error_manager.GetError();
}

bool TaskExecutor::IsCancelled() const {
	return cancelled;
}

TaskSchedulerType TaskExecutor::GetPool() const {
	// an executor without a query can outlive a change of the async threads, so it picks the pool as it schedules
	if (type == TaskSchedulerType::ASYNC && !Context::TryGetClientContext(context) &&
	    scheduler.NumberOfAsyncThreads() == 0) {
		return TaskSchedulerType::REGULAR;
	}
	return type;
}

void TaskExecutor::ScheduleTask(unique_ptr<BaseExecutorTask> task) {
	// wrap before taking ownership of a slot, so that a failure to allocate the wrapper needs no rollback
	shared_ptr<TaskExecutorTask> scheduled_task;
	try {
		scheduled_task = make_shared_ptr<TaskExecutorTask>(*this, std::move(task));
	} catch (...) {
		if (task) {
			TaskExecutorTask unscheduled_task(*this, std::move(task));
			unscheduled_task.Retire();
		}
		throw;
	}
	{
		const annotated_lock_guard<annotated_mutex> lock(token->producer_lock);
		++total_tasks;
	}
	try {
		// hold on to our own reference, so that a task that fails to queue can still be retired
		shared_ptr<Task> queued = scheduled_task;
		scheduler.Enqueue(*token, &queued, 1, GetPool(), false);
	} catch (...) {
		{
			const annotated_lock_guard<annotated_mutex> lock(token->producer_lock);
			// We failed to schedule the task, so we decrement the total number of tasks, instead of incrementing
			// completed tasks count.
			--total_tasks;
			token->producer_cv.SignalAll();
		}
		scheduled_task->Retire();
		throw;
	}
}

void TaskExecutor::ScheduleTasks(vector<unique_ptr<BaseExecutorTask>> tasks) {
	if (tasks.empty()) {
		return;
	}
	if (tasks.size() == 1) {
		ScheduleTask(std::move(tasks.front()));
		return;
	}
	vector<shared_ptr<Task>> scheduled_tasks;
	bool accounted = false;
	try {
#ifdef DUCKDB_NO_THREADS
		// The no-threads bulk queue can publish a prefix before an allocation fails.
		for (auto &task : tasks) {
			ScheduleTask(std::move(task));
		}
#else
		scheduled_tasks.reserve(tasks.size());
		for (auto &task : tasks) {
			scheduled_tasks.push_back(make_shared_ptr<TaskExecutorTask>(*this, std::move(task)));
		}
		{
			const annotated_lock_guard<annotated_mutex> lock(token->producer_lock);
			total_tasks += tasks.size();
		}
		accounted = true;
		// The threaded bulk queue publishes all tasks or none, moving ownership on success.
		scheduler.Enqueue(*token, scheduled_tasks.data(), scheduled_tasks.size(), GetPool(), false);
#endif
	} catch (...) {
		if (accounted) {
			const annotated_lock_guard<annotated_mutex> lock(token->producer_lock);
			total_tasks -= tasks.size();
			token->producer_cv.SignalAll();
		}
		for (auto &task : scheduled_tasks) {
			static_cast<TaskExecutorTask &>(*task).Retire();
		}
		for (auto &task : tasks) {
			if (task) {
				TaskExecutorTask unscheduled_task(*this, std::move(task));
				unscheduled_task.Retire();
			}
		}
		throw;
	}
}

bool TaskExecutor::StartTask(unique_ptr<BaseExecutorTask> &task) {
	auto started = make_shared_ptr<TaskExecutorTask>(*this, std::move(task));
	{
		const annotated_lock_guard<annotated_mutex> lock(token->producer_lock);
		++total_tasks;
	}
	try {
		if (scheduler.StartBlockingTask(started)) {
			return true;
		}
	} catch (...) { // NOLINT
	}
	{
		const annotated_lock_guard<annotated_mutex> lock(token->producer_lock);
		--total_tasks;
		token->producer_cv.SignalAll();
	}
	task = started->Release();
	return false;
}

void TaskExecutor::ScheduleTask(unique_ptr<BaseExecutorTask> task, idx_t limit) {
	D_ASSERT(limit != 0);
	DrainTasks(limit);
	ScheduleTask(std::move(task));
}

void TaskExecutor::FinishTask() {
	const annotated_lock_guard<annotated_mutex> lk(token->producer_lock);
	++completed_tasks;
	token->producer_cv.SignalAll();
}

void TaskExecutor::WaitForProgress() {
	static constexpr auto WAIT = absl::Milliseconds(1);
	TaskScheduler::BlockingScope blocking;
	annotated_unique_lock<annotated_mutex> lk(token->producer_lock);
	token->producer_cv.WaitWithTimeout(lk.mutex(), WAIT);
}

void TaskExecutor::DrainTasks(idx_t limit) {
	// wait for all active tasks to finish, executing queued tasks on this thread where possible
	shared_ptr<Task> task_from_producer;
	while (true) {
		{
			annotated_unique_lock<annotated_mutex> lk(token->producer_lock);
			if (total_tasks - completed_tasks < limit) {
				break;
			}
			if (!scheduler.GetTaskFromProducerLocked(*token, task_from_producer)) {
				TaskScheduler::BlockingScope blocking;
				token->producer_cv.Wait(lk.mutex());
				continue;
			}
		}

		const auto res = task_from_producer->Execute(TaskExecutionMode::PROCESS_ALL);
		std::ignore = res;
		// PROCESS_ALL runs a task to completion, so a drain only ever sees a finished or errored task
		D_ASSERT(res == TaskExecutionResult::TASK_FINISHED || res == TaskExecutionResult::TASK_ERROR);
		task_from_producer.reset();
	}
}

void TaskExecutor::WorkOnTasks() {
	DrainTasks();

	// check if we ran into any errors while executing the tasks
	if (HasError()) {
		// throw the error
		ThrowError();
	}
}

void TaskExecutor::Join() {
	DrainTasks();
}

void TaskExecutor::CancelAndDrain() {
	// make tasks that have not started yet bail out instead of executing their work
	cancelled = true;
	DrainTasks();
}

bool TaskExecutor::GetTask(shared_ptr<Task> &task) {
	return scheduler.GetTaskFromProducer(*token, task);
}

BaseExecutorTask::BaseExecutorTask(TaskExecutor &executor) : executor(executor) {
}

TaskExecutor::JoinGuard::JoinGuard(TaskExecutor &executor) : executor(executor) {
}

TaskExecutor::JoinGuard::~JoinGuard() {
	try {
		executor.WorkOnTasks();
	} catch (...) { // NOLINT
	}
}

} // namespace duckdb
