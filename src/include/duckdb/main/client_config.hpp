//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/main/client_config.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/enums/optimizer_type.hpp"
#include "duckdb/common/enums/output_type.hpp"
#include "duckdb/common/progress_bar/progress_bar.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/enums/profiling_coverage.hpp"
#include "duckdb/main/user_settings.hpp"

namespace duckdb {

class ClientContext;
class PhysicalOperator;
class PhysicalResultCollector;
class PreparedStatementData;
struct CompiledGrammar;
struct ReplacementScan;

typedef std::function<unique_ptr<PhysicalOperator>(ClientContext &context, PreparedStatementData &data)>
    get_result_collector_t;

struct ClientConfig {
	//! If the query profiler is enabled or not.
	bool enable_profiler = false;
	//! The format to print query profiling information in (default: query_tree), if enabled.
	//! This is the profiler format name passed to QueryProfiler::CreateProfiler.
	string profiler_print_format = "query_tree";

	//! system-wide progress bar disable.
	const char *system_progress_bar_disable_reason = nullptr;
	//! A host that tracks the progress of every query itself sets the minimum interval between recomputations; such
	//! progress is never printed, whatever the progress bar settings say
	int progress_update_interval_ms = 0;
	//! Called per chunk flowing into a write sink (INSERT, COPY ... TO) so an embedding server can report progress
	std::function<void(idx_t rows, idx_t bytes)> sink_progress_callback;

	//! Session-scoped override of the disabled_optimizers setting; when unset
	//! the database-wide DBConfig set applies.
	bool has_disabled_optimizers = false;
	set<OptimizerType> disabled_optimizers;

	//! Force parallelism of small tables, used for testing
	bool verify_parallelism = false;
	//! If this context should also try to use the available replacement scans
	//! True by default
	bool use_replacement_scans = true;
	//! Replacement scans visible only to this connection, consulted before the database-wide ones in DBConfig.
	//! Held by pointer so that copying a ClientConfig stays possible; a ReplacementScan owns its data uniquely.
	vector<shared_ptr<ReplacementScan>> replacement_scans;

	//! The maximum memory for query intermediates (sorts, hash tables) per connection (in bytes). Default: Global
	//! memory limit.
	optional_idx operator_memory_limit;

	//! Callback to create a progress bar display
	progress_bar_display_create_func_t display_create_func = nullptr;

	//! Generic options
	LocalUserSettings user_settings;

	//! Variables set by the user
	identifier_map_t<Value> user_variables;
	case_insensitive_map_t<Value> custom_settings;

	identifier_map_t<Value> session_defaults;

	//! Function that is used to create the result collector for a materialized result.
	get_result_collector_t get_result_collector = nullptr;

	optional_ptr<const CompiledGrammar> grammar;

public:
	static ClientConfig &GetConfig(ClientContext &context);
	static const ClientConfig &GetConfig(const ClientContext &context);

	void SetUserVariable(const String &name, Value value);
	bool GetUserVariable(const Identifier &name, Value &result);
	bool GetUserVariable(const string &name, Value &result);
	void ResetUserVariable(const String &name);
};

struct ScopedConfigSetting {
public:
	using config_modify_func_t = std::function<void(ClientConfig &config)>;

public:
	explicit ScopedConfigSetting(ClientConfig &config, config_modify_func_t set_f = nullptr,
	                             config_modify_func_t unset_f = nullptr)
	    : config(config), set(std::move(set_f)), unset(std::move(unset_f)) {
		if (set) {
			set(config);
		}
	}
	~ScopedConfigSetting() {
		if (unset) {
			unset(config);
		}
	}

public:
	ClientConfig &config;
	config_modify_func_t set;
	config_modify_func_t unset;
};

} // namespace duckdb
