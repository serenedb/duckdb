#include "duckdb/parallel/task_scheduler_pool.hpp"

#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/algorithm.hpp"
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

struct TaskSchedulerSpare {
	unique_ptr<TaskSchedulerThread> thread;
	atomic<bool> marker {true};
	atomic<bool> done {false};
};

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
#endif

void TaskSchedulerPool::ReapSpares() {
#ifndef DUCKDB_NO_THREADS
	auto reaped = std::remove_if(spares.begin(), spares.end(), [](const unique_ptr<TaskSchedulerSpare> &spare) {
		if (!spare->done.load()) {
			return false;
		}
		spare->thread->Join();
		return true;
	});
	spares.erase(reaped, spares.end());
#endif
}

void TaskSchedulerPool::StopSpares(TaskScheduler &scheduler) {
#ifndef DUCKDB_NO_THREADS
	vector<unique_ptr<TaskSchedulerSpare>> stopped;
	{
		lock_guard<mutex> guard(spare_lock);
		spares_stopped = true;
		for (auto &spare : spares) {
			spare->marker = false;
		}
		stopped = std::move(spares);
		spares.clear();
	}
	scheduler.WakeAll();
	for (auto &spare : stopped) {
		spare->thread->Join();
	}
#endif
}

bool TaskSchedulerPool::SpawnSpare(TaskScheduler &scheduler) {
#ifndef DUCKDB_NO_THREADS
	lock_guard<mutex> guard(spare_lock);
	if (spares_stopped) {
		return false;
	}
	ReapSpares();
	const auto spare_count = spares.size();
	try {
		spares.push_back(make_uniq<TaskSchedulerSpare>());
		auto &spare = *spares.back();
		spare.thread = make_uniq<TaskSchedulerThread>([&scheduler, &spare] {
			TaskScheduler::SetWorkerCPU(optional_idx());
			scheduler.WorkerLoop(&spare.marker, true);
			spare.done = true;
		});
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
	auto &config = DBConfig::GetConfig(db);
	auto new_thread_count = destroy ? 0 : requested_thread_count.load();

	idx_t external_threads = 0;
	ThreadPinMode pin_thread_mode = ThreadPinMode::AUTO;
	if (!destroy) {
		// If we are destroying, i.e., calling ~TaskScheduler, we don't want to read the settings
		external_threads = Settings::Get<ExternalThreadsSetting>(config);
		pin_thread_mode = Settings::Get<PinThreadsSetting>(db);
	}

	if (destroy) {
		StopSpares(scheduler);
	} else if (spares_stopped.load(std::memory_order_relaxed)) {
		lock_guard<mutex> guard(spare_lock);
		spares_stopped = false;
	}

	if (threads.size() == new_thread_count) {
		current_thread_count = threads.size() + external_threads;
		scheduler.SetTargetThreads(threads.size());
		return;
	}
	// allocate what the new workers need before stopping the running ones: if this fails, the old pool and its thread
	// count stay as they were
	vector<int> available_cpus;
	if (new_thread_count > 0) {
		available_cpus = GetAvailableCPUsForPinning(pin_thread_mode, new_thread_count, external_threads);
		threads.reserve(new_thread_count);
		markers.reserve(new_thread_count);
	}

	// Stop every worker except the calling thread, detecting it in the same pass. A SET threads runs on the session's
	// own pool worker, which cannot join itself, so it is kept alive and reconciled by the spawn step below. We stop
	// even when increasing so the survivors follow the current affinity mask.
	idx_t self = threads.size();
	idx_t stopped = 0;
	for (idx_t i = 0; i < threads.size(); i++) {
		if (self == threads.size() && threads[i]->IsCurrentThread()) {
			self = i;
			continue;
		}
		*markers[i] = false;
		stopped++;
	}
	scheduler.SetTargetThreads(self < threads.size() ? 1 : 0);
	if (stopped > 0) {
		scheduler.WakeAll();
	}
	// now join the stopped threads to ensure they are fully stopped before erasing them
	for (idx_t i = 0; i < threads.size(); i++) {
		if (i != self) {
			threads[i]->Join();
		}
	}
	// erase the threads/markers, keeping the calling worker (if any) as thread 0
	if (self < threads.size()) {
		auto kept_thread = std::move(threads[self]);
		auto kept_marker = std::move(markers[self]);
		threads.clear();
		markers.clear();
		// re-pin the survivor to index 0 so the pinned set stays contiguous with the new threads, which pin to
		// 1..N-1 below
		TaskScheduler::SetWorkerCPU(GetWorkerCPU(available_cpus, 0));
		threads.push_back(std::move(kept_thread));
		markers.push_back(std::move(kept_marker));
	} else {
		threads.clear();
		markers.clear();
	}

	// launch the new threads and run tasks on them
	// destroying a running thread ends the process: the pool owns a thread as soon as it starts, so everything
	// that can fail to allocate happens before the thread is created
	while (threads.size() < new_thread_count) {
		try {
			// launch a thread and assign it a cancellation marker
			auto marker = unique_ptr<atomic<bool>>(new atomic<bool>(true));
			const auto cpu = GetWorkerCPU(available_cpus, threads.size());
			auto thread_wrapper = make_uniq<TaskSchedulerThread>([&scheduler, cpu, marker_ptr = marker.get()] {
				TaskScheduler::SetWorkerCPU(cpu);
				scheduler.WorkerLoop(marker_ptr, false);
			});
			threads.push_back(std::move(thread_wrapper));
			markers.push_back(std::move(marker));
		} catch (std::exception &ex) {
			// thread constructor failed - this can happen when the system has too many threads allocated, or when
			// the marker cannot be allocated - in this case we cannot launch more threads - stop launching them
			break;
		}
	}
	current_thread_count = threads.size() + external_threads;
	scheduler.SetTargetThreads(threads.size());
	// On destroy the scheduler flushes fallback allocations after joining all pools.
	if (!destroy) {
		BlockAllocator::Get(db).FlushAll();
	}
#endif
}

}; // namespace duckdb
