#include "duckdb/parallel/task_scheduler.hpp"

#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/fault_points.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/time_point.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/user_settings.hpp"
#include "duckdb/parallel/task_scheduler_pool.hpp"
#include "duckdb/parallel/task_scheduler_queue.hpp"
#include "duckdb/storage/block_allocator.hpp"

#ifndef DUCKDB_NO_THREADS
#include "lightweightsemaphore.h"
#include "duckdb/common/thread.hpp"

#include <thread>
#endif

#if defined(_WIN32)
#include <windows.h>
#elif defined(__GNUC__)
#include <sched.h>
#include <unistd.h>
#if defined(__GLIBC__) || defined(__linux__) || defined(__APPLE__)
#include <pthread.h>
#endif
#endif

namespace duckdb {

static constexpr int64_t MIN_SLICE_NANOS = TaskSchedulerQueue::TURN_NANOS;
static constexpr int64_t INITIAL_FLUSH_WAIT = 500000;

struct SchedulerWorker {
	SchedulerWorker(TaskScheduler &scheduler_p, const atomic<bool> &marker_p,
	                optional_ptr<TaskSchedulerPoolWorker> thread_p)
	    : scheduler(scheduler_p), marker(marker_p), thread(thread_p), spare(thread && thread->spare) {
	}

	TaskScheduler &scheduler;
	const atomic<bool> &marker;
	optional_ptr<TaskSchedulerPoolWorker> thread;
	const bool spare;
	//! The task the worker took. It stays here until the worker is done with it, so that an exception in the
	//! bookkeeping of the worker neither loses the task nor runs it twice
	shared_ptr<Task> task;
	bool executing = false;
	TaskExecutionResult result = TaskExecutionResult::TASK_FINISHED;
	idx_t task_retries = 0;
	//! Only a thread that ran a task since its last flush has allocations to flush, both blocks and the jemalloc cache
	//! of the allocator, so other threads skip the flush and leave the trim of the system heap to the threads that ran
	//! tasks
	bool flush_pending = false;
	bool ran_task = false;
	shared_ptr<SchedulerAccount> account;
	shared_ptr<SchedulerAccount> handoff;
	bool handoff_claimed = false;
	SchedulerWorker *next_woken = nullptr;
	int64_t bound_used = 0;
	bool rotate = false;
	bool arrival_leave = false;
	idx_t idle_phase = 0;
	int64_t slice_start = 0;
	int64_t blocked_ticks = 0;
	int64_t blocked_since = 0;
	idx_t blocking_depth = 0;
	idx_t wait_depth = 0;
	bool in_task = false;
	bool holds_slot = false;
	bool released_slot = false;
	bool must_yield = false;
	bool retired = false;
	idx_t index = DConstants::INVALID_INDEX;
	atomic<bool> woken {false};
#ifndef DUCKDB_NO_THREADS
	duckdb_moodycamel::LightweightSemaphore semaphore;
#endif
};

static thread_local SchedulerWorker *current_worker = nullptr; // NOLINT
static thread_local int64_t driver_slice_start = 0;            // NOLINT

static int64_t MinSliceTicks() {
	static const int64_t ticks = TimePoint::FromNanos(MIN_SLICE_NANOS);
	return ticks;
}

static constexpr const char *WORKER_THREAD_NAME = "sdb_worker";
static constexpr const char *BLOCKING_THREAD_NAME = "sdb_blocking";

static void SetThreadName(const char *name) {
#if !defined(DUCKDB_NO_THREADS) && defined(__linux__)
	pthread_setname_np(pthread_self(), name);
#elif !defined(DUCKDB_NO_THREADS) && defined(__APPLE__)
	pthread_setname_np(name);
#else
	(void)name;
#endif
}

static bool EnterBlocking(SchedulerWorker &worker) {
	if (worker.blocking_depth++ > 0) {
		return false;
	}
	SetThreadName(BLOCKING_THREAD_NAME);
	return true;
}

static bool LeaveBlocking(SchedulerWorker &worker) {
	if (--worker.blocking_depth > 0) {
		return false;
	}
	SetThreadName(WORKER_THREAD_NAME);
	return true;
}

static void BeginWait(SchedulerWorker &worker) {
	if (worker.wait_depth++ == 0 && worker.thread) {
		worker.thread->BeginWait();
	}
}

static void EndWait(SchedulerWorker &worker) {
	if (--worker.wait_depth == 0 && worker.thread) {
		worker.thread->EndWait();
	}
}

static void ExecuteHeldTask(SchedulerWorker &worker, TaskExecutionMode mode) {
	worker.flush_pending = worker.ran_task = true;
	worker.executing = true;
	worker.result = worker.task->Execute(mode);
	worker.executing = false;
}

TaskScheduler::BlockingScope::BlockingScope() : BlockingScope(true) {
}

TaskScheduler::BlockingScope::BlockingScope(bool wake) : worker(current_worker) {
	if (!worker) {
		return;
	}
	BeginWait(*worker);
	if (!EnterBlocking(*worker)) {
		return;
	}
	worker->blocked_since = TimePoint::Now();
	worker->scheduler.ReleaseRotation(*worker);
	worker->scheduler.ReleaseClaims(*worker, wake);
	if (worker->account) {
		worker->scheduler.queue.Detach(*worker->account);
	}
	worker->scheduler.ReleaseSlot(*worker, wake);
}

TaskScheduler::BlockingScope::~BlockingScope() {
	if (!worker) {
		return;
	}
	EndWait(*worker);
	if (!LeaveBlocking(*worker)) {
		return;
	}
	worker->blocked_ticks += TimePoint::Now() - worker->blocked_since;
	if (worker->account) {
		worker->scheduler.queue.Attach(*worker->account);
	}
	worker->scheduler.ReacquireSlot(*worker);
}

TaskScheduler::DriverSlice::DriverSlice() : previous(driver_slice_start) {
	if (!current_worker && !previous) {
		driver_slice_start = TimePoint::Now();
	}
}

TaskScheduler::DriverSlice::~DriverSlice() {
	driver_slice_start = previous;
}

TaskScheduler::TaskScheduler(DatabaseInstance &db)
    : db(db), relaunch_requested(true), pool(make_uniq<TaskSchedulerPool>(db)),
      background_account(CreateAccount(SchedulerClass::BACKGROUND)) {
	BlockAllocator::Get(db).SetScheduler(*this);
}

void TaskScheduler::Join() {
#ifndef DUCKDB_NO_THREADS
	pool->RelaunchThreads(*this, true);
#endif
}

TaskScheduler::~TaskScheduler() {
#ifndef DUCKDB_NO_THREADS
	try {
		Join();
		BlockAllocator::Get(db).FlushOnShutdown();
	} catch (...) {
		// nothing we can do in the destructor if this fails
	}
#endif
	BlockAllocator::Get(db).ClearScheduler();
}

TaskScheduler &TaskScheduler::GetScheduler(ClientContext &context) {
	return GetScheduler(DatabaseInstance::GetDatabase(context));
}

TaskScheduler &TaskScheduler::GetScheduler(DatabaseInstance &db) {
	return db.GetScheduler();
}

shared_ptr<SchedulerAccount> TaskScheduler::CreateAccount(SchedulerClass scheduler_class) {
	return make_shared_ptr<SchedulerAccount>(queue, scheduler_class);
}

unique_ptr<ProducerToken> TaskScheduler::CreateProducer() {
	return CreateProducer(background_account);
}

unique_ptr<ProducerToken> TaskScheduler::CreateProducer(shared_ptr<SchedulerAccount> account) {
	return make_uniq<ProducerToken>(*this, account ? std::move(account) : background_account);
}

void TaskScheduler::ScheduleTask(ProducerToken &token, shared_ptr<Task> task) {
	ScheduleTask(token, std::move(task), TaskSchedulerType::REGULAR);
}

void TaskScheduler::ScheduleTasks(ProducerToken &producer, std::span<shared_ptr<Task>> tasks) {
	ScheduleTasks(producer, tasks, TaskSchedulerType::REGULAR);
}

void TaskScheduler::ScheduleTask(ProducerToken &token, shared_ptr<Task> task, TaskSchedulerType pool_type) {
	Enqueue(token, &task, 1, pool_type, true);
}

void TaskScheduler::ScheduleTasks(ProducerToken &producer, std::span<shared_ptr<Task>> tasks,
                                  TaskSchedulerType pool_type) {
	Enqueue(producer, tasks.data(), tasks.size(), pool_type, true);
}

void TaskScheduler::ScheduleConcurrentTask(ProducerToken &producer, shared_ptr<Task> task) {
	Enqueue(producer, &task, 1, TaskSchedulerType::REGULAR, false);
}

void TaskScheduler::ScheduleConcurrentTasks(ProducerToken &producer, std::span<shared_ptr<Task>> tasks) {
	Enqueue(producer, tasks.data(), tasks.size(), TaskSchedulerType::REGULAR, false);
}

bool TaskScheduler::StartBlockingTask(shared_ptr<Task> task) {
#ifndef DUCKDB_NO_THREADS
	if (!HasWorkers()) {
		return false;
	}
	task->blocking = true;
	const auto started = task.get();
	{
		const annotated_lock_guard<annotated_mutex> guard(started_lock);
		started_tasks.push_back(std::move(task));
		blocked.fetch_add(1, std::memory_order_seq_cst);
		started_count.fetch_add(1, std::memory_order_seq_cst);
	}
	idx_t index;
	if (idle_count.load(std::memory_order_seq_cst) != 0 && ClaimIdle(index)) {
		idle_count.fetch_sub(1, std::memory_order_relaxed);
		workers[index].load(std::memory_order_acquire)->semaphore.signal();
		return true;
	}
	if (SpawnSpare()) {
		return true;
	}
	{
		const annotated_lock_guard<annotated_mutex> guard(started_lock);
		const auto entry = std::find_if(started_tasks.begin(), started_tasks.end(),
		                                [&](const shared_ptr<Task> &candidate) { return candidate.get() == started; });
		if (entry == started_tasks.end()) {
			return true;
		}
		started_tasks.erase(entry);
		started_count.fetch_sub(1, std::memory_order_relaxed);
	}
	Unblock();
#endif
	return false;
}

void TaskScheduler::Enqueue(ProducerToken &producer, shared_ptr<Task> *tasks, idx_t count, TaskSchedulerType pool_type,
                            bool keep_in_task) {
	if (count == 0) {
		return;
	}
	const auto account = producer.account;
	const bool blocking =
	    pool_type != TaskSchedulerType::REGULAR || account->scheduler_class == SchedulerClass::BACKGROUND;
	bool activated;
	bool keep_claim;
	{
		const annotated_lock_guard<annotated_mutex> producer_guard(producer.producer_lock);
		for (idx_t i = 0; i < count; i++) {
			tasks[i]->token = producer;
			tasks[i]->blocking = blocking;
		}
		keep_claim = !blocking && count == 1 && current_worker && (keep_in_task || !current_worker->in_task) &&
		             !current_worker->rotate && current_worker->account.get() == account.get();
		activated = queue.Enqueue(producer, tasks, count, keep_claim);
		producer.epoch++;
		producer.producer_cv.SignalAll();
	}
	if (activated) {
		queue.Publish(*account);
	}
	SDB_IF_FAILURE("scheduler_enqueue_finds_no_free_slot") {
		return;
	}
	if (!keep_claim) {
		Wake(count, account.get());
	}
}

bool TaskScheduler::GetTaskFromProducer(ProducerToken &token, shared_ptr<Task> &task) {
	const annotated_lock_guard<annotated_mutex> lock(token.producer_lock);
	return GetTaskFromProducerLocked(token, task);
}

bool TaskScheduler::GetTaskFromProducerLocked(ProducerToken &token, shared_ptr<Task> &task) {
	return queue.DequeueFromProducer(token, task);
}

void TaskScheduler::Wake(idx_t count, optional_ptr<SchedulerAccount> account) {
#ifndef DUCKDB_NO_THREADS
	const auto slots = target.load(std::memory_order_seq_cst);
	const auto pending = waking.load(std::memory_order_seq_cst);
	const auto busy = running.load(std::memory_order_seq_cst) + pending;
	const auto queued = queue.GetTasksInQueue();
	count = MinValue<idx_t>(count, slots > busy ? slots - busy : 0);
	count = MinValue<idx_t>(count, queued > pending ? queued - pending : 0);
	idx_t index;
	while (count != 0 && idle_count.load(std::memory_order_seq_cst) != 0 && ClaimIdle(index)) {
		idle_count.fetch_sub(1, std::memory_order_relaxed);
		auto &worker = *workers[index].load(std::memory_order_acquire);
		if (account) {
			worker.handoff = account->shared_from_this();
		}
		worker.woken.store(true, std::memory_order_release);
		waking.fetch_add(1, std::memory_order_relaxed);
		worker.semaphore.signal();
		count--;
	}
	while (count > 0 && SpawnSpare()) {
		count--;
	}
#endif
}

void TaskScheduler::ReleaseHandoff(SchedulerWorker &worker) {
	auto account = std::move(worker.handoff);
	if (std::exchange(worker.handoff_claimed, false) && queue.Leave(*account)) {
		Wake(1, account.get());
	}
}

bool TaskScheduler::SpawnSpare() {
	auto current = spares.load(std::memory_order_seq_cst);
	while (current < blocked.load(std::memory_order_seq_cst) &&
	       current + target.load(std::memory_order_seq_cst) < MAX_WORKERS) {
		if (spares.compare_exchange_weak(current, current + 1, std::memory_order_seq_cst)) {
			if (!pool->SpawnSpare(*this)) {
				spares.fetch_sub(1, std::memory_order_seq_cst);
				return false;
			}
			return true;
		}
	}
	return false;
}

bool TaskScheduler::RetireSpare(SchedulerWorker &worker) {
	auto current = spares.load(std::memory_order_seq_cst);
	while (current > blocked.load(std::memory_order_seq_cst) + target.load(std::memory_order_seq_cst)) {
		if (spares.compare_exchange_weak(current, current - 1, std::memory_order_seq_cst)) {
			worker.retired = true;
			return true;
		}
	}
	return false;
}

void TaskScheduler::RetireIdleSpare() {
#ifndef DUCKDB_NO_THREADS
	for (idx_t word = 0; word < WORKER_WORDS; word++) {
		auto bits = idle_bits[word].load(std::memory_order_seq_cst) & spare_bits[word].load(std::memory_order_relaxed);
		while (bits) {
			const auto bit = static_cast<idx_t>(__builtin_ctzll(bits));
			const auto mask = uint64_t(1) << bit;
			bits &= bits - 1;
			if (!(idle_bits[word].fetch_and(~mask, std::memory_order_seq_cst) & mask)) {
				continue;
			}
			idle_count.fetch_sub(1, std::memory_order_relaxed);
			auto &worker = *workers[word * 64 + bit].load(std::memory_order_acquire);
			const bool spare = worker.spare;
			if (spare) {
				RetireSpare(worker);
			}
			worker.semaphore.signal();
			if (spare) {
				return;
			}
		}
	}
#endif
}

void TaskScheduler::WakeAll() {
#ifndef DUCKDB_NO_THREADS
	for (idx_t word = 0; word < WORKER_WORDS; word++) {
		auto bits = idle_bits[word].exchange(0, std::memory_order_seq_cst);
		while (bits) {
			const auto bit = static_cast<idx_t>(__builtin_ctzll(bits));
			bits &= bits - 1;
			idle_count.fetch_sub(1, std::memory_order_relaxed);
			auto worker = workers[word * 64 + bit].load(std::memory_order_acquire);
			worker->woken.store(true, std::memory_order_release);
			waking.fetch_add(1, std::memory_order_relaxed);
			worker->semaphore.signal();
		}
	}
#endif
}

void TaskScheduler::SetTargetThreads(idx_t count) {
	const auto previous = std::exchange(pool_slots, count);
	target.fetch_add(count - previous, std::memory_order_seq_cst);
	if (count > previous && queue.HasQueuedTasks()) {
		Wake(count - previous, nullptr);
	}
}

void TaskScheduler::Leave(SchedulerWorker &worker) {
	if (!worker.account) {
		return;
	}
	queue.Charge(*worker.account, TimePoint::ToNanos(worker.bound_used));
	const auto account = std::move(worker.account);
	worker.bound_used = 0;
	worker.rotate = false;
	if (queue.Leave(*account)) {
		Wake(1, account.get());
	}
}

bool TaskScheduler::Rebind(SchedulerWorker &worker) {
	Leave(worker);
	const bool arrival = worker.arrival_leave;
	if (arrival || (queue.HasListed() && queue.HasQueuedTasks())) {
		worker.account = Dispatch();
	}
	if (arrival) {
		worker.arrival_leave = false;
		queue.Arrived();
	}
	return worker.account != nullptr;
}

bool TaskScheduler::LockToDispatch() {
	if (queue.lock.try_lock()) {
		return true;
	}
	if (lock_waiter.load(std::memory_order_seq_cst) || lock_waiter.exchange(true, std::memory_order_seq_cst)) {
		return false;
	}
	queue.lock.lock();
	lock_waiter.store(false, std::memory_order_seq_cst);
	return true;
}

shared_ptr<SchedulerAccount> TaskScheduler::Dispatch() {
	if (!LockToDispatch()) {
		return nullptr;
	}
	return DispatchLocked();
}

shared_ptr<SchedulerAccount> TaskScheduler::DispatchLocked() {
	queue.selecting.store(true, std::memory_order_seq_cst);
	auto selected = queue.Select();
	auto woken = HandOffListed(selected ? 1 : 0);
	queue.selecting.store(false, std::memory_order_seq_cst);
	queue.lock.unlock();
	while (woken) {
		std::exchange(woken, woken->next_woken)->semaphore.signal();
	}
	if (queue.HasListed() && queue.HasQueuedTasks()) {
		Wake(1, nullptr);
	}
	return selected;
}

SchedulerWorker *TaskScheduler::HandOffListed(idx_t reserved) {
	SchedulerWorker *woken = nullptr;
#ifndef DUCKDB_NO_THREADS
	while (idle_count.load(std::memory_order_seq_cst) != 0) {
		const auto pending = waking.load(std::memory_order_relaxed);
		const auto busy = running.load(std::memory_order_relaxed) + pending;
		if (busy >= target.load(std::memory_order_relaxed) || queue.GetTasksInQueue() <= pending + reserved) {
			break;
		}
		auto account = queue.Select();
		if (!account) {
			break;
		}
		idx_t index;
		if (!ClaimIdle(index)) {
			queue.Leave(*account);
			break;
		}
		idle_count.fetch_sub(1, std::memory_order_relaxed);
		auto &worker = *workers[index].load(std::memory_order_acquire);
		worker.handoff = std::move(account);
		worker.handoff_claimed = true;
		worker.woken.store(true, std::memory_order_release);
		waking.fetch_add(1, std::memory_order_relaxed);
		worker.next_woken = woken;
		woken = &worker;
	}
#endif
	return woken;
}

void TaskScheduler::ReleaseClaims(SchedulerWorker &worker, bool wake) {
	if (worker.account && queue.Unclaim(*worker.account) && wake) {
		Wake(1, worker.account.get());
	}
}

void TaskScheduler::ReleaseRotation(SchedulerWorker &worker) {
	if (!std::exchange(worker.rotate, false)) {
		return;
	}
	{
		const annotated_lock_guard<annotated_mutex> guard(queue.lock);
		queue.Refresh();
	}
	if (std::exchange(worker.arrival_leave, false)) {
		queue.Arrived();
	}
	if (queue.HasListed() && queue.HasQueuedTasks()) {
		Wake(1, nullptr);
	}
}

void TaskScheduler::Unbind(SchedulerWorker &worker) {
	ReleaseRotation(worker);
	ReleaseHandoff(worker);
	Leave(worker);
}

void TaskScheduler::StepAside(SchedulerWorker &worker) {
	Arrive(worker);
	Unbind(worker);
	if (queue.HasQueuedTasks()) {
		Wake(1, nullptr);
	}
}

void TaskScheduler::Arrive(SchedulerWorker &worker) {
	if (worker.woken.load(std::memory_order_relaxed)) {
		worker.woken.store(false, std::memory_order_relaxed);
		waking.fetch_sub(1, std::memory_order_seq_cst);
	}
}

bool TaskScheduler::TakeTask(SchedulerWorker &worker) {
	if (worker.spare && RetireSpare(worker)) {
		return false;
	}
	if (worker.handoff) {
		if (!worker.account) {
			worker.account = std::move(worker.handoff);
			if (!std::exchange(worker.handoff_claimed, false)) {
				queue.Attach(*worker.account);
			}
		}
		ReleaseHandoff(worker);
	}
	if (worker.rotate) {
		Arrive(worker);
		if (!Rebind(worker)) {
			return false;
		}
	}
	while (true) {
		if (running.load(std::memory_order_relaxed) >= target.load(std::memory_order_relaxed)) {
			Arrive(worker);
			Unbind(worker);
			return false;
		}
		if (worker.account && queue.Dequeue(*worker.account, worker.task)) {
			running.fetch_add(1, std::memory_order_seq_cst);
			Arrive(worker);
			worker.holds_slot = true;
			worker.idle_phase = 0;
			if (queue.HasQueuedTasks() && waking.load(std::memory_order_seq_cst) == 0 &&
			    running.load(std::memory_order_seq_cst) < target.load(std::memory_order_seq_cst)) {
				Wake(1, worker.account.get());
			}
			return true;
		}
		Arrive(worker);
		if (!Rebind(worker)) {
			return false;
		}
	}
}

bool TaskScheduler::TakeStarted(SchedulerWorker &worker) {
	if (started_count.load(std::memory_order_relaxed) == 0) {
		return false;
	}
	const annotated_lock_guard<annotated_mutex> guard(started_lock);
	if (started_tasks.empty()) {
		return false;
	}
	worker.task = std::move(started_tasks.back());
	started_tasks.pop_back();
	started_count.fetch_sub(1, std::memory_order_relaxed);
	return true;
}

void TaskScheduler::RunStarted(SchedulerWorker &worker) {
	StepAside(worker);
	BeginWait(worker);
	EnterBlocking(worker);
	ExecuteHeldTask(worker, TaskExecutionMode::PROCESS_ALL);
	LeaveBlocking(worker);
	EndWait(worker);
	worker.task.reset();
	Unblock();
}

void TaskScheduler::RunTask(SchedulerWorker &worker) {
	worker.in_task = true;
	worker.must_yield = false;
	worker.blocked_ticks = 0;
	const bool blocking = worker.task->blocking;
	if (blocking) {
		ReleaseClaims(worker);
		queue.Detach(*worker.account);
		ReleaseSlot(worker);
		EnterBlocking(worker);
		ExecuteHeldTask(worker, TaskExecutionMode::PROCESS_PARTIAL);
		LeaveBlocking(worker);
		queue.Attach(*worker.account);
		worker.released_slot = false;
		Unblock();
	} else {
		worker.slice_start = TimePoint::Now();
		ExecuteHeldTask(worker, TaskExecutionMode::PROCESS_PARTIAL);
		worker.bound_used += MaxValue<int64_t>(TimePoint::Now() - worker.slice_start - worker.blocked_ticks, 0);
		if (worker.holds_slot) {
			running.fetch_sub(1, std::memory_order_seq_cst);
			worker.holds_slot = false;
		}
	}
	worker.in_task = false;
	if (!blocking && worker.bound_used >= MinSliceTicks()) {
		queue.Charge(*worker.account, TimePoint::ToNanos(worker.bound_used));
		worker.bound_used = 0;
	}
	if (!blocking && !worker.rotate) {
		worker.rotate = CheckLeave(worker, 0);
	}
	FinishTask(worker);
}

void TaskScheduler::FinishTask(SchedulerWorker &worker) {
	auto &task = worker.task;
	switch (worker.result) {
	case TaskExecutionResult::TASK_FINISHED:
	case TaskExecutionResult::TASK_ERROR:
		break;
	case TaskExecutionResult::TASK_BLOCKED:
		task->Deschedule();
		break;
	case TaskExecutionResult::TASK_NOT_FINISHED:
		// neither the queue nor the signal throws once the task is enqueued, so a retry never enqueues it twice
		ScheduleTask(*task->token, task, task->blocking ? TaskSchedulerType::ASYNC : TaskSchedulerType::REGULAR);
		break;
	}
	task.reset();
	worker.task_retries = 0;
}

bool TaskScheduler::CheckLeave(SchedulerWorker &worker, int64_t slice) {
	auto &account = *worker.account;
	const auto mine = account.bound.load(std::memory_order_relaxed);
	const auto used = account.vruntime.load(std::memory_order_relaxed) + TimePoint::ToNanos(worker.bound_used + slice);
	if (queue.HasArrivals() && (mine >= 2 || used > queue.Floor() + MIN_SLICE_NANOS) && queue.TakeArrival()) {
		worker.arrival_leave = true;
		return true;
	}
	const auto top = queue.Top();
	const auto top_bound = top & TaskSchedulerQueue::NO_TOP;
	if (top_bound == TaskSchedulerQueue::NO_TOP || queue.TopAccount() == &account) {
		return false;
	}
	if (top_bound + 1 < mine || (top_bound + 1 == mine && used > queue.TopKey() + MIN_SLICE_NANOS)) {
		return queue.Reserve(top);
	}
	return false;
}

void TaskScheduler::ReleaseSlot(SchedulerWorker &worker, bool wake) {
	worker.released_slot = std::exchange(worker.holds_slot, false);
	if (worker.released_slot) {
		running.fetch_sub(1, std::memory_order_seq_cst);
	}
	blocked.fetch_add(1, std::memory_order_seq_cst);
	if (wake && queue.HasQueuedTasks()) {
		Wake(1, worker.account.get());
	}
}

void TaskScheduler::ReacquireSlot(SchedulerWorker &worker) {
	if (std::exchange(worker.released_slot, false)) {
		worker.must_yield = running.fetch_add(1, std::memory_order_seq_cst) >= target.load(std::memory_order_relaxed);
		worker.holds_slot = true;
	}
	Unblock();
}

void TaskScheduler::Unblock() {
	const auto still_blocked = blocked.fetch_sub(1, std::memory_order_seq_cst) - 1;
	if (spares.load(std::memory_order_seq_cst) > still_blocked + target.load(std::memory_order_relaxed)) {
		RetireIdleSpare();
	}
}

bool TaskScheduler::Register(SchedulerWorker &worker) {
	for (idx_t word = 0; word < WORKER_WORDS; word++) {
		auto bits = registered[word].load(std::memory_order_relaxed);
		while (~bits) {
			const auto bit = static_cast<idx_t>(__builtin_ctzll(~bits));
			const auto mask = uint64_t(1) << bit;
			bits = registered[word].fetch_or(mask, std::memory_order_acq_rel);
			if (!(bits & mask)) {
				worker.index = word * 64 + bit;
				workers[worker.index].store(&worker, std::memory_order_release);
				if (worker.spare) {
					spare_bits[word].fetch_or(mask, std::memory_order_relaxed);
				}
				return true;
			}
		}
	}
	return false;
}

void TaskScheduler::Unregister(SchedulerWorker &worker) {
	if (worker.spare) {
		spare_bits[worker.index / 64].fetch_and(~(uint64_t(1) << (worker.index % 64)), std::memory_order_relaxed);
	}
	workers[worker.index].store(nullptr, std::memory_order_relaxed);
	registered[worker.index / 64].fetch_and(~(uint64_t(1) << (worker.index % 64)), std::memory_order_release);
	worker.index = DConstants::INVALID_INDEX;
}

bool TaskScheduler::ClearIdle(idx_t index) {
	const auto mask = uint64_t(1) << (index % 64);
	return idle_bits[index / 64].fetch_and(~mask, std::memory_order_seq_cst) & mask;
}

bool TaskScheduler::ClaimIdle(idx_t &index) {
	for (idx_t word = 0; word < WORKER_WORDS; word++) {
		auto bits = idle_bits[word].load(std::memory_order_seq_cst);
		while (bits) {
			const auto bit = static_cast<idx_t>(__builtin_ctzll(bits));
			const auto mask = uint64_t(1) << bit;
			const auto old = idle_bits[word].fetch_and(~mask, std::memory_order_seq_cst);
			if (old & mask) {
				index = word * 64 + bit;
				return true;
			}
			bits = old & ~mask;
		}
	}
	return false;
}

bool TaskScheduler::IsSurplus(const SchedulerWorker &worker) const {
	return worker.spare && spares.load(std::memory_order_seq_cst) >
	                           blocked.load(std::memory_order_seq_cst) + target.load(std::memory_order_seq_cst);
}

bool TaskScheduler::HasTaskToTake() const {
	return queue.HasQueuedTasks() &&
	       running.load(std::memory_order_seq_cst) + waking.load(std::memory_order_seq_cst) <
	           target.load(std::memory_order_seq_cst) &&
	       !queue.Selecting() && !lock_waiter.load(std::memory_order_seq_cst) && queue.HasListed();
}

bool TaskScheduler::Park(SchedulerWorker &worker) {
#ifndef DUCKDB_NO_THREADS
	if (worker.retired) {
		return false;
	}
	if (worker.flush_pending) {
		SDB_PARK_ONCE_ON_FAILURE("scheduler_parking_worker_pauses");
	}
	idle_count.fetch_add(1, std::memory_order_seq_cst);
	idle_bits[worker.index / 64].fetch_or(uint64_t(1) << (worker.index % 64), std::memory_order_seq_cst);
	const bool stays_awake = !worker.marker.load(std::memory_order_seq_cst) || IsSurplus(worker) || HasTaskToTake();
	if (!stays_awake && worker.flush_pending) {
		SDB_PARK_ONCE_ON_FAILURE("scheduler_idle_worker_pauses");
	}
	const bool timed_out = !stays_awake && !worker.semaphore.wait(IdleWaitMicros(worker));
	if (stays_awake || timed_out) {
		if (ClearIdle(worker.index)) {
			idle_count.fetch_sub(1, std::memory_order_relaxed);
			if (timed_out) {
				IdleTimeout(worker);
			}
			return true;
		}
		worker.semaphore.wait();
	}
	if (worker.retired) {
		return false;
	}
	SDB_PARK_ONCE_ON_FAILURE("scheduler_woken_worker_pauses");
	if (worker.handoff_claimed) {
		SDB_PARK_ONCE_ON_FAILURE("scheduler_handed_off_worker_pauses");
	}
	return true;
#else
	return false;
#endif
}

int64_t TaskScheduler::IdleWaitMicros(SchedulerWorker &worker) {
	static constexpr int64_t IDLE_WAIT = 1000000;
	SDB_IF_FAILURE("scheduler_idle_wait_never_ends") {
		return -1;
	}
	if (worker.idle_phase == 0) {
		return INITIAL_FLUSH_WAIT;
	}
	if (worker.idle_phase == 1) {
		auto decay_delay = BlockAllocator::Get(db).DecayDelay();
		if (decay_delay.IsValid()) {
			return MaxValue<int64_t>(UnsafeNumericCast<int64_t>(decay_delay.GetIndex()) * 1000000 - INITIAL_FLUSH_WAIT,
			                         INITIAL_FLUSH_WAIT);
		}
	}
	return IDLE_WAIT;
}

void TaskScheduler::IdleTimeout(SchedulerWorker &worker) {
	const auto &block_allocator = BlockAllocator::Get(db);
	if (!block_allocator.SupportsFlush() || worker.idle_phase >= 2) {
		worker.idle_phase = 2;
		return;
	}
	if (worker.idle_phase == 0) {
		if (worker.flush_pending) {
			block_allocator.ThreadFlush(
			    Settings::Get<AllocatorBackgroundThreadsSetting>(db),
			    StringUtil::ParseFormattedBytes(Settings::Get<AllocatorFlushThresholdSetting>(db)),
			    pool->NumberOfThreads());
			worker.flush_pending = false;
		}
		worker.idle_phase = block_allocator.DecayDelay().IsValid() ? 1 : 2;
		return;
	}
	// Another thread may have returned allocations during this worker's idle interval.
	// Keep the wait timed until those cached allocations have had a chance to decay.
	block_allocator.ThreadIdle();
	worker.idle_phase = block_allocator.HasPendingCacheDecay() ? 0 : 2;
}

bool TaskScheduler::ShouldYield() {
	auto worker = current_worker;
	if (!worker) {
		return driver_slice_start && TimePoint::Now() - driver_slice_start >= MinSliceTicks();
	}
	if (!worker->in_task) {
		return false;
	}
	if (!worker->marker.load(std::memory_order_relaxed)) {
		return true;
	}
	if (worker->blocking_depth > 0 || !worker->account) {
		return false;
	}
	if (worker->must_yield || worker->rotate) {
		return true;
	}
	auto &scheduler = worker->scheduler;
	const auto slice = TimePoint::Now() - worker->slice_start - worker->blocked_ticks;
	if (worker->scheduler.CheckLeave(*worker, slice)) {
		worker->rotate = true;
		return true;
	}
	if (slice >= MinSliceTicks()) {
		if (worker->account->queued_blocking.load(std::memory_order_relaxed) > 0 &&
		    scheduler.running.load(std::memory_order_relaxed) >= scheduler.target.load(std::memory_order_relaxed)) {
			return true;
		}
		worker->scheduler.ReleaseClaims(*worker);
	}
	return false;
}

void TaskScheduler::RunWorker(SchedulerWorker &worker) {
	// loop until the marker is set to false, and the task this thread holds is done
	while (worker.marker || worker.task) {
		if (worker.task) {
			// an exception interrupted the task this thread holds, finish it before taking another one
			FinishTask(worker);
		} else if (TakeStarted(worker)) {
			RunStarted(worker);
		} else if (TakeTask(worker)) {
			RunTask(worker);
		} else if (!Park(worker)) {
			break;
		}
	}
}

void TaskScheduler::Depart(SchedulerWorker &worker) {
	if (worker.spare && !worker.retired) {
		spares.fetch_sub(1, std::memory_order_seq_cst);
	}
	if (worker.index != DConstants::INVALID_INDEX) {
		StepAside(worker);
		Unregister(worker);
	}
	current_worker = nullptr;
}

void TaskScheduler::WorkerLoop(const atomic<bool> &marker, optional_ptr<TaskSchedulerPoolWorker> thread) {
#ifndef DUCKDB_NO_THREADS
	static constexpr int64_t RETRY_WAIT = 10000;    // wait time of 10ms (in mus) before retrying after an exception
	static constexpr idx_t MAX_TASK_RETRIES = 1000; // retries of the held task, about 10s, before rethrowing
	struct DepartGuard {
		~DepartGuard() {
			worker.scheduler.Depart(worker);
		}
		SchedulerWorker &worker;
	};

	SetThreadName(WORKER_THREAD_NAME);
	const auto &block_allocator = BlockAllocator::Get(db);
	// this thread allocates blocks and reads settings while the heap may be exhausted: its block cache and its
	// settings cache live here, so neither creates a thread_local whose destructor registration glibc cannot fail to
	// allocate without ending the process. Creating them allocates, so that happens in the retry loop below
	BlockAllocatorWorkerState block_state;
	WorkerSettingsCache settings_cache;
	bool ran_task = false;
	{
		SchedulerWorker worker(*this, marker, thread);
		const DepartGuard guard {worker};
		const bool is_registered = Register(worker);
		if (is_registered) {
			current_worker = &worker;
		}
		// An exception that leaves this thread ends the process. When the bookkeeping of the thread throws, for example
		// because it cannot allocate, the thread waits and continues where it was, with the task it holds, up to
		// MAX_TASK_RETRIES times
		while (is_registered) {
			try {
				if (!block_state.IsInitialized()) {
					block_state.Initialize(block_allocator);
				}
				if (!settings_cache.IsInitialized()) {
					settings_cache.Initialize();
				}
				RunWorker(worker);
				break;
			} catch (...) {
				if (worker.executing) {
					// the task could not report its own error, so it can neither be dropped nor run again
					throw;
				}
				if (worker.task && ++worker.task_retries > MAX_TASK_RETRIES) {
					// a step that keeps failing would hold this thread and whoever waits for the task forever
					throw;
				}
			}
			if (!marker && !worker.task) {
				break;
			}
			StepAside(worker);
			std::this_thread::sleep_for(std::chrono::microseconds(RETRY_WAIT));
		}
		while (TakeStarted(worker)) {
			RunStarted(worker);
		}
		ran_task = worker.ran_task;
	}
	if (!block_allocator.SupportsFlush()) {
		return;
	}
	if (ran_task) {
		// this thread will exit, flush all of its outstanding allocations
		try {
			block_allocator.ThreadFlush(Settings::Get<AllocatorBackgroundThreadsSetting>(db), 0,
			                            pool->NumberOfThreads());
		} catch (...) {
			// the flush at exit only gives memory back, so the thread exits without it
		}
	}
	try {
		block_allocator.ThreadExit();
	} catch (...) {
		// returning the memory of an exiting thread is best effort
	}
#else
	throw NotImplementedException("DuckDB was compiled without threads! Background thread loop is not allowed.");
#endif
}

#ifndef DUCKDB_NO_THREADS
static bool SetThreadAffinity(idx_t cpu_id) {
#if defined(__GLIBC__)
	if (cpu_id >= CPU_SETSIZE) {
		return false;
	}
	cpu_set_t cpuset;
	CPU_ZERO(&cpuset);
	CPU_SET(cpu_id, &cpuset);
	return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
#else
	return false;
#endif
}

static void ResetThreadAffinity() {
#if defined(__GLIBC__)
	cpu_set_t cpuset;
	CPU_ZERO(&cpuset);
	if (sched_getaffinity(getpid(), sizeof(cpu_set_t), &cpuset) == 0) {
		pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
	}
#endif
}
#endif

void TaskScheduler::SetWorkerCPU(optional_idx cpu) {
#ifndef DUCKDB_NO_THREADS
	const bool pinned = cpu.IsValid() && SetThreadAffinity(cpu.GetIndex());
	GetPinnedCPUId() = pinned ? cpu : optional_idx();
	if (!pinned) {
		ResetThreadAffinity();
	}
#endif
}

void TaskScheduler::ExecuteForever(atomic<bool> *marker, optional_idx cpu) {
#ifndef DUCKDB_NO_THREADS
	struct SlotGuard {
		explicit SlotGuard(atomic<idx_t> &slots_p) : slots(slots_p) {
			slots.fetch_add(1, std::memory_order_seq_cst);
		}
		~SlotGuard() {
			slots.fetch_sub(1, std::memory_order_seq_cst);
		}
		atomic<idx_t> &slots;
	};

	if (cpu.IsValid() && SetThreadAffinity(cpu.GetIndex())) {
		GetPinnedCPUId() = cpu;
	}
	const SlotGuard slot(target);
	WorkerLoop(*marker, nullptr);
#else
	throw NotImplementedException("DuckDB was compiled without threads! Background thread loop is not allowed.");
#endif
}

idx_t TaskScheduler::ExecuteTasks(atomic<bool> *marker, idx_t max_tasks) {
#ifndef DUCKDB_NO_THREADS
	struct LeaveGuard {
		~LeaveGuard() {
			if (scheduler.queue.Leave(account)) {
				scheduler.Wake(1, account);
			}
		}
		TaskScheduler &scheduler;
		SchedulerAccount &account;
	};

	idx_t completed_tasks = 0;
	// loop until the marker is set to false
	while (*marker && completed_tasks < max_tasks) {
		shared_ptr<Task> task;
		shared_ptr<SchedulerAccount> account;
		if (queue.HasListed()) {
			queue.lock.lock();
			account = DispatchLocked();
		}
		if (!account) {
			return completed_tasks;
		}
		TaskExecutionResult execute_result;
		{
			const LeaveGuard guard {*this, *account};
			if (!queue.Dequeue(*account, task)) {
				return completed_tasks;
			}
			execute_result = task->Execute(TaskExecutionMode::PROCESS_ALL);
		}

		switch (execute_result) {
		case TaskExecutionResult::TASK_FINISHED:
		case TaskExecutionResult::TASK_ERROR:
			task.reset();
			completed_tasks++;
			break;
		case TaskExecutionResult::TASK_NOT_FINISHED:
			throw InternalException("Task should not return TASK_NOT_FINISHED in PROCESS_ALL mode");
		case TaskExecutionResult::TASK_BLOCKED:
			task->Deschedule();
			task.reset();
			break;
		}
	}
	return completed_tasks;
#else
	throw NotImplementedException("DuckDB was compiled without threads! Background thread loop is not allowed.");
#endif
}

void TaskScheduler::ExecuteTasks(idx_t max_tasks) {
#ifndef DUCKDB_NO_THREADS
	atomic<bool> marker(true);
	try {
		ExecuteTasks(&marker, max_tasks);
	} catch (...) {
		return;
	}
#else
	throw NotImplementedException("DuckDB was compiled without threads! Background thread loop is not allowed.");
#endif
}

idx_t TaskScheduler::NumberOfThreads() {
	return pool->NumberOfThreads();
}

bool TaskScheduler::HasWorkers() const {
	return target.load(std::memory_order_relaxed) != 0;
}

idx_t TaskScheduler::QueryThreads(ClientContext &context) {
	return QueryThreads(context.GetContext());
}

idx_t TaskScheduler::QueryThreads(const Context &context) {
	const auto pool = context.GetTaskScheduler().NumberOfThreads();
	return MinValue<idx_t>(pool, NumericCast<idx_t>(Settings::Get<ThreadsSetting>(context)));
}

idx_t TaskScheduler::NumberOfAsyncThreads() {
	return async_threads.load(std::memory_order_relaxed);
}

idx_t TaskScheduler::QueryAsyncThreads(ClientContext &context) {
	return QueryAsyncThreads(context.GetContext());
}

idx_t TaskScheduler::QueryAsyncThreads(const Context &context) {
	const auto &config = DBConfig::GetConfig(context.GetDatabase());
	return config.GetAsyncThreads(Settings::Get<AsyncThreadsSetting>(context));
}

TaskSchedulerType TaskScheduler::QueryAsyncPool(ClientContext &context) {
	return QueryAsyncThreads(context) == 0 ? TaskSchedulerType::REGULAR : TaskSchedulerType::ASYNC;
}

idx_t TaskScheduler::GetNumberOfTasks() const {
	return queue.GetTasksInQueue();
}

idx_t TaskScheduler::GetTaskCountForProducer(ProducerToken &token) const {
	return queue.GetTaskCountForProducer(token);
}

void TaskScheduler::SetThreads(idx_t total_threads, idx_t external_threads) {
	if (total_threads == 0) {
		throw SyntaxException("Number of threads must be positive!");
	}
#ifndef DUCKDB_NO_THREADS
	if (total_threads < external_threads) {
		throw SyntaxException("Number of threads can't be smaller than number of external threads!");
	}
	if (total_threads > MAX_WORKERS) {
		throw InvalidInputException("Number of threads can't be larger than %d!", MAX_WORKERS);
	}
#else
	if (total_threads != external_threads) {
		throw NotImplementedException(
		    "DuckDB was compiled without threads! Setting total_threads != external_threads is not allowed.");
	}
#endif
	pool->SetThreads(total_threads - external_threads);
	relaunch_requested = true;
}

void TaskScheduler::SetAsyncThreads(idx_t n) {
#ifdef DUCKDB_NO_THREADS
	if (n != 0) {
		throw NotImplementedException(
		    "DuckDB was compiled without threads! Setting async threads != 0 is not allowed.");
	}
#endif
	async_threads.store(n, std::memory_order_relaxed);
}

void TaskScheduler::Signal(idx_t n) {
	if (n != 0) {
		WakeAll();
	}
}

void TaskScheduler::YieldThread() {
#ifndef DUCKDB_NO_THREADS
	std::this_thread::yield();
#endif
}

optional_idx &TaskScheduler::GetPinnedCPUId() {
#ifndef DUCKDB_NO_THREADS
	static thread_local optional_idx cpu_id;
#else
	static optional_idx cpu_id;
#endif
	return cpu_id;
}

idx_t TaskScheduler::GetEstimatedCPUId() {
	const auto &pinned_cpu_id = GetPinnedCPUId();
	if (pinned_cpu_id.IsValid()) {
		return pinned_cpu_id.GetIndex();
	}
#if defined(__EMSCRIPTEN__)
	// FIXME: Wasm + multithreads can likely be implemented as
	//   return return (idx_t)std::hash<std::thread::id>()(std::this_thread::get_id());
	return 0;
#else
	// this code comes from jemalloc
#if defined(_WIN32)
	return (idx_t)GetCurrentProcessorNumber();
#elif defined(_GNU_SOURCE)
	auto cpu = sched_getcpu();
	if (cpu < 0) {
#ifndef DUCKDB_NO_THREADS
		// fallback to thread id
		return (idx_t)std::hash<std::thread::id>()(std::this_thread::get_id());
#else

		return 0;
#endif
	}
	return (idx_t)cpu;
#elif defined(__aarch64__) && defined(__APPLE__)
	/* Other oses most likely use tpidr_el0 instead */
	uintptr_t c;
	asm volatile("mrs %x0, tpidrro_el0" : "=r"(c)::"memory");
	return (idx_t)(c & ((1 << 3) - 1));
#else
#ifndef DUCKDB_NO_THREADS
	// fallback to thread id
	return (idx_t)std::hash<std::thread::id>()(std::this_thread::get_id());
#else
	return 0;
#endif
#endif
#endif
}

void TaskScheduler::RelaunchThreads() {
	while (relaunch_requested) {
		unique_lock<mutex> t(thread_lock, std::try_to_lock);
		if (!t.owns_lock()) {
			return;
		}
		relaunch_requested = false;
		pool->RelaunchThreads(*this, false);
	}
}

} // namespace duckdb
