//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parallel/task_scheduler_pool.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class TaskScheduler;
class DatabaseInstance;
struct TaskSchedulerThread;

struct TaskSchedulerPoolWorker {
	TaskSchedulerPoolWorker(mutex &lock, bool spare);
	~TaskSchedulerPoolWorker();

	//! The worker takes no more tasks and gives up the one it runs. The caller holds the lock
	void Stop();
	//! Around a wait that may be long or need another session, so that nobody waits for the worker meanwhile
	void BeginWait();
	void EndWait();
	void Finish();

	mutex &lock;
	const bool spare;
	unique_ptr<TaskSchedulerThread> thread;
	atomic<bool> marker {true};
	atomic<bool> waits {false};
	//! Whether nobody has to wait for the stopped worker, because it waits for something else or has left
	bool settled = false;
	//! Whether the thread is about to exit, so that it can be joined
	bool done = false;
};

class TaskSchedulerPool {
public:
	explicit TaskSchedulerPool(DatabaseInstance &db);
	~TaskSchedulerPool();

public:
	void SetThreads(idx_t n);
	idx_t NumberOfThreads();
	void RelaunchThreads(TaskScheduler &scheduler, bool destroy);
	bool SpawnSpare(TaskScheduler &scheduler);

private:
	unique_ptr<TaskSchedulerPoolWorker> StartWorker(TaskScheduler &scheduler, optional_idx cpu, bool spare);
	void StopThreads(TaskScheduler &scheduler);

	DatabaseInstance &db;
	//! The active background threads of the task scheduler
	vector<unique_ptr<TaskSchedulerPoolWorker>> threads;
	//! Requested thread count (set by the 'threads' setting)
	atomic<idx_t> requested_thread_count;
	//! The amount of threads currently running
	atomic<idx_t> current_thread_count;
	mutex lock;
	bool spares_stopped = false;
	vector<unique_ptr<TaskSchedulerPoolWorker>> spares;
	//! Workers that a relaunch stopped and that have not left yet
	vector<unique_ptr<TaskSchedulerPoolWorker>> replaced;
};

}; // namespace duckdb
