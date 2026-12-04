#include "duckdb/common/multi_file/union_by_name.hpp"
#include "duckdb/common/enums/role_capability.hpp"
#include "duckdb/common/multi_file/multi_file_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/common/error_data.hpp"

namespace duckdb {

class UnionByReaderTask : public BaseExecutorTask {
public:
	UnionByReaderTask(TaskExecutor &executor, ClientContext &context, const vector<OpenFileInfo> &files,
	                  atomic<idx_t> &next_file, vector<shared_ptr<BaseUnionData>> &readers,
	                  BaseFileReaderOptions &options, MultiFileOptions &file_options,
	                  MultiFileReader &multi_file_reader, MultiFileReaderInterface &interface, bool ignore_errors)
	    : BaseExecutorTask(executor), context(context), files(files), next_file(next_file), readers(readers),
	      options(options), file_options(file_options), multi_file_reader(multi_file_reader), interface(interface),
	      ignore_errors(ignore_errors) {
	}

	TaskExecutionResult ExecuteTaskStep() override {
		const auto file_idx = next_file++;
		if (file_idx >= files.size()) {
			return TaskExecutionResult::TASK_FINISHED;
		}
		try {
			auto reader = multi_file_reader.CreateReader(context, files[file_idx], options, file_options, interface);
			if (reader) {
				readers[file_idx] = reader->GetUnionData(file_idx);
			}
		} catch (std::exception &ex) {
			ErrorData error(ex);
			if (!ignore_errors || error.Type() == ExceptionType::INTERRUPT) {
				throw;
			}
		}
		return next_file < files.size() ? TaskExecutionResult::TASK_NOT_FINISHED : TaskExecutionResult::TASK_FINISHED;
	}

	string TaskType() const override {
		return "UnionByReaderTask";
	}

private:
	ClientContext &context;
	const vector<OpenFileInfo> &files;
	atomic<idx_t> &next_file;
	vector<shared_ptr<BaseUnionData>> &readers;
	BaseFileReaderOptions &options;
	MultiFileOptions &file_options;
	MultiFileReader &multi_file_reader;
	MultiFileReaderInterface &interface;
	bool ignore_errors;
};

vector<shared_ptr<BaseUnionData>>
UnionByName::ReadUnionData(ClientContext &context, const vector<OpenFileInfo> &files, BaseFileReaderOptions &options,
                           MultiFileOptions &file_options, MultiFileReader &multi_file_reader,
                           MultiFileReaderInterface &interface, bool ignore_errors, TaskSchedulerType scheduler_type) {
	vector<shared_ptr<BaseUnionData>> union_readers;
	union_readers.resize(files.size());

	atomic<idx_t> next_file {0};
	const auto async_threads =
	    scheduler_type == TaskSchedulerType::ASYNC ? TaskScheduler::QueryAsyncThreads(context) : idx_t(0);
	const auto num_tasks =
	    MinValue<idx_t>(files.size(), async_threads ? async_threads : TaskScheduler::QueryThreads(context));
	TaskExecutor executor(context, scheduler_type);
	// schedule tasks for all files
	for (idx_t task_idx = 0; task_idx < num_tasks; task_idx++) {
		auto task = make_uniq<UnionByReaderTask>(executor, context, files, next_file, union_readers, options,
		                                         file_options, multi_file_reader, interface, ignore_errors);
		executor.ScheduleTask(std::move(task));
	}
	// complete all tasks
	executor.WorkOnTasks();
	return union_readers;
}

vector<shared_ptr<BaseUnionData>> UnionByName::UnionCols(ClientContext &context, const vector<OpenFileInfo> &files,
                                                         vector<LogicalType> &union_col_types,
                                                         vector<Identifier> &union_col_names,
                                                         BaseFileReaderOptions &options, MultiFileOptions &file_options,
                                                         MultiFileReader &multi_file_reader,
                                                         MultiFileReaderInterface &interface) {
	for (auto &file : files) {
		context.CheckFileAccess(file.path, RoleCapability::ReadServerFiles);
	}
	auto union_readers = ReadUnionData(context, files, options, file_options, multi_file_reader, interface);

	// now combine the result schemas
	interface.CombineSchemas(context, union_readers, file_options.union_by_name, union_col_types, union_col_names);
	return union_readers;
}

} // namespace duckdb
