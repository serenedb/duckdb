#include "file_scanner/arrow_file_scan.hpp"

#include "duckdb/common/multi_file/multi_file_reader.hpp"

namespace duckdb {
namespace ext_arrow {

namespace {

struct ReadArrowFileData final : public TableFunctionData {
	shared_ptr<ArrowFile> TakeFile() const {
		lock_guard<mutex> guard(file_lock);
		return std::move(file);
	}

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<ReadArrowFileData>();
		result->path = path;
		result->estimated_rows = estimated_rows;
		result->has_footer = has_footer;
		return std::move(result);
	}

	bool Equals(const FunctionData &other) const override {
		return path.path == other.Cast<ReadArrowFileData>().path.path;
	}

	OpenFileInfo path;
	idx_t estimated_rows = 0;
	bool has_footer = false;
	mutable mutex file_lock;
	mutable shared_ptr<ArrowFile> file;
};

struct ReadArrowFileGlobalState final : public GlobalTableFunctionState {
	explicit ReadArrowFileGlobalState(shared_ptr<ArrowFile> file_p) : file(std::move(file_p)) {
	}

	idx_t MaxThreads() const override {
		return file->ClaimCount();
	}

	shared_ptr<ArrowFile> file;
};

unique_ptr<FunctionData> ReadArrowFileBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &file_input = TableFunctionFileBindInput::Get(input);
	auto result = make_uniq<ReadArrowFileData>();
	result->path = TableFunctionFileBindInput::GetFile(input);
	shared_ptr<ArrowFile> file;
	if (file_input.file_bind_data) {
		file = file_input.file_bind_data->Cast<ReadArrowFileData>().TakeFile();
	}
	if (!file) {
		file = make_shared_ptr<ArrowFile>(context, result->path);
	}
	for (auto &name : file->GetNames()) {
		names.emplace_back(name);
	}
	return_types = file->GetTypes();
	result->estimated_rows = file->EstimatedRowCount();
	result->has_footer = file->HasFooter();
	result->file = std::move(file);
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> ReadArrowFileInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<ReadArrowFileData>();
	auto file = data.TakeFile();
	if (!file) {
		file = make_shared_ptr<ArrowFile>(context, data.path);
	}
	file->InitializeScan(input);
	return make_uniq<ReadArrowFileGlobalState>(std::move(file));
}

unique_ptr<LocalTableFunctionState> ReadArrowFileInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                           GlobalTableFunctionState *) {
	return make_uniq<ArrowFileLocalState>();
}

ArrowFile &FileOf(TableFunctionInput &input) {
	return *input.global_state->Cast<ReadArrowFileGlobalState>().file;
}

bool ReadArrowFileClaim(ClientContext &, TableFunctionInput &input) {
	return FileOf(input).Claim(input.local_state->Cast<ArrowFileLocalState>());
}

AsyncResult ReadArrowFileScheduleIO(ClientContext &context, TableFunctionInput &input) {
	auto &file = FileOf(input);
	auto &lstate = input.local_state->Cast<ArrowFileLocalState>();
	if (!lstate.prepared) {
		file.PrepareScan(context, lstate);
	}
	return file.ScheduleIO(lstate);
}

void ReadArrowFileScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	FileOf(input).Scan(context, input.local_state->Cast<ArrowFileLocalState>(), input.filter_order, output);
}

void ReadArrowFileLookup(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	FileOf(input).Lookup(context, input.local_state->Cast<ArrowFileLocalState>(), input.filter_order, input.pk_lookups,
	                     input.pk_survivors, output);
}

} // namespace

TableFunction ReadArrowSingleFileFunction() {
	TableFunction function("read_single_arrow_file",
	                       FunctionSignature().AddPositionalOnly("path", LogicalType::VARCHAR), ReadArrowFileScan,
	                       ReadArrowFileBind, ReadArrowFileInitGlobal, ReadArrowFileInitLocal);
	function.projection_pushdown = true;
	function.filter_pushdown = true;
	function.filter_prune = true;
	function.get_virtual_columns = [](ClientContext &, optional_ptr<FunctionData>) {
		virtual_column_map_t result;
		result.emplace(MultiFileReader::COLUMN_IDENTIFIER_FILE_ROW_NUMBER,
		               TableColumn("file_row_number", LogicalType::BIGINT));
		return result;
	};
	function.table_scan_progress = [](ClientContext &, const FunctionData *, const GlobalTableFunctionState *state) {
		return state ? state->Cast<ReadArrowFileGlobalState>().file->Progress() : 0.0;
	};
	function.cardinality = [](ClientContext &, const FunctionData *bind_data) {
		const auto rows = bind_data->Cast<ReadArrowFileData>().estimated_rows;
		return rows == 0 ? make_uniq<NodeStatistics>() : make_uniq<NodeStatistics>(rows);
	};
	return function;
}

TableFunctionMultiFileSettings ReadArrowMultiFileSettings() {
	TableFunctionMultiFileSettings settings;
	settings.reader_type = "ARROW";
	settings.claim_batch = ReadArrowFileClaim;
	settings.schedule_io = ReadArrowFileScheduleIO;
	settings.supports_read_ahead = [](optional_ptr<const FunctionData>) {
		return true;
	};
	settings.lookup = ReadArrowFileLookup;
	settings.supports_lookup = [](optional_ptr<const FunctionData> bind_data) {
		return bind_data && bind_data->Cast<ReadArrowFileData>().has_footer;
	};
	settings.row_id_names = {"file_index", "file_row_number"};
	return settings;
}

} // namespace ext_arrow
} // namespace duckdb
