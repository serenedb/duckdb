#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "test_helpers.hpp"

#include <atomic>

using namespace duckdb;

namespace {

struct ScanCounter : public TableFunctionInfo {
	explicit ScanCounter(bool index_scan_p) : index_scan(index_scan_p) {
	}

	const bool index_scan;
	std::atomic<idx_t> scans {0};
};

struct CountedScanData : public FunctionData {
	explicit CountedScanData(ScanCounter &counter_p) : counter(counter_p) {
	}

	ScanCounter &counter;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<CountedScanData>(counter);
	}
	bool Equals(const FunctionData &other) const override {
		return &counter == &other.Cast<CountedScanData>().counter;
	}
	bool IsIndexScan() const override {
		return counter.index_scan;
	}
};

struct CountedScanState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> CountedScanBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types.push_back(LogicalType::BIGINT);
	names.emplace_back("x");
	return make_uniq<CountedScanData>(input.info->Cast<ScanCounter>());
}

unique_ptr<GlobalTableFunctionState> CountedScanInit(ClientContext &context, TableFunctionInitInput &input) {
	input.bind_data->Cast<CountedScanData>().counter.scans++;
	return make_uniq<CountedScanState>();
}

void CountedScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CountedScanState>();
	if (state.done) {
		return;
	}
	state.done = true;
	for (idx_t i = 0; i < 10; i++) {
		output.SetValue(0, i, Value::BIGINT(int64_t(i + 1)));
	}
	output.SetCardinality(10);
}

void RegisterCountedScan(ExtensionLoader &loader, const char *name, shared_ptr<ScanCounter> counter) {
	TableFunction function(name, {}, CountedScan, CountedScanBind, CountedScanInit);
	function.function_info = std::move(counter);
	loader.RegisterFunction(function);
}

} // namespace

TEST_CASE("Sibling scalar aggregates share the scan of a table function, and keep one scan each of an index", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto rows = make_shared_ptr<ScanCounter>(false);
	auto index = make_shared_ptr<ScanCounter>(true);
	ExtensionLoader loader(*db.instance, "index_scan_merge_test");
	RegisterCountedScan(loader, "counted_rows", rows);
	RegisterCountedScan(loader, "counted_index", index);

	auto result = con.Query("SELECT (SELECT count(*) FROM counted_rows()) AS a, (SELECT count(*) FROM counted_rows() "
	                        "WHERE x = 3) AS b, (SELECT count(*) FROM counted_rows() WHERE x > 7) AS c");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {10}));
	REQUIRE(CHECK_COLUMN(result, 1, {1}));
	REQUIRE(CHECK_COLUMN(result, 2, {3}));
	REQUIRE(rows->scans.load() == 1);

	result = con.Query("SELECT (SELECT count(*) FROM counted_index()) AS a, (SELECT count(*) FROM counted_index() "
	                   "WHERE x = 3) AS b, (SELECT count(*) FROM counted_index() WHERE x > 7) AS c");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {10}));
	REQUIRE(CHECK_COLUMN(result, 1, {1}));
	REQUIRE(CHECK_COLUMN(result, 2, {3}));
	REQUIRE(index->scans.load() == 3);
}
