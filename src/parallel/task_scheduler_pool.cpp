#include "duckdb/parallel/task_scheduler_pool.hpp"

#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/fault_points.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/storage/block_allocator.hpp"

#ifndef DUCKDB_NO_THREADS
#include <functional>
#include <stdexcept>
#include <type_traits>
#endif

#if defined(_WIN32)
#include <windows.h>
#elif defined(__GNUC__)
#include <sched.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread.h>
#endif
#endif

namespace duckdb {

#ifndef DUCKDB_NO_THREADS
// Threshold for AUTO thread pinning.
static constexpr idx_t THREAD_PIN_THRESHOLD = 64;
#endif

#ifdef DUCKDB_NO_THREADS

struct TaskSchedulerThread {};

#elif defined(__APPLE__)

// macOS pthreads default to a 512KB stack and ignore RLIMIT_STACK, whereas glibc
// sizes them from it (~8MB). duckdb's recursive optimizer overflows 512KB, and
// std::thread has no stack-size knob, so run workers on pthreads with an 8MB stack.
struct TaskSchedulerThread {
	explicit TaskSchedulerThread(std::function<void()> entry) {
		// Box the entry on the heap so it can pass through pthread's void* arg;
		// the running thread adopts and frees it in Trampoline.
		auto boxed_entry = make_uniq<std::function<void()>>(std::move(entry));
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
		const int rc = pthread_create(&handle, &attr, &Trampoline, boxed_entry.get());
		pthread_attr_destroy(&attr);
		if (rc != 0) {
			throw std::runtime_error("could not create task scheduler thread");
		}
		boxed_entry.release(); // ownership passes to the running thread
	}
	void Join() {
		pthread_join(handle, nullptr);
	}
	bool IsCurrentThread() const {
		return pthread_equal(handle, pthread_self()) != 0;
	}

	static void *Trampoline(void *arg) {
		unique_ptr<std::function<void()>> fn(static_cast<std::function<void()> *>(arg));
		(*fn)();
		return nullptr;
	}
	pthread_t handle;
};

#else

struct TaskSchedulerThread {
	explicit TaskSchedulerThread(std::function<void()> entry) : internal_thread(std::move(entry)) {
	}
	void Join() {
		internal_thread.join();
	}
	bool IsCurrentThread() const {
		return internal_thread.get_id() == std::this_thread::get_id();
	}

	thread internal_thread;
};

#endif

TaskSchedulerPoolWorker::TaskSchedulerPoolWorker(mutex &lock_p, bool spare_p) : lock(lock_p), spare(spare_p) {
}

TaskSchedulerPoolWorker::~TaskSchedulerPoolWorker() {
}

void TaskSchedulerPoolWorker::Stop() {
	marker.store(false, std::memory_order_seq_cst);
	settled = settled || waits.load(std::memory_order_seq_cst);
}

void TaskSchedulerPoolWorker::BeginWait() {
	waits.store(true, std::memory_order_seq_cst);
	if (!marker.load(std::memory_order_seq_cst)) {
		const lock_guard<mutex> guard(lock);
		settled = true;
	}
}

void TaskSchedulerPoolWorker::EndWait() {
	waits.store(false, std::memory_order_seq_cst);
}

void TaskSchedulerPoolWorker::Finish() {
	const lock_guard<mutex> guard(lock);
	settled = true;
	done = true;
}

TaskSchedulerPool::TaskSchedulerPool(DatabaseInstance &db_p)
    : db(db_p), requested_thread_count(0), current_thread_count(1) {
}

TaskSchedulerPool::~TaskSchedulerPool() {
}

void TaskSchedulerPool::SetThreads(idx_t n) {
	requested_thread_count = n;
}

idx_t TaskSchedulerPool::NumberOfThreads() {
	return current_thread_count.load();
}

#ifndef DUCKDB_NO_THREADS
static vector<int> GetProcessCPUMask() {
#if defined(__GLIBC__)
	cpu_set_t cpuset;
	CPU_ZERO(&cpuset);
	if (sched_getaffinity(getpid(), sizeof(cpu_set_t), &cpuset) != 0) {
		return {};
	}
	vector<int> available_cpus;
	for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
		if (CPU_ISSET(cpu, &cpuset)) {
			available_cpus.push_back(cpu);
		}
	}
	return available_cpus;
#else
	return {};
#endif
}

// Returns the available CPU ids when the pool should pin its threads, or an empty vector to skip pinning.
// Thread count means the number of threads that the pool should contain.
static vector<int> GetAvailableCPUsForPinning(ThreadPinMode pin_thread_mode, idx_t thread_count,
                                              idx_t external_threads) {
	if (pin_thread_mode == ThreadPinMode::OFF) {
		return {};
	}

	// Only pin when there're enough cores available.
	auto available_cpus = GetProcessCPUMask();
	if (available_cpus.size() < thread_count) {
		return {};
	}

	// If mode is ON, we need to pin the threads.
	if (pin_thread_mode == ThreadPinMode::ON) {
		return available_cpus;
	}

	// Under AUTO mode, only pin when thread count from user setting exceeds the threshold.
	if (thread_count + external_threads >= THREAD_PIN_THRESHOLD) {
		return available_cpus;
	}

	return {};
}

static optional_idx GetWorkerCPU(const vector<int> &available_cpus, idx_t worker) {
	return worker < available_cpus.size() ? optional_idx(NumericCast<idx_t>(available_cpus[worker])) : optional_idx();
}

static void JoinIf(vector<unique_ptr<TaskSchedulerPoolWorker>> &workers,
                   bool (*condition)(const TaskSchedulerPoolWorker &)) {
	auto joined =
	    std::remove_if(workers.begin(), workers.end(), [&](const unique_ptr<TaskSchedulerPoolWorker> &worker) {
		    if (!condition(*worker)) {
			    return false;
		    }
		    worker->thread->Join();
		    return true;
	    });
	workers.erase(joined, workers.end());
}

static bool IsDone(const TaskSchedulerPoolWorker &worker) {
	return worker.done;
}

static bool IsOtherThread(const TaskSchedulerPoolWorker &worker) {
	return !worker.thread->IsCurrentThread();
}

static void MoveOtherThreads(vector<unique_ptr<TaskSchedulerPoolWorker>> &from,
                             vector<unique_ptr<TaskSchedulerPoolWorker>> &to) {
	const auto others = std::partition(from.begin(), from.end(), [](const unique_ptr<TaskSchedulerPoolWorker> &worker) {
		return !IsOtherThread(*worker);
	});
	for (auto worker = others; worker != from.end(); ++worker) {
		to.push_back(std::move(*worker));
	}
	from.erase(others, from.end());
}

unique_ptr<TaskSchedulerPoolWorker> TaskSchedulerPool::StartWorker(TaskScheduler &scheduler, optional_idx cpu,
                                                                   bool spare) {
	auto worker = make_uniq<TaskSchedulerPoolWorker>(lock, spare);
	// destroying a running thread ends the process, so everything that can fail to allocate happens before it starts
	worker->thread = make_uniq<TaskSchedulerThread>([&scheduler, &self = *worker, cpu] {
		TaskScheduler::SetWorkerCPU(cpu);
		scheduler.WorkerLoop(self.marker, self);
		self.Finish();
	});
	return worker;
}

void TaskSchedulerPool::StopThreads(TaskScheduler &scheduler) {
	{
		const lock_guard<mutex> guard(lock);
		spares_stopped = true;
		for (auto &spare : spares) {
			spare->Stop();
		}
	}
	scheduler.WakeAll();
	JoinIf(spares, IsOtherThread);
	JoinIf(replaced, IsOtherThread);

	idx_t kept = 0;
	{
		const lock_guard<mutex> guard(lock);
		for (auto &worker : threads) {
			if (IsOtherThread(*worker)) {
				worker->Stop();
			} else {
				kept++;
			}
		}
	}
	scheduler.SetTargetThreads(kept);
	scheduler.WakeAll();
	JoinIf(threads, IsOtherThread);
	current_thread_count = threads.size();
}
#endif

bool TaskSchedulerPool::SpawnSpare(TaskScheduler &scheduler) {
#ifndef DUCKDB_NO_THREADS
	const lock_guard<mutex> guard(lock);
	if (spares_stopped) {
		return false;
	}
	JoinIf(spares, IsDone);
	JoinIf(replaced, IsDone);
	const auto spare_count = spares.size();
	try {
		spares.emplace_back();
		spares.back() = StartWorker(scheduler, optional_idx(), true);
	} catch (...) {
		spares.resize(spare_count);
		return false;
	}
	return true;
#else
	return false;
#endif
}

void TaskSchedulerPool::RelaunchThreads(TaskScheduler &scheduler, bool destroy) {
#ifndef DUCKDB_NO_THREADS
	if (destroy) {
		// We are in ~TaskScheduler, which cannot read the settings and flushes the allocations itself
		StopThreads(scheduler);
		return;
	}
	const auto new_thread_count = requested_thread_count.load();
	const idx_t external_threads = Settings::Get<ExternalThreadsSetting>(DBConfig::GetConfig(db));
	const ThreadPinMode pin_thread_mode = Settings::Get<PinThreadsSetting>(db);
	{
		const lock_guard<mutex> guard(lock);
		spares_stopped = false;
	}
	if (threads.size() == new_thread_count) {
		current_thread_count = threads.size() + external_threads;
		scheduler.SetTargetThreads(threads.size());
		return;
	}
	// allocate what the new workers need before touching the running ones: if this fails, the old pool and its thread
	// count stay as they were
	vector<int> available_cpus;
	if (new_thread_count > 0) {
		available_cpus = GetAvailableCPUsForPinning(pin_thread_mode, new_thread_count, external_threads);
		threads.reserve(new_thread_count);
	}
	{
		const lock_guard<mutex> guard(lock);
		replaced.reserve(replaced.size() + threads.size() + spares.size());
		// Every worker is replaced, also when there will be more of them, so that all follow the current affinity mask.
		// The exception is the calling thread: a SET GLOBAL threads runs on a worker of its session, which cannot wait
		// for itself to leave
		MoveOtherThreads(threads, replaced);
		MoveOtherThreads(spares, replaced);
	}
	if (!threads.empty()) {
		// the pinned set stays contiguous: the new workers pin to the CPUs after this one
		TaskScheduler::SetWorkerCPU(GetWorkerCPU(available_cpus, 0));
	}
	const auto start_workers = [&]() {
		while (threads.size() < new_thread_count) {
			try {
				threads.push_back(StartWorker(scheduler, GetWorkerCPU(available_cpus, threads.size()), false));
			} catch (std::exception &) {
				// the thread constructor fails when the system has too many threads allocated, or when there is no
				// memory for the thread: in this case we cannot launch more threads - stop launching them
				break;
			}
		}
		current_thread_count = threads.size() + external_threads;
		scheduler.SetTargetThreads(threads.size());
	};
	// The new workers take over before the old ones stop: other sessions keep running meanwhile
	start_workers();
	{
		const lock_guard<mutex> guard(lock);
		for (auto &worker : replaced) {
			worker->Stop();
		}
	}
	scheduler.WakeAll();
	SDB_PARK_ONCE_ON_FAILURE("scheduler_relaunch_pauses_after_stop");
	{
		const TaskScheduler::BlockingScope blocking;
		const lock_guard<mutex> guard(lock);
		const auto settled = [&]() {
			return std::all_of(replaced.begin(), replaced.end(),
			                   [](const unique_ptr<TaskSchedulerPoolWorker> &worker) { return worker->settled; });
		};
		lock.Await(absl::Condition(&settled));
		JoinIf(replaced, IsDone);
	}
	if (threads.size() < new_thread_count) {
		// the workers that left may have made room for the ones that could not start
		start_workers();
	}
	BlockAllocator::Get(db).FlushAll();
#endif
}

}; // namespace duckdb
