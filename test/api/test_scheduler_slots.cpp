#include "catch.hpp"
#include "bound_file_system.hpp"
#include "test_helpers.hpp"
#include "../common/caching_test_utils.hpp"

#include "duckdb/common/fault_points.hpp"
#include "duckdb/common/multi_file/multi_file_function.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/interrupt.hpp"
#include "duckdb/parallel/scan_read_ahead.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parallel/task_scheduler_queue.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <absl/cleanup/cleanup.h>
#include <chrono>
#include <functional>
#include <thread>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace duckdb;

#ifndef DUCKDB_NO_THREADS

namespace {

bool WaitUntil(const std::function<bool()> &condition) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!condition()) {
		if (std::chrono::steady_clock::now() > deadline) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return true;
}

bool WaitUntil(const atomic<bool> &flag) {
	return WaitUntil([&]() { return flag.load(); });
}

void HoldUntil(const atomic<bool> &flag) {
	while (!flag) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

unique_ptr<DuckDB> OpenPool(idx_t workers, bool cache_local_files = false) {
	DBConfig config;
	Settings::Set<ThreadsSetting>(config, SetScope::GLOBAL, Value::BIGINT(NumericCast<int64_t>(workers)));
	Settings::Set<ExternalThreadsSetting>(config, SetScope::GLOBAL, Value::UBIGINT(0));
	Settings::Set<CacheLocalFilesSetting>(config, SetScope::GLOBAL, Value::BOOLEAN(cache_local_files));
	return make_uniq<DuckDB>(nullptr, &config);
}

void Relaunch(TaskScheduler &scheduler, idx_t threads) {
	scheduler.SetThreads(threads, 0);
	scheduler.RelaunchThreads();
}

void Run(Connection &con, const string &query) {
	auto result = con.Query(query);
	if (result->HasError()) {
		result->ThrowError();
	}
}

struct TestSession : public TaskExecutor {
	explicit TestSession(TaskScheduler &scheduler)
	    : TaskExecutor(scheduler, scheduler.CreateAccount(SchedulerClass::FOREGROUND)) {
	}
};

class StepTask : public BaseExecutorTask {
public:
	StepTask(TaskExecutor &executor, std::function<bool()> finish_step_p)
	    : BaseExecutorTask(executor), finish_step(std::move(finish_step_p)) {
	}

	TaskExecutionResult ExecuteTaskStep() override {
		return finish_step() ? TaskExecutionResult::TASK_FINISHED : TaskExecutionResult::TASK_NOT_FINISHED;
	}

private:
	std::function<bool()> finish_step;
};

class DroppedTask : public Task {
public:
	explicit DroppedTask(std::function<void()> on_drop_p) : on_drop(std::move(on_drop_p)) {
	}
	~DroppedTask() override {
		on_drop();
	}

	TaskExecutionResult Execute(TaskExecutionMode) override {
		return TaskExecutionResult::TASK_FINISHED;
	}

private:
	std::function<void()> on_drop;
};

struct EndlessWork {
	void Schedule(TaskExecutor &executor) {
		executor.ScheduleTask(make_uniq<StepTask>(executor, [this]() {
			++steps;
			return stop.load();
		}));
	}

	bool IsRunning() const {
		const auto before = steps.load();
		return WaitUntil([&]() { return steps > before; });
	}

	atomic<idx_t> steps {0};
	atomic<bool> stop {false};
};

bool StartTask(TaskExecutor &executor, std::function<void()> function) {
	unique_ptr<BaseExecutorTask> task = make_uniq<StepTask>(executor, [function]() {
		function();
		return true;
	});
	return executor.StartTask(task);
}

bool RunsWhileWaiting(TaskScheduler &scheduler, const std::function<void()> &wait, const std::function<void()> &wake) {
	atomic<bool> waiting {false};
	atomic<bool> woke {false};
	TestSession waiter(scheduler);
	TestSession waker(scheduler);
	waiter.ScheduleTask(
	    [&]() {
		    waiting = true;
		    wait();
	    },
	    "WaitingTask");
	const bool started = WaitUntil(waiting);
	waker.ScheduleTask(
	    [&]() {
		    wake();
		    woke = true;
	    },
	    "WakingTask");
	const bool woke_in_time = WaitUntil(woke);
	waker.WorkOnTasks();
	waiter.WorkOnTasks();
	return started && woke_in_time;
}

struct QueuedSession {
	explicit QueuedSession(TaskScheduler &scheduler)
	    : account(make_shared_ptr<SchedulerAccount>(queue, SchedulerClass::FOREGROUND)), producer(scheduler, account) {
	}

	void Enqueue() {
		shared_ptr<Task> task = make_shared_ptr<DroppedTask>([]() {});
		if (queue.Enqueue(producer, &task, 1, false)) {
			queue.Publish(*account);
		}
	}

	shared_ptr<SchedulerAccount> Select() {
		const annotated_lock_guard<annotated_mutex> guard(queue.lock);
		return queue.Select();
	}

	TaskSchedulerQueue queue;
	shared_ptr<SchedulerAccount> account;
	ProducerToken producer;
};

} // namespace

TEST_CASE("Other sessions keep running while the number of threads changes", "[scheduler]") {
	const idx_t threads = GENERATE(1, 4);
	const bool background = GENERATE(false, true);
	EndlessWork work;
	atomic<bool> relaunched {false};
	auto db = OpenPool(2);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TaskExecutor other(scheduler,
	                   scheduler.CreateAccount(background ? SchedulerClass::BACKGROUND : SchedulerClass::FOREGROUND));
	TestSession session(scheduler);
	const absl::Cleanup finish = [&]() {
		work.stop = true;
	};

	work.Schedule(other);
	REQUIRE(work.IsRunning());
	session.ScheduleTask(
	    [&]() {
		    Relaunch(scheduler, threads);
		    relaunched = true;
	    },
	    "RelaunchingTask");
	REQUIRE(WaitUntil(relaunched));
	CHECK(scheduler.NumberOfThreads() == threads);
	CHECK(work.IsRunning());
}

TEST_CASE("Queued tasks run while a change of the number of threads waits for the old workers", "[scheduler]") {
	atomic<bool> waiting {false};
	atomic<bool> ran {false};
	atomic<bool> ran_in_time {false};
	auto db = OpenPool(2);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession waiter(scheduler);
	TestSession queued(scheduler);
	TestSession session(scheduler);

	waiter.ScheduleTask(
	    [&]() {
		    waiting = true;
		    ran_in_time = WaitUntil(ran);
	    },
	    "WaitingTask");
	REQUIRE(WaitUntil(waiting));
	session.ScheduleTask(
	    [&]() {
		    queued.ScheduleTask([&]() { ran = true; }, "QueuedTask");
		    Relaunch(scheduler, 3);
	    },
	    "RelaunchingTask");
	waiter.WorkOnTasks();
	session.WorkOnTasks();
	CHECK(ran_in_time.load());
}

TEST_CASE("A change of the number of threads waits for no worker that waits itself", "[scheduler]") {
	const bool started = GENERATE(false, true);
	atomic<bool> waiting {false};
	atomic<bool> relaunched {false};
	atomic<bool> relaunched_in_time {false};
	auto db = OpenPool(2);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession waiter(scheduler);
	TestSession session(scheduler);

	const auto wait = [&]() {
		waiting = true;
		relaunched_in_time = WaitUntil(relaunched);
	};
	if (started) {
		REQUIRE(StartTask(waiter, wait));
	} else {
		waiter.ScheduleTask(
		    [&]() {
			    const TaskScheduler::BlockingScope blocking;
			    wait();
		    },
		    "WaitingTask");
	}
	REQUIRE(WaitUntil(waiting));
	session.ScheduleTask(
	    [&]() {
		    Relaunch(scheduler, 1);
		    relaunched = true;
	    },
	    "RelaunchingTask");
	waiter.WorkOnTasks();
	session.WorkOnTasks();
	CHECK(relaunched_in_time.load());
}

TEST_CASE("A session whose last worker starts to wait asks for another one", "[scheduler]") {
	DuckDB db(nullptr);
	QueuedSession session(TaskScheduler::GetScheduler(*db.instance));

	session.queue.Attach(*session.account);
	session.Enqueue();
	REQUIRE_FALSE(session.queue.HasArrivals());
	session.queue.Detach(*session.account);
	CHECK(session.queue.HasArrivals());
}

TEST_CASE("A session that gave way because every CPU slot was taken runs again", "[scheduler]") {
	EndlessWork work;
	atomic<bool> waiting {false};
	atomic<bool> again {false};
	auto db = OpenPool(1);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession session(scheduler);
	TestSession other(scheduler);
	const absl::Cleanup finish = [&]() {
		work.stop = true;
	};

	session.ScheduleTask(make_uniq<StepTask>(session, [&]() {
		if (waiting) {
			again = true;
			return true;
		}
		waiting = true;
		const TaskScheduler::BlockingScope blocking;
		WaitUntil([&]() { return work.steps > 0; });
		return false;
	}));
	REQUIRE(WaitUntil(waiting));
	work.Schedule(other);
	CHECK(WaitUntil(again));
}

TEST_CASE("A worker that was asked to leave and then waits hides no other session", "[scheduler]") {
	EndlessWork work;
	atomic<bool> polling {false};
	atomic<bool> asked_to_leave {false};
	atomic<bool> ran {false};
	atomic<bool> ran_in_time {false};
	auto db = OpenPool(1);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession session(scheduler);
	TestSession other(scheduler);
	TestSession last(scheduler);
	const absl::Cleanup finish = [&]() {
		work.stop = true;
	};

	session.ScheduleTask(
	    [&]() {
		    polling = true;
		    asked_to_leave = WaitUntil([]() { return TaskScheduler::ShouldYield(); });
		    const TaskScheduler::BlockingScope blocking;
		    ran_in_time = WaitUntil(ran);
	    },
	    "PollingTask");
	REQUIRE(WaitUntil(polling));
	work.Schedule(other);
	REQUIRE(work.IsRunning());
	last.ScheduleTask([&]() { ran = true; }, "LastTask");
	session.WorkOnTasks();
	CHECK(asked_to_leave.load());
	CHECK(ran_in_time.load());
}

TEST_CASE("A worker that waits outside of a task is replaced too", "[scheduler]") {
	atomic<bool> waiting {false};
	atomic<bool> ran {false};
	atomic<bool> ran_in_time {false};
	atomic<bool> done {false};
	auto db = OpenPool(1);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	const auto producer = scheduler.CreateProducer(scheduler.CreateAccount(SchedulerClass::FOREGROUND));
	TestSession session(scheduler);

	scheduler.ScheduleTask(*producer, make_shared_ptr<DroppedTask>([&]() {
		waiting = true;
		{
			const TaskScheduler::BlockingScope blocking;
			ran_in_time = WaitUntil(ran);
		}
		done = true;
	}));
	REQUIRE(WaitUntil(waiting));
	session.ScheduleTask([&]() { ran = true; }, "OtherTask");
	HoldUntil(done);
	CHECK(ran_in_time.load());
}

TEST_CASE("A sleep gives its CPU slot to other sessions", "[scheduler]") {
	const bool in_milliseconds = GENERATE(false, true);
	atomic<bool> done {false};
	auto db = OpenPool(1);
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance),
	    [&]() {
		    while (!done) {
			    if (in_milliseconds) {
				    ThreadUtil::SleepMs(10);
			    } else {
				    ThreadUtil::SleepMicroSeconds(10000);
			    }
		    }
	    },
	    [&]() { done = true; }));
}

TEST_CASE("An ATTACH that waits for a detached file gives its CPU slot to the session that uses the file",
          "[scheduler]") {
	const auto path = TestCreatePath("scheduler_slots_detached.db");
	DeleteDatabase(path);
	auto db = OpenPool(1);
	Connection con(*db);
	Connection reader(*db);
	Run(con, "ATTACH '" + path + "' AS f");
	Run(con, "CREATE TABLE f.t AS SELECT 42 AS i");
	Run(reader, "BEGIN");
	Run(reader, "SELECT * FROM f.t");
	Run(con, "DETACH f");
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance), [&]() { Run(con, "ATTACH '" + path + "' AS g"); },
	    [&]() { Run(reader, "COMMIT"); }));
}

TEST_CASE("A FORCE CHECKPOINT gives its CPU slot to the sessions it waits for", "[scheduler]") {
	const auto path = TestCreatePath("scheduler_slots_checkpoint.db");
	DeleteDatabase(path);
	auto db = OpenPool(1);
	Connection con(*db);
	Connection writer(*db);
	Run(con, "ATTACH '" + path + "' AS f");
	Run(con, "CREATE TABLE f.t AS SELECT 42 AS i");
	Run(writer, "BEGIN");
	Run(writer, "INSERT INTO f.t VALUES (43)");
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance), [&]() { Run(con, "FORCE CHECKPOINT f"); },
	    [&]() { Run(writer, "COMMIT"); }));
}

TEST_CASE("A transaction that begins during a FORCE CHECKPOINT gives its CPU slot to other sessions", "[scheduler]") {
	const auto path = TestCreatePath("scheduler_slots_checkpoint_begin.db");
	DeleteDatabase(path);
	auto db = OpenPool(1);
	Connection con(*db);
	Connection writer(*db);
	Connection reader(*db);
	Run(con, "ATTACH '" + path + "' AS f");
	Run(con, "CREATE TABLE f.t AS SELECT 42 AS i");
	Run(writer, "BEGIN");
	Run(writer, "INSERT INTO f.t VALUES (43)");
	std::thread checkpoint([&]() { con.Query("FORCE CHECKPOINT f"); });
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance), [&]() { Run(reader, "SELECT * FROM f.t"); },
	    [&]() { Run(writer, "COMMIT"); }));
	checkpoint.join();
}

TEST_CASE("Waiting until an external resource is ready gives the CPU slot to other sessions", "[scheduler]") {
	auto db = OpenPool(1);
	Connection con(*db);
	Connection provider(*db);
	Run(con, "CREATE TABLE resource_state AS SELECT 'pending' AS state");
	Run(con, "CREATE MACRO waiting_create(p) AS TABLE SELECT MAP {'id': 'r1'} AS handle");
	Run(con, "CREATE MACRO waiting_status(h) AS TABLE SELECT state, "
	         "MAP {'uri': 'u', 'attached_db_type': 'quack'} AS result FROM resource_state");
	Run(con, "CALL register_external_resource_type('waiting@local', kind := 'catalog', "
	         "create_function := 'waiting_create', status_function := 'waiting_status')");
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance),
	    [&]() {
		    Run(con, "SELECT * FROM create_external_resource('waiting@local', poll_interval_seconds := 1, "
		             "timeout_seconds := 120)");
	    },
	    [&]() { Run(provider, "UPDATE resource_state SET state = 'ready'"); }));
}

namespace {

class TestCacheEntry : public ObjectCacheEntry {
public:
	string GetObjectType() override {
		return "scheduler_slots";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx();
	}
};

} // namespace

TEST_CASE("Waiting for an object that another session creates gives the CPU slot to other sessions", "[scheduler]") {
	atomic<bool> creating {false};
	atomic<bool> created {false};
	auto db = OpenPool(1);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	auto &cache = db->instance->GetObjectCache();
	const auto create = [&]() -> shared_ptr<ObjectCacheEntry> {
		creating = true;
		const TaskScheduler::BlockingScope blocking;
		HoldUntil(created);
		return make_shared_ptr<TestCacheEntry>();
	};
	TestSession creator(scheduler);
	const absl::Cleanup finish = [&]() {
		created = true;
	};

	creator.ScheduleTask([&]() { cache.GetOrCreateObject("scheduler_slots", create); }, "CreatingTask");
	REQUIRE(WaitUntil(creating));
	CHECK(RunsWhileWaiting(
	    scheduler, [&]() { cache.GetOrCreateObject("scheduler_slots", create); }, [&]() { created = true; }));
	creator.WorkOnTasks();
}

namespace {

class HeldFileSystem : public SimpleTrackingFileSystem {
public:
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		reading = true;
		{
			const TaskScheduler::BlockingScope blocking;
			HoldUntil(released);
		}
		SimpleTrackingFileSystem::Read(handle, buffer, nr_bytes, location);
	}
	void ReadScattered(FileHandle &handle, std::span<const FileReadTarget> targets, idx_t location) override {
		BaseFileSystem::ReadScattered(handle, targets, location);
	}

	atomic<bool> reading {false};
	atomic<bool> released {false};
};

} // namespace

TEST_CASE("Waiting for a block that another session reads gives the CPU slot to other sessions", "[scheduler]") {
	static constexpr idx_t READ_SIZE = 4096;
	const CachingTestFileGuard file("scheduler_slots_block.bin", string(READ_SIZE, 'x'));
	HeldFileSystem held;
	auto db = OpenPool(1, true);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	auto &context = db->instance->GetContext();
	BoundFileSystem bound(held, context);
	CachingFileSystem caching(bound, *db->instance);
	auto reading = caching.OpenFile(context, OpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	auto waiting = caching.OpenFile(context, OpenFileInfo(file.GetPath()), FileFlags::FILE_FLAGS_READ);
	TestSession reader(scheduler);
	const absl::Cleanup finish = [&]() {
		held.released = true;
	};

	reader.ScheduleTask([&]() { reading->Read(READ_SIZE, 0); }, "ReadingTask");
	REQUIRE(WaitUntil(held.reading));
	CHECK(RunsWhileWaiting(
	    scheduler, [&]() { waiting->Read(READ_SIZE, 0); }, [&]() { held.released = true; }));
	reader.WorkOnTasks();
}

namespace {

struct AnyReader {};
using AnyMultiFileScan = MultiFileFunction<AnyReader>;

struct OpeningScan {
	OpeningScan() : files({OpenFileInfo("opening")}), state(files) {
		state.file_index = 0;
		state.readers.push_back(make_uniq<MultiFileReaderData>(OpenFileInfo("opening")));
		state.readers[0]->file_state = MultiFileFileState::OPENING;
	}

	void FinishOpening() {
		const lock_guard<mutex> guard(state.lock);
		state.readers[0]->file_state = MultiFileFileState::OPEN;
		state.async_open_settled.SignalAll();
	}

	SimpleMultiFileList files;
	MultiFileGlobalState state;
};

} // namespace

TEST_CASE("Waiting for a file that another task opens gives the CPU slot to other sessions", "[scheduler]") {
	OpeningScan scan;
	atomic<bool> opening {false};
	atomic<bool> opened {false};
	auto db = OpenPool(1);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession opener(scheduler);
	const absl::Cleanup finish = [&]() {
		opened = true;
	};

	opener.ScheduleTask(
	    [&]() {
		    const lock_guard<mutex> file_guard(*scan.state.readers[0]->file_mutex);
		    opening = true;
		    {
			    const TaskScheduler::BlockingScope blocking;
			    HoldUntil(opened);
		    }
		    scan.FinishOpening();
	    },
	    "OpeningTask");
	REQUIRE(WaitUntil(opening));
	CHECK(RunsWhileWaiting(
	    scheduler,
	    [&]() {
		    unique_lock<mutex> lock(scan.state.lock);
		    AnyMultiFileScan::WaitForFile(0, scan.state, lock);
	    },
	    [&]() { opened = true; }));
	opener.WorkOnTasks();
}

TEST_CASE("Waiting for an asynchronous file open gives the CPU slot to other sessions", "[scheduler]") {
	auto db = OpenPool(1);
	Connection con(*db);
	OpeningScan scan;
	scan.state.read_ahead = make_uniq<ScanReadAhead>(*con.context, ScanReadAheadPolicy::ORDERED, 1, nullptr);
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance),
	    [&]() {
		    unique_lock<mutex> lock(scan.state.lock);
		    AnyMultiFileScan::WaitForAsyncOpen(*con.context, scan.state, lock);
	    },
	    [&]() { scan.FinishOpening(); }));
}

namespace {

atomic<StateWithBlockableTasks *> parked_scan {nullptr};
atomic<bool> held_scan_runs {false};
atomic<bool> held_scan_released {false};

unique_ptr<FunctionData> ScanBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                  vector<Identifier> &names) {
	return_types.push_back(LogicalType::BIGINT);
	names.emplace_back("i");
	return nullptr;
}

void ParkedScan(ClientContext &, TableFunctionInput &input, DataChunk &) {
	if (parked_scan.load() || !input.interrupt_state || !input.blockable ||
	    input.results_execution_mode != AsyncResultsExecutionMode::TASK_EXECUTOR) {
		return;
	}
	auto &state = *input.blockable;
	const annotated_lock_guard<annotated_mutex> guard(state.lock);
	if (state.BlockTask(*input.interrupt_state)) {
		input.async_result = AsyncResultType::BLOCKED;
		parked_scan = &state;
	}
}

void HeldScan(ClientContext &, TableFunctionInput &, DataChunk &) {
	held_scan_runs = true;
	const TaskScheduler::BlockingScope blocking;
	HoldUntil(held_scan_released);
}

void RegisterScan(DuckDB &db, const char *name, table_function_t scan) {
	ExtensionLoader loader(*db.instance, "scheduler_slots");
	loader.RegisterFunction(TableFunction(name, {}, scan, ScanBind));
}

} // namespace

TEST_CASE("A query whose tasks are all parked gives the CPU slot to other sessions", "[scheduler]") {
	parked_scan = nullptr;
	auto db = OpenPool(1);
	RegisterScan(*db, "parked_scan", ParkedScan);
	Connection con(*db);
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance), [&]() { Run(con, "SELECT count(*) FROM parked_scan()"); },
	    []() {
		    if (!WaitUntil([]() { return parked_scan.load() != nullptr; })) {
			    throw InternalException("The scan did not park");
		    }
		    auto &state = *parked_scan.load();
		    const annotated_lock_guard<annotated_mutex> guard(state.lock);
		    state.UnblockTasks();
	    }));
}

TEST_CASE("Closing a result whose tasks still run gives the CPU slot to other sessions", "[scheduler]") {
	held_scan_runs = false;
	held_scan_released = false;
	auto db = OpenPool(1);
	RegisterScan(*db, "held_scan", HeldScan);
	Connection con(*db);
	unique_ptr<QueryResult> result;
	const absl::Cleanup finish = []() {
		held_scan_released = true;
	};

	result = con.Submit("SELECT count(*) FROM held_scan()");
	REQUIRE(!result->HasError());
	REQUIRE(WaitUntil(held_scan_runs));
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance), [&]() { result->Close(); }, []() { held_scan_released = true; }));
}

#ifndef _WIN32

namespace {

string MakePipe(const string &name) {
	auto path = TestCreatePath(name);
	TestDeleteFile(path);
	REQUIRE(mkfifo(path.c_str(), 0600) == 0);
	return path;
}

} // namespace

TEST_CASE("Opening a pipe gives the CPU slot to other sessions until the other end is open", "[scheduler]") {
	const auto path = MakePipe("scheduler_slots_open_pipe");
	auto db = OpenPool(1);
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance),
	    [&]() { TestLocalFileSystem().OpenFile(path, FileFlags::FILE_FLAGS_READ); },
	    [&]() { close(open(path.c_str(), O_WRONLY)); }));
	TestDeleteFile(path);
}

TEST_CASE("Waiting for the other end of a pipe gives the CPU slot to other sessions", "[scheduler]") {
	const bool writes = GENERATE(false, true);
	const auto path = MakePipe("scheduler_slots_pipe");
	const int other_end = open(path.c_str(), O_RDWR | O_NONBLOCK);
	REQUIRE(other_end >= 0);
	const absl::Cleanup close_other_end = [&]() {
		close(other_end);
	};
	char buffer[65536] = {};
	while (writes && write(other_end, buffer, sizeof(buffer)) > 0) {
	}
	auto handle =
	    TestLocalFileSystem().OpenFile(path, writes ? FileFlags::FILE_FLAGS_WRITE : FileFlags::FILE_FLAGS_READ);
	auto db = OpenPool(1);
	char value = 'x';
	CHECK(RunsWhileWaiting(
	    TaskScheduler::GetScheduler(*db->instance),
	    [&]() {
		    if (writes) {
			    handle->Write(&value, 1);
		    } else {
			    handle->Read(&value, 1);
		    }
	    },
	    [&]() {
		    const auto moved = writes ? read(other_end, buffer, sizeof(buffer)) : write(other_end, "x", 1);
		    if (moved <= 0) {
			    throw IOException("The other end of the pipe failed");
		    }
	    }));
	TestDeleteFile(path);
}

#endif

#ifdef SDB_FAULT_INJECTION

namespace {

constexpr const char *NO_FREE_SLOT = "scheduler_enqueue_finds_no_free_slot";
constexpr const char *IDLE_WAIT_NEVER_ENDS = "scheduler_idle_wait_never_ends";
constexpr const char *WOKEN_PAUSE = "scheduler_woken_worker_pauses";
constexpr const char *HANDED_OFF_PAUSE = "scheduler_handed_off_worker_pauses";
constexpr const char *PARKING_PAUSE = "scheduler_parking_worker_pauses";
constexpr const char *IDLE_PAUSE = "scheduler_idle_worker_pauses";
constexpr const char *CLAIM_PAUSE = "scheduler_claim_pauses";
constexpr const char *RELAUNCH_PAUSE = "scheduler_relaunch_pauses_after_stop";

bool AwaitPause(const string &point) {
	return WaitUntil([&]() { return FaultPoints::Armed(point + ":parked"); });
}

void EndPause(const string &point) {
	FaultPoints::Disarm(point + ":parked");
	FaultPoints::Arm(point + ":release");
	WaitUntil([&]() { return !FaultPoints::Armed(point + ":release"); });
}

bool AwaitSleep(TaskScheduler &scheduler, idx_t workers) {
	atomic<idx_t> running {0};
	atomic<idx_t> released {0};
	TestSession session(scheduler);
	const absl::Cleanup finish = [&]() {
		released = workers;
	};
	for (idx_t i = 0; i < workers; i++) {
		session.ScheduleTask(
		    [&, i]() {
			    ++running;
			    WaitUntil([&]() { return released > i; });
		    },
		    "OccupyingTask");
	}
	if (!WaitUntil([&]() { return running == workers; })) {
		return false;
	}
	for (idx_t i = 0; i < workers; i++) {
		FaultPoints::Arm(IDLE_PAUSE);
		released = i + 1;
		if (!AwaitPause(IDLE_PAUSE)) {
			return false;
		}
		EndPause(IDLE_PAUSE);
	}
	return true;
}

} // namespace

TEST_CASE("A worker that takes a started task leaves the task it was woken for to others", "[scheduler]") {
	atomic<bool> started {false};
	atomic<bool> release {false};
	atomic<bool> ran {false};
	FaultPoints::Arm(IDLE_WAIT_NEVER_ENDS);
	auto db = OpenPool(2);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession waiter(scheduler);
	TestSession session(scheduler);
	const absl::Cleanup finish = [&]() {
		release = true;
		FaultPoints::Clear();
	};
	REQUIRE(AwaitSleep(scheduler, 2));

	FaultPoints::Arm(WOKEN_PAUSE);
	REQUIRE(StartTask(waiter, [&]() {
		started = true;
		HoldUntil(release);
	}));
	REQUIRE(AwaitPause(WOKEN_PAUSE));
	session.ScheduleTask([&]() { ran = true; }, "QueuedTask");
	REQUIRE(WaitUntil(started));
	CHECK(WaitUntil(ran));
}

TEST_CASE("A worker that takes a started task gives back the session it was handed", "[scheduler]") {
	atomic<bool> dispatching {false};
	atomic<bool> dispatch {false};
	atomic<bool> started {false};
	atomic<bool> release {false};
	atomic<idx_t> ran {0};
	FaultPoints::Arm(IDLE_WAIT_NEVER_ENDS);
	auto db = OpenPool(2);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession dispatcher(scheduler);
	TestSession first(scheduler);
	TestSession second(scheduler);
	TestSession waiter(scheduler);
	const absl::Cleanup finish = [&]() {
		dispatch = true;
		release = true;
		FaultPoints::Clear();
	};
	REQUIRE(AwaitSleep(scheduler, 2));

	dispatcher.ScheduleTask(
	    [&]() {
		    dispatching = true;
		    HoldUntil(dispatch);
	    },
	    "DispatchingTask");
	REQUIRE(WaitUntil(dispatching));
	FaultPoints::Arm(NO_FREE_SLOT);
	first.ScheduleTask([&]() { ++ran; }, "QueuedTask");
	second.ScheduleTask([&]() { ++ran; }, "QueuedTask");
	FaultPoints::Disarm(NO_FREE_SLOT);
	FaultPoints::Arm(HANDED_OFF_PAUSE);
	FaultPoints::Arm(IDLE_PAUSE);
	dispatch = true;
	REQUIRE(AwaitPause(HANDED_OFF_PAUSE));
	REQUIRE(AwaitPause(IDLE_PAUSE));
	REQUIRE(ran.load() == 1);

	REQUIRE(StartTask(waiter, [&]() {
		started = true;
		HoldUntil(release);
	}));
	EndPause(HANDED_OFF_PAUSE);
	REQUIRE(WaitUntil(started));
	CHECK(WaitUntil([&]() { return ran == 2; }));
}

TEST_CASE("A worker that gave way and takes a started task hides no other session", "[scheduler]") {
	EndlessWork work;
	atomic<bool> started {false};
	atomic<bool> release {false};
	atomic<bool> first_ran {false};
	atomic<bool> second_ran {false};
	FaultPoints::Arm(IDLE_WAIT_NEVER_ENDS);
	auto db = OpenPool(1);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession other(scheduler);
	TestSession waiter(scheduler);
	TestSession first(scheduler);
	TestSession second(scheduler);
	const absl::Cleanup finish = [&]() {
		work.stop = true;
		release = true;
		FaultPoints::Clear();
	};

	work.Schedule(other);
	REQUIRE(work.IsRunning());
	FaultPoints::Arm(IDLE_PAUSE);
	REQUIRE(StartTask(waiter, []() {}));
	REQUIRE(AwaitPause(IDLE_PAUSE));
	REQUIRE(StartTask(waiter, [&]() {
		started = true;
		HoldUntil(release);
	}));
	first.ScheduleTask([&]() { first_ran = true; }, "FirstTask");
	REQUIRE(WaitUntil(started));
	EndPause(IDLE_PAUSE);
	REQUIRE(WaitUntil(first_ran));
	REQUIRE(work.IsRunning());
	second.ScheduleTask([&]() { second_ran = true; }, "SecondTask");
	CHECK(WaitUntil(second_ran));
}

TEST_CASE("A worker that is stopped right before it sleeps leaves", "[scheduler]") {
	atomic<bool> relaunched {false};
	FaultPoints::Arm(IDLE_WAIT_NEVER_ENDS);
	auto db = OpenPool(1);
	auto &scheduler = TaskScheduler::GetScheduler(*db->instance);
	TestSession session(scheduler);
	const absl::Cleanup finish = []() {
		FaultPoints::Clear();
	};

	FaultPoints::Arm(PARKING_PAUSE);
	session.ScheduleTask([]() {}, "LastTask");
	REQUIRE(AwaitPause(PARKING_PAUSE));
	FaultPoints::Arm(RELAUNCH_PAUSE);
	std::thread relaunch([&]() {
		Relaunch(scheduler, 2);
		relaunched = true;
	});
	const bool stopped = AwaitPause(RELAUNCH_PAUSE);
	EndPause(PARKING_PAUSE);
	EndPause(RELAUNCH_PAUSE);
	const bool left = WaitUntil(relaunched);
	if (!left) {
		scheduler.Signal(1);
	}
	relaunch.join();
	CHECK(stopped);
	CHECK(left);
}

TEST_CASE("A session that gets a second task while a worker claims it stays open to other workers", "[scheduler]") {
	DuckDB db(nullptr);
	QueuedSession session(TaskScheduler::GetScheduler(*db.instance));
	shared_ptr<SchedulerAccount> selected;
	const absl::Cleanup finish = []() {
		FaultPoints::Clear();
	};

	session.Enqueue();
	FaultPoints::Arm(CLAIM_PAUSE);
	std::thread worker([&]() { selected = session.Select(); });
	const bool claiming = AwaitPause(CLAIM_PAUSE);
	session.Enqueue();
	EndPause(CLAIM_PAUSE);
	worker.join();
	CHECK(claiming);
	CHECK(selected.get() == session.account.get());
	CHECK(session.Select().get() == session.account.get());
}

#endif

#endif
