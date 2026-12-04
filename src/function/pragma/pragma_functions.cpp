#include "duckdb/function/pragma/pragma_functions.hpp"

#include "duckdb/common/enums/output_type.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/encryption_functions.hpp"

#include <cctype>

namespace duckdb {

static string PragmaEnableProfilingStatement(ClientContext &context, const FunctionParameters &parameters) {
	auto &config = ClientConfig::GetConfig(context);
	return StringUtil::Format("SET enable_profiling=%s", SQLString(config.profiler_print_format));
}

void RegisterEnableProfiling(BuiltinFunctions &set) {
	PragmaFunctionSet functions("");
	functions.AddFunction(PragmaFunction::PragmaStatement(Identifier(), PragmaEnableProfilingStatement));

	set.AddFunction("enable_profile", functions);
	set.AddFunction("enable_profiling", functions);
}

static void PragmaDisableProfiling(ClientContext &context, const FunctionParameters &parameters) {
	DBConfig::GetConfig(context).CheckLock(EnableProfilingSetting::Name);
	auto &config = ClientConfig::GetConfig(context);
	config.enable_profiler = false;
}

static string PragmaEnableProgressBar(ClientContext &context, const FunctionParameters &parameters) {
	return "SET enable_progress_bar=true";
}

static string PragmaDisableProgressBar(ClientContext &context, const FunctionParameters &parameters) {
	return "SET enable_progress_bar=false";
}

static string PragmaEnablePrintProgressBar(ClientContext &context, const FunctionParameters &parameters) {
	return "SET enable_progress_bar_print=true";
}

static string PragmaDisablePrintProgressBar(ClientContext &context, const FunctionParameters &parameters) {
	return "SET enable_progress_bar_print=false";
}

static void PragmaEnableForceParallelism(ClientContext &context, const FunctionParameters &parameters) {
	DBConfig::GetConfig(context).CheckLock("verify_parallelism");
	ClientConfig::GetConfig(context).verify_parallelism = true;
}

static void PragmaForceCheckpoint(ClientContext &context, const FunctionParameters &parameters) {
	DBConfig::GetConfig(context).CheckLock("force_checkpoint");
	Settings::Set<DebugForceCheckpointSetting>(context, SetScope::GLOBAL, Value::BOOLEAN(true));
}

static void PragmaDisableForceParallelism(ClientContext &context, const FunctionParameters &parameters) {
	DBConfig::GetConfig(context).CheckLock("verify_parallelism");
	ClientConfig::GetConfig(context).verify_parallelism = false;
}

static void PragmaEnableCheckpointOnShutdown(ClientContext &context, const FunctionParameters &parameters) {
	DBConfig::GetConfig(context).CheckLock("checkpoint_on_shutdown");
	Settings::Set<CheckpointOnShutdownSetting>(context, SetScope::GLOBAL, Value::BOOLEAN(true));
}

static void PragmaDisableCheckpointOnShutdown(ClientContext &context, const FunctionParameters &parameters) {
	DBConfig::GetConfig(context).CheckLock("checkpoint_on_shutdown");
	Settings::Set<CheckpointOnShutdownSetting>(context, SetScope::GLOBAL, Value::BOOLEAN(false));
}

static string PragmaEnableOptimizer(ClientContext &context, const FunctionParameters &parameters) {
	return "SET SESSION enable_optimizer=true";
}

static string PragmaDisableOptimizer(ClientContext &context, const FunctionParameters &parameters) {
	return "SET SESSION enable_optimizer=false";
}

void PragmaFunctions::RegisterFunction(BuiltinFunctions &set) {
	RegisterEnableProfiling(set);

	// NOTE: use of Pragma functions is discouraged. Instead, opt for adding a regular table function to be invoked with
	// CALL.
	//       see for example the "enable_logging" function

	set.AddFunction(PragmaFunction::PragmaStatement("disable_profile", PragmaDisableProfiling));
	set.AddFunction(PragmaFunction::PragmaStatement("disable_profiling", PragmaDisableProfiling));

	set.AddFunction(PragmaFunction::PragmaStatement("verify_parallelism", PragmaEnableForceParallelism));
	set.AddFunction(PragmaFunction::PragmaStatement("disable_verify_parallelism", PragmaDisableForceParallelism));

	set.AddFunction(PragmaFunction::PragmaStatement("enable_optimizer", PragmaEnableOptimizer));
	set.AddFunction(PragmaFunction::PragmaStatement("disable_optimizer", PragmaDisableOptimizer));

	auto force_checkpoint = PragmaFunction::PragmaStatement("force_checkpoint", PragmaForceCheckpoint);
	force_checkpoint.required_capability = RoleCapability::Checkpoint;
	set.AddFunction(force_checkpoint);

	set.AddFunction(PragmaFunction::PragmaStatement("enable_progress_bar", PragmaEnableProgressBar));
	set.AddFunction(PragmaFunction::PragmaStatement("disable_progress_bar", PragmaDisableProgressBar));

	set.AddFunction(PragmaFunction::PragmaStatement("enable_print_progress_bar", PragmaEnablePrintProgressBar));
	set.AddFunction(PragmaFunction::PragmaStatement("disable_print_progress_bar", PragmaDisablePrintProgressBar));

	auto enable_checkpoint_on_shutdown =
	    PragmaFunction::PragmaStatement("enable_checkpoint_on_shutdown", PragmaEnableCheckpointOnShutdown);
	enable_checkpoint_on_shutdown.required_capability = RoleCapability::Superuser;
	set.AddFunction(enable_checkpoint_on_shutdown);
	auto disable_checkpoint_on_shutdown =
	    PragmaFunction::PragmaStatement("disable_checkpoint_on_shutdown", PragmaDisableCheckpointOnShutdown);
	disable_checkpoint_on_shutdown.required_capability = RoleCapability::Superuser;
	set.AddFunction(disable_checkpoint_on_shutdown);
}

} // namespace duckdb
