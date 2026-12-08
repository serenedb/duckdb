#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"

using namespace duckdb;

namespace {

struct HeldState {
	int64_t *value;
};

atomic<int64_t> held_values {0};
atomic<idx_t> held_state_size {sizeof(HeldState)};
atomic<bool> hold_on_init {false};
atomic<bool> fail_on_finalize {false};
atomic<idx_t> imported_rows {0};
atomic<idx_t> failing_import {0};
atomic<idx_t> updated_rows {0};
atomic<idx_t> interrupt_after_rows {0};
atomic<bool> interrupt_on_combine {false};
atomic<bool> interrupt_on_finalize {false};
Connection *interrupted_connection = nullptr;
atomic<idx_t> counted_allocation_size {DEFAULT_BLOCK_ALLOC_SIZE};
atomic<idx_t> block_allocations {0};
atomic<idx_t> failing_block_allocation {0};
atomic<bool> counting_block_allocations {false};
atomic<bool> count_next_finalize {false};

data_ptr_t FailingAllocate(PrivateAllocatorData *, idx_t size) {
	if (size >= counted_allocation_size && counting_block_allocations) {
		const auto allocation = ++block_allocations;
		const auto failing = failing_block_allocation.load();
		if (failing != 0 && (allocation == failing || allocation == failing + 1)) {
			return nullptr;
		}
	}
	return data_ptr_cast(malloc(size));
}

void FailingFree(PrivateAllocatorData *, data_ptr_t pointer, idx_t) {
	free(pointer);
}

data_ptr_t FailingReallocate(PrivateAllocatorData *, data_ptr_t pointer, idx_t, idx_t size) {
	return data_ptr_cast(realloc(pointer, size));
}

void AddHeldValue(HeldState &state, int64_t value) {
	if (!state.value) {
		state.value = new int64_t(0);
		held_values++;
	}
	*state.value += value;
}

void WriteHeldValues(Vector &state_vector, Vector &result, idx_t count, idx_t offset) {
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto states = state_vector.Values<HeldState *>();
	auto writer = FlatVector::Writer<int64_t>(result, count, offset);
	for (idx_t i = 0; i < count; i++) {
		auto &state = *states[i].GetValue();
		writer.WriteValue(state.value ? *state.value : 0);
	}
}

idx_t HeldSize(AggregateStateInput &) {
	return held_state_size;
}

void HeldInit(AggregateStateInput &, data_ptr_t *states, idx_t count) {
	for (idx_t i = 0; i < count; i++) {
		auto &state = *reinterpret_cast<HeldState *>(states[i]);
		state.value = nullptr;
		if (hold_on_init) {
			AddHeldValue(state, 0);
		}
	}
}

void HeldUpdate(Vector inputs[], AggregateInputData &, idx_t, Vector &state_vector, idx_t count) {
	auto states = state_vector.Values<HeldState *>();
	auto values = inputs[0].Values<int64_t>();
	for (idx_t i = 0; i < count; i++) {
		AddHeldValue(*states[i].GetValue(), values[i].GetValue());
	}
	const auto after = interrupt_after_rows.load();
	if (after != 0 && updated_rows.fetch_add(count) + count >= after) {
		interrupted_connection->Interrupt();
	}
}

void HeldCombine(Vector &source, Vector &target, AggregateInputData &input, idx_t count) {
	auto sources = source.Values<HeldState *>();
	auto targets = target.Values<HeldState *>();
	for (idx_t i = 0; i < count; i++) {
		auto &from = *sources[i].GetValue();
		auto &to = *targets[i].GetValue();
		if (!from.value) {
			continue;
		}
		if (!to.value && input.combine_type == AggregateCombineType::ALLOW_DESTRUCTIVE) {
			to.value = from.value;
			from.value = nullptr;
			continue;
		}
		AddHeldValue(to, *from.value);
	}
	if (interrupt_on_combine) {
		interrupted_connection->Interrupt();
	}
}

void HeldFinalize(Vector &state_vector, AggregateFinalizeInputData &, Vector &result, idx_t count, idx_t offset) {
	WriteHeldValues(state_vector, result, count, offset);
	if (fail_on_finalize) {
		throw InvalidInputException("held_sum fails to finalize");
	}
	if (interrupt_on_finalize) {
		interrupted_connection->Interrupt();
	}
	if (count_next_finalize) {
		if (block_allocations != 0) {
			count_next_finalize = false;
			counting_block_allocations = false;
		} else {
			counting_block_allocations = true;
		}
	}
}

void HeldDestroy(Vector &state_vector, AggregateInputData &, idx_t count) {
	auto states = state_vector.Values<HeldState *>();
	for (idx_t i = 0; i < count; i++) {
		auto &state = *states[i].GetValue();
		if (state.value) {
			delete state.value;
			state.value = nullptr;
			held_values--;
		}
	}
}

AggregateStateLayout HeldStateType(AggregateLayoutInput &) {
	return AggregateStateLayout(LogicalType::BIGINT, held_state_size);
}

void HeldExport(Vector &state_vector, AggregateFinalizeInputData &, Vector &result, idx_t count, idx_t offset) {
	WriteHeldValues(state_vector, result, count, offset);
}

void HeldImport(AggregateImportInputData &input) {
	auto values = input.input_vec.Values<int64_t>();
	const auto failing = failing_import.load();
	for (idx_t i = 0; i < values.size(); i++) {
		if (failing != 0 && ++imported_rows == failing) {
			throw InvalidInputException("held_sum fails to import");
		}
		auto &state = *reinterpret_cast<HeldState *>(input.dest_buffer + i * input.layout.total_state_size);
		AddHeldValue(state, values[i].GetValue());
	}
}

void RegisterHeldSum(Connection &con) {
	AggregateFunction fn("held_sum", {LogicalType::BIGINT}, LogicalType::BIGINT, HeldSize, HeldInit, HeldUpdate,
	                     HeldCombine, HeldFinalize, FunctionNullHandling::DEFAULT_NULL_HANDLING);
	fn.SetStateDestructorCallback(HeldDestroy);
	fn.SetStateExportCallbacks(HeldStateType, HeldExport, HeldImport);
	CreateAggregateFunctionInfo info(fn);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

unique_ptr<QueryResult> RunHeldSum(Connection &con, const string &group, idx_t after_rows, bool on_combine,
                                   bool on_finalize) {
	updated_rows = 0;
	interrupt_after_rows = after_rows;
	interrupt_on_combine = on_combine;
	interrupt_on_finalize = on_finalize;
	auto result = con.Query("SELECT sum(s) FROM (SELECT " + group +
	                        " AS g, held_sum(v) AS s FROM range(2000000) t(v) GROUP BY g)");
	interrupt_after_rows = 0;
	interrupt_on_combine = false;
	interrupt_on_finalize = false;
	return result;
}

unique_ptr<QueryResult> RunFailingAllocation(Connection &con, const string &query, idx_t allocation,
                                             bool next_finalize) {
	block_allocations = 0;
	failing_block_allocation = allocation;
	count_next_finalize = next_finalize;
	counting_block_allocations = !next_finalize;
	auto result = con.Query(query);
	counting_block_allocations = false;
	count_next_finalize = false;
	failing_block_allocation = 0;
	return result;
}

void FailEachBlockAllocation(Connection &con, const string &query, int64_t sum, bool next_finalize) {
	REQUIRE_NO_FAIL(*RunFailingAllocation(con, query, 0, next_finalize));
	const auto allocation_count = block_allocations.load();
	REQUIRE(allocation_count != 0);
	for (idx_t allocation = 1; allocation <= allocation_count; allocation++) {
		auto result = RunFailingAllocation(con, query, allocation, next_finalize);
		if (result->HasError()) {
			REQUIRE(result->GetErrorType() == ExceptionType::OUT_OF_MEMORY);
		} else {
			REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == sum);
		}
		REQUIRE(held_values == 0);
	}
}

} // namespace

TEST_CASE("An interrupted hash aggregate destroys every aggregate state it holds", "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	interrupted_connection = &con;
	RegisterHeldSum(con);
	REQUIRE_NO_FAIL(con.Query("SET threads = 4"));

	for (const string group : {"v % 500000", "[v % 500000]::BIGINT[1]"}) {
		auto result = RunHeldSum(con, group, 0, false, false);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1999999000000);
		REQUIRE(held_values == 0);

		REQUIRE_FAIL(RunHeldSum(con, group, 1500000, false, false));
		REQUIRE(held_values == 0);

		REQUIRE_FAIL(RunHeldSum(con, group, 0, true, false));
		REQUIRE(held_values == 0);

		REQUIRE_FAIL(RunHeldSum(con, group, 0, false, true));
		REQUIRE(held_values == 0);
	}

	REQUIRE_NO_FAIL(con.Query("SET memory_limit = '200MB'"));
	REQUIRE_FAIL(RunHeldSum(con, "v % 500000", 1500000, false, false));
	REQUIRE(held_values == 0);
}

TEST_CASE("An aggregate that runs out of memory destroys every aggregate state it holds", "[api][aggregate_function]") {
	DBConfig config;
	config.allocator =
	    make_uniq<Allocator>(FailingAllocate, FailingFree, FailingReallocate, make_uniq<PrivateAllocatorData>());
	config.options.enable_block_allocator = false;
	DuckDB db(nullptr, &config);
	Connection con(db);
	RegisterHeldSum(con);
	REQUIRE_NO_FAIL(con.Query("SET threads = 1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_force_external = true"));

	FailEachBlockAllocation(con,
	                        "SELECT sum(s) FROM (SELECT v AS g, held_sum(v) AS s FROM range(400000) t(v) GROUP BY g)",
	                        79999800000, false);
	FailEachBlockAllocation(con,
	                        "SELECT sum(s) FROM (SELECT [v]::BIGINT[1] AS g, held_sum(v) AS s FROM range(1100000) t(v) "
	                        "GROUP BY g)",
	                        604999450000, true);

	held_state_size = 4096;
	counted_allocation_size = 1000000;
	FailEachBlockAllocation(con,
	                        "SELECT sum(s) FROM (SELECT held_sum(v) OVER (ORDER BY v ROWS BETWEEN 1 PRECEDING AND "
	                        "CURRENT ROW) AS s FROM range(10000) t(v))",
	                        99980001, false);
	counted_allocation_size = DEFAULT_BLOCK_ALLOC_SIZE;
	held_state_size = sizeof(HeldState);
}

TEST_CASE("An aggregate that fails to finalize destroys every aggregate state it holds", "[api][aggregate_function]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterHeldSum(con);
	REQUIRE_NO_FAIL(con.Query("SET threads = 4"));
	REQUIRE_NO_FAIL(con.Query("SET pivot_filter_threshold = 0"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT v, v % 5 AS g, v % 2 AS c FROM range(10000) r(v)"));

	const vector<pair<string, int64_t>> queries = {
	    {"SELECT held_sum(v) AS s FROM t", 49995000},
	    {"SELECT held_sum(DISTINCT v) AS s FROM t", 49995000},
	    {"SELECT held_sum(v) AS s FROM t GROUP BY v % 5000", 49995000},
	    {"SELECT held_sum(v) AS s FROM t GROUP BY g::TINYINT", 49995000},
	    {"SELECT held_sum(v ORDER BY v DESC) AS s FROM t GROUP BY v % 5000", 49995000},
	    {"SELECT list_aggregate([v, v], 'held_sum') AS s FROM t", 99990000},
	    {"SELECT held_sum(v) OVER (ROWS UNBOUNDED PRECEDING) AS s FROM t", 166666665000},
	    {"SELECT held_sum(v) OVER (PARTITION BY g) AS s FROM t", 99990000000},
	    {"SELECT held_sum(v) OVER (ORDER BY v ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) AS s FROM t", 99980001},
	    {"SELECT held_sum(DISTINCT v) OVER (ORDER BY v ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) AS s FROM t",
	     99980001},
	    {"SELECT held_sum(v ORDER BY v DESC) OVER (ORDER BY v ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) AS s FROM t",
	     99980001},
	    {"SELECT a + b AS s FROM t PIVOT (held_sum(v) FOR c IN (0 AS a, 1 AS b) GROUP BY g)", 49995000},
	    {"SELECT finalize(x) AS s FROM (SELECT held_sum(v) EXPORT_STATE AS x FROM t GROUP BY g)", 49995000},
	    {"SELECT finalize(combine(x, x)) AS s FROM (SELECT held_sum(v) EXPORT_STATE AS x FROM t GROUP BY g)", 99990000},
	    {"SELECT finalize(combine_aggr(x)) AS s FROM (SELECT held_sum(v) EXPORT_STATE AS x FROM t GROUP BY g)",
	     49995000}};
	for (auto &entry : queries) {
		const auto query = "SELECT sum(s) FROM (" + entry.first + ")";
		INFO(query);
		for (const bool on_init : {false, true}) {
			hold_on_init = on_init;
			auto result = con.Query(query);
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == entry.second);
			REQUIRE(held_values == 0);

			fail_on_finalize = true;
			result = con.Query(query);
			fail_on_finalize = false;
			hold_on_init = false;
			REQUIRE_FAIL(result);
			REQUIRE(held_values == 0);
		}
	}

	for (const string expression : {"finalize(x)", "finalize(combine(x, x))", "finalize(combine_aggr(x))"}) {
		idx_t failures = 0;
		for (bool failed = true; failed;) {
			imported_rows = 0;
			failing_import = failures + 1;
			auto result =
			    con.Query("SELECT " + expression + " FROM (SELECT held_sum(v) EXPORT_STATE AS x FROM t GROUP BY g)");
			failing_import = 0;
			failed = result->HasError();
			failures += failed;
			REQUIRE(held_values == 0);
		}
		REQUIRE(failures >= 5);
	}
}
