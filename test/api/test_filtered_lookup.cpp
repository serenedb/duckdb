#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

using namespace duckdb;

static void CheckFilteredLookups(Connection &con, const string &scan, const string &filter,
                                 const vector<vector<idx_t>> &requests) {
	auto &context = *con.context;
	auto result = con.Query("SELECT file_index, file_row_number, " + filter + ", * FROM " + scan +
	                        " ORDER BY file_index, file_row_number");
	REQUIRE_NO_FAIL(*result);
	const auto &names = result->GetNames();
	const auto expected = result->Collection().GetRows();

	con.BeginTransaction();
	auto plan = TestExtractPlan(con, "SELECT * FROM " + scan + " WHERE " + filter);
	auto op = plan.get();
	while (op->type != LogicalOperatorType::LOGICAL_GET) {
		REQUIRE(op->type == LogicalOperatorType::LOGICAL_PROJECTION);
		op = op->children[0].get();
	}
	auto &get = op->Cast<LogicalGet>();
	REQUIRE(get.table_filters.HasFilters());
	vector<LogicalType> types;
	vector<idx_t> positions;
	for (auto &column : get.GetColumnIds()) {
		types.push_back(get.GetColumnType(column));
		const auto name = std::find(names.begin() + 3, names.end(), get.GetColumnName(column));
		REQUIRE(name != names.end());
		positions.push_back(NumericCast<idx_t>(name - names.begin()));
	}
	REQUIRE(types.size() == names.size() - 3);

	auto lookup = get.function.get_lookup_function(context, get);
	TableFunctionInitInput init(get.bind_data.get(), get.GetColumnIds(), {}, &get.table_filters);
	ThreadContext thread(context);
	ExecutionContext execution(context, thread, nullptr);
	auto global_state = lookup.init_global(context, init);
	auto local_state = lookup.init_local(execution, init, global_state.get());
	DataChunk keys;
	keys.Initialize(context, {LogicalType::UBIGINT, LogicalType::BIGINT});
	DataChunk found;
	found.Initialize(context, types);
	for (const auto &rows : requests) {
		keys.Reset();
		for (auto row : rows) {
			keys.data[0].Append(expected.GetValue(0, row));
			keys.data[1].Append(expected.GetValue(1, row));
		}
		keys.CheckCardinality(rows.size());
		vector<idx_t> survivors(rows.size());
		found.Reset();
		TableFunctionInput input(get.bind_data.get(), local_state.get(), global_state.get());
		input.pk_survivors = std::span<idx_t>(survivors.data(), survivors.size());
		lookup.in_out_function(execution, input, keys, found);

		vector<bool> seen(rows.size(), false);
		for (idx_t r = 0; r < found.size(); r++) {
			REQUIRE(survivors[r] < rows.size());
			REQUIRE(!seen[survivors[r]]);
			seen[survivors[r]] = true;
			for (idx_t c = 0; c < positions.size(); c++) {
				CAPTURE(names[positions[c]].GetIdentifierName());
				REQUIRE(
				    Value::NotDistinctFrom(found.GetValue(c, r), expected.GetValue(positions[c], rows[survivors[r]])));
			}
		}
		for (idx_t i = 0; i < rows.size(); i++) {
			CAPTURE(rows[i]);
			REQUIRE(seen[i] == BooleanValue::Get(expected.GetValue(2, rows[i])));
		}
	}
	con.Rollback();
}

TEST_CASE("Lookups with filters find the rows they ask for and the filters keep", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE src AS SELECT i AS k, i * 3 AS v, 'v' || i AS s FROM range(20000) t(i)"));
	const vector<vector<idx_t>> requests {
	    {16000, 100, 2999, 3000, 3500, 4096, 4999, 5000}, {4998, 3001}, {10, 19999}, {4095, 4096, 4097}};
	for (const string format : {"csv", "json", "parquet", "arrow", "avro"}) {
		CAPTURE(format);
		if (format != "csv" && !db.ExtensionIsLoaded(format)) {
			continue;
		}
		const auto path = TestCreatePath("filtered_lookup." + format);
		REQUIRE_NO_FAIL(con.Query("COPY src TO '" + path + "' (FORMAT " + format + ")"));
		for (const string filter : {"k BETWEEN 3000 AND 4999", "s >= 'v3'", "k > 3000 AND v < 12290 AND s >= 'v35'"}) {
			CAPTURE(filter);
			CheckFilteredLookups(con, "read_" + format + "('" + path + "')", filter, requests);
		}
	}
	if (db.ExtensionIsLoaded("markdown")) {
		const auto path = TestCreatePath("filtered_lookup.md");
		REQUIRE_NO_FAIL(
		    con.Query("COPY (SELECT 1 + k % 3 AS level, 'Section ' || k AS title, s AS content FROM src) TO '" + path +
		              "' (FORMAT markdown, MARKDOWN_MODE 'document')"));
		for (const string filter : {"level = 2", "title >= 'Section 3'", "level > 1 AND content < 'v4096'"}) {
			CAPTURE(filter);
			CheckFilteredLookups(con, "read_markdown_sections('" + path + "', content_as_varchar := true)", filter,
			                     requests);
		}
	}
}

TEST_CASE("Filtered lookups in a Parquet file with a page index find the rows they ask for", "[api][parquet]") {
	DuckDB db(nullptr);
	if (STANDARD_VECTOR_SIZE != 2048 || !db.ExtensionIsLoaded("parquet")) {
		return;
	}
	Connection con(db);
	const auto path = TestCreatePath("filtered_lookup_pages.parquet");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT i AS k, i * 3 AS v, 'v' || i AS s FROM range(100000) t(i)) TO '" + path +
	                          "' (DATA_PAGE_SIZE_LIMIT 4096, WRITE_PAGE_INDEX true)"));
	for (const string use_page_index : {"true", "false"}) {
		CAPTURE(use_page_index);
		REQUIRE_NO_FAIL(con.Query("SET parquet_use_page_index = " + use_page_index));
		CheckFilteredLookups(
		    con, "read_parquet('" + path + "')", "k BETWEEN 3000 AND 4999",
		    {{60000, 100, 2999, 3000, 3500, 4096, 4999, 5000}, {4998, 3001}, {10, 99999}, {4095, 4096, 4097}});
	}
}
