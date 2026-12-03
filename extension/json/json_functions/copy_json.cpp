#include "duckdb/function/copy_function.hpp"
#include "duckdb/common/bind_helpers.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/common/helper.hpp"
#include "json_functions.hpp"
#include "json_scan.hpp"
#include "json_transform.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/formats/copy_encoding.hpp"
#include "duckdb/formats/copy_file_writer.hpp"
#include "duckdb/formats/copy_options.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"

namespace duckdb {

//! JSON and GeoJSON share the same COPY implementation, differing only in the per-row payload expression and in
//! how the file is wrapped (a JSON array vs a GeoJSON FeatureCollection)
enum class JSONCopyToFormat { JSON, GEOJSON };

static const char *GetJSONCopyFormatName(const JSONCopyToFormat format) {
	return format == JSONCopyToFormat::GEOJSON ? "GEOJSON" : "JSON";
}

static void ThrowJSONCopyParameterException(const JSONCopyToFormat format, const Identifier &option_name) {
	throw BinderException("COPY (FORMAT %s) parameter %s expects a single argument.", GetJSONCopyFormatName(format),
	                      option_name);
}

static void ThrowJSONCopyNullException(const JSONCopyToFormat format, const Identifier &option_name) {
	throw BinderException("COPY (FORMAT %s) parameter %s cannot be NULL.", GetJSONCopyFormatName(format), option_name);
}

static void ThrowJSONCopyTypeException(const JSONCopyToFormat format, const Identifier &option_name, const Value &value,
                                       const string &expected_type) {
	throw BinderException("COPY (FORMAT %s) parameter %s expects a %s argument, but got %s.",
	                      GetJSONCopyFormatName(format), option_name, expected_type, value.type());
}

static const Value &GetSingleJSONCopyValue(const JSONCopyToFormat format, const Identifier &option_name,
                                           const vector<Value> &values) {
	if (values.size() != 1) {
		ThrowJSONCopyParameterException(format, option_name);
	}
	if (values.back().IsNull()) {
		ThrowJSONCopyNullException(format, option_name);
	}
	return values.back();
}

static string GetSingleJSONCopyString(const JSONCopyToFormat format, const Identifier &option_name,
                                      const vector<Value> &values) {
	auto &value = GetSingleJSONCopyValue(format, option_name, values);
	if (value.type().id() != LogicalTypeId::VARCHAR) {
		ThrowJSONCopyTypeException(format, option_name, value, "VARCHAR");
	}
	return StringValue::Get(value);
}

static bool GetJSONCopyBoolean(Binder &binder, const JSONCopyToFormat format, const Identifier &option_name,
                               const vector<Value> &values) {
	if (values.size() > 1) {
		throw InvalidInputException("Copy option %s did not expect a list as argument", option_name);
	}
	if (values.empty()) {
		return true;
	}
	if (values.back().IsNull()) {
		ThrowJSONCopyNullException(format, option_name);
	}
	return values.back().CastAs(binder.context, LogicalType::BOOLEAN).GetValue<bool>();
}

static unique_ptr<ParsedExpression> JSONCopyFormatExpression(unique_ptr<ParsedExpression> expr,
                                                             const Identifier &function_name, const string &format) {
	vector<unique_ptr<ParsedExpression>> args;
	args.push_back(std::move(expr));
	args.push_back(ConstantExpression::String(format));
	return make_uniq<FunctionExpression>(function_name, std::move(args));
}

static unique_ptr<ParsedExpression> JSONCopyPartitionColumnExpression(const string &partition_column,
                                                                      const string &date_format,
                                                                      const string &timestamp_format) {
	unique_ptr<ParsedExpression> result = make_uniq<ColumnRefExpression>(Identifier(partition_column));
	if (!date_format.empty()) {
		result = JSONCopyFormatExpression(std::move(result), "json_copy_strftime_if_date", date_format);
	}
	if (!timestamp_format.empty()) {
		result = JSONCopyFormatExpression(std::move(result), "json_copy_strftime_if_timestamp", timestamp_format);
	}
	result->SetAlias(Identifier(partition_column));
	return result;
}

static BoundStatement CopyToJSONPlanInternal(Binder &binder, CopyStatement &stmt, const JSONCopyToFormat format) {
	static const identifier_set_t SUPPORTED_BASE_OPTIONS {
	    "compression",      "compression_level",   "encoding",        "use_tmp_file",
	    "overwrite",        "overwrite_or_ignore", "append",          "filename_pattern",
	    "file_extension",   "per_thread_output",   "file_size_bytes", "partition_by",
	    "return_files",     "preserve_order",      "return_stats",    "write_partition_columns",
	    "write_empty_file", "hive_file_pattern"};

	auto &copy_info = *stmt.info;

	// Parse the options, creating options for the CSV writer while doing so
	string date_format;
	string timestamp_format;
	// The column-selecting GeoJSON options are three-state: unset means "use the default", NULL means "explicitly
	// none", and anything else names a column
	unique_ptr<ParsedExpression> geometry_column = ConstantExpression::FromValue(Value(LogicalType::VARCHAR));
	unique_ptr<ParsedExpression> id_column = ConstantExpression::FromValue(Value(LogicalType::VARCHAR));
	bool write_bbox = false;
	// Partition columns are kept as separate columns (instead of being packed into the JSON object), so that the
	// COPY writer can partition on them. By default they are excluded from the written JSON, matching the behavior
	// of the other formats. WRITE_PARTITION_COLUMNS keeps them inside the JSON object instead.
	vector<string> partition_columns;
	bool write_partition_columns = false;
	vector<Identifier> original_column_names;
	const auto is_geojson = format == JSONCopyToFormat::GEOJSON;
	const auto is_geojsonl = is_geojson && StringUtil::CIEquals(stmt.info->format, "geojsonl");
	// GeoJSON is wrapped in a FeatureCollection by default, but newline-delimited GeoJSON (geojsonl) and plain
	// JSON are not wrapped unless ARRAY is requested
	bool array_output = is_geojson && !is_geojsonl;
	// We insert the file extension here so it works properly with PER_THREAD_OUTPUT/FILE_SIZE_BYTES etc.
	identifier_map_t<vector<Value>> csv_copy_options {
	    {"file_extension", {is_geojsonl ? "geojsonl" : (is_geojson ? "geojson" : "json")}}};
	for (const auto &kv : copy_info.options) {
		auto &option_name = kv.first;
		auto &option_values = kv.second;
		if (option_name == "dateformat" || option_name == "date_format") {
			date_format = GetSingleJSONCopyString(format, option_name, option_values);
		} else if (option_name == "timestampformat" || option_name == "timestamp_format") {
			timestamp_format = GetSingleJSONCopyString(format, option_name, option_values);
		} else if (option_name == "array") {
			if (option_values.size() > 1) {
				ThrowJSONCopyParameterException(format, option_name);
			}
			if (!option_values.empty() && option_values.back().IsNull()) {
				ThrowJSONCopyNullException(format, option_name);
			}
			array_output =
			    option_values.empty() || BooleanValue::Get(option_values.back().DefaultCastAs(LogicalTypeId::BOOLEAN));
		} else if (is_geojson && (option_name == "geometry_column" || option_name == "id_column")) {
			// NULL explicitly unsets these, so unlike the other options a NULL value is meaningful here
			if (option_values.size() != 1) {
				ThrowJSONCopyParameterException(format, option_name);
			}
			auto &value = option_values.back();
			if (!value.IsNull() && value.type().id() != LogicalTypeId::VARCHAR) {
				ThrowJSONCopyTypeException(format, option_name, value, "VARCHAR");
			}
			// An empty string marks "explicitly none", which a column name can never be
			auto column = value.IsNull() ? Value("") : value;
			auto &target = option_name == "geometry_column" ? geometry_column : id_column;
			target = ConstantExpression::FromValue(column);
		} else if (is_geojson && option_name == "bbox") {
			write_bbox = GetJSONCopyBoolean(binder, format, option_name, option_values);
		} else if (option_name == "file_extension") {
			// Since we set the file extension above, we need to override it
			csv_copy_options["file_extension"] = {GetSingleJSONCopyString(format, option_name, option_values)};
		} else if (option_name == "partition_by") {
			for (const auto &val : option_values) {
				if (val.IsNull()) {
					ThrowJSONCopyNullException(format, option_name);
				}
			}
			if (original_column_names.empty()) {
				auto node_copy = copy_info.select_statement->Copy();
				auto child_binder = Binder::CreateBinder(binder.context, &binder);
				auto bound = child_binder->Bind(*node_copy);
				original_column_names = bound.names;
			}
			auto converted = ConvertVectorToValue(vector<Value>(option_values));
			auto partition_indices = ParseColumnsOrdered(converted, original_column_names, option_name);
			for (auto &partition_index : partition_indices) {
				partition_columns.emplace_back(original_column_names[partition_index]);
			}
			vector<Value> csv_partition_columns;
			for (const auto &partition_column : partition_columns) {
				csv_partition_columns.push_back(partition_column);
			}
			csv_copy_options["partition_by"] = std::move(csv_partition_columns);
		} else if (option_name == "write_partition_columns") {
			// Handled below by keeping the partition columns inside the JSON object. We do not forward this to the
			// CSV writer, as that would write the (separate) partition columns as their own JSON lines.
			write_partition_columns = GetJSONCopyBoolean(binder, format, option_name, option_values);
		} else if (SUPPORTED_BASE_OPTIONS.find(option_name) != SUPPORTED_BASE_OPTIONS.end()) {
			if (!option_values.empty() && option_values.back().IsNull()) {
				ThrowJSONCopyNullException(format, option_name);
			}
			// We support these base options
			csv_copy_options.insert(kv);
		} else {
			throw BinderException("Unknown option for COPY ... TO ... (FORMAT %s): %s.", GetJSONCopyFormatName(format),
			                      SQLIdentifier(option_name));
		}
	}
	if (array_output && is_geojson) {
		csv_copy_options["prefix"] = {"{\"type\":\"FeatureCollection\",\"features\":[\n\t"};
		csv_copy_options["suffix"] = {"\n]}\n"};
		csv_copy_options["new_line"] = {",\n\t"};
	}
	if (!write_partition_columns && !partition_columns.empty() &&
	    partition_columns.size() == original_column_names.size()) {
		throw NotImplementedException("No column to write as all columns are specified as partition columns. "
		                              "WRITE_PARTITION_COLUMNS option can be used to write partition columns.");
	}

	// Run the following query to convert everything into a single JSON column, then invoke the CSV writer
	// SELECT TO_JSON(STRUCT_PACK(*COLUMNS(*))) FROM <source>

	auto inner_select_stmt = make_uniq<SelectStatement>();
	inner_select_stmt->node = std::move(copy_info.select_statement);

	auto source_ref = make_uniq<SubqueryRef>(std::move(inner_select_stmt));

	// Build outer: SELECT TO_JSON(STRUCT_PACK(*COLUMNS(*))) FROM <source_ref>
	copy_info.select_statement = make_uniq_base<QueryNode, SelectNode>();
	auto &select_node = copy_info.select_statement->Cast<SelectNode>();
	select_node.from_table = std::move(source_ref);

	auto columns_star = make_uniq<StarExpression>();
	columns_star->IsColumnsMutable() = true;
	if (!write_partition_columns) {
		// Exclude the partition columns from the JSON object - they are kept as separate columns below
		for (const auto &partition_column : partition_columns) {
			columns_star->ExcludeListMutable().insert(QualifiedColumnName(Identifier(partition_column)));
		}
	}
	auto unpack = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_UNPACK);
	unpack->GetChildrenMutable().push_back(std::move(columns_star));

	vector<unique_ptr<ParsedExpression>> struct_pack_args;
	struct_pack_args.push_back(std::move(unpack));
	auto struct_pack = make_uniq<FunctionExpression>("struct_pack", std::move(struct_pack_args));

	if (is_geojson) {
		// Unlike to_json, the GeoJSON writer takes the formats as regular arguments, so it needs no post-bind fixup
		vector<unique_ptr<ParsedExpression>> geojson_args;
		geojson_args.push_back(std::move(struct_pack));
		geojson_args.push_back(
		    ConstantExpression::FromValue(date_format.empty() ? Value(LogicalType::VARCHAR) : Value(date_format)));
		geojson_args.push_back(ConstantExpression::FromValue(timestamp_format.empty() ? Value(LogicalType::VARCHAR)
		                                                                              : Value(timestamp_format)));
		geojson_args.push_back(std::move(geometry_column));
		geojson_args.push_back(std::move(id_column));
		geojson_args.push_back(ConstantExpression::Boolean(write_bbox));
		select_node.select_list.push_back(
		    make_uniq<FunctionExpression>("__internal_json_copy_to_geojson", std::move(geojson_args)));
	} else {
		select_node.select_list.push_back(std::move(struct_pack));
	}

	// Keep the partition columns as separate columns so the COPY writer can partition on them. The writer routes rows
	// into the right files based on these columns but does not write them to disk (WRITE_PARTITION_COLUMNS is handled
	// above by keeping the columns inside the JSON object instead).
	for (const auto &partition_column : partition_columns) {
		select_node.select_list.push_back(
		    JSONCopyPartitionColumnExpression(partition_column, date_format, timestamp_format));
	}

	if (!is_geojson) {
		csv_copy_options["array"] = {Value::BOOLEAN(array_output)};
		if (!date_format.empty()) {
			csv_copy_options["dateformat"] = {Value(date_format)};
		}
		if (!timestamp_format.empty()) {
			csv_copy_options["timestampformat"] = {Value(timestamp_format)};
		}
		copy_info.options = std::move(csv_copy_options);
		identifier_map_t<CopyOption> known_options;
		Binder::AddGenericCopyOptions(known_options);
		known_options["array"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
		known_options["dateformat"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
		known_options["timestampformat"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
		known_options["compression"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
		known_options["compression_level"] = CopyOption(LogicalType::BIGINT, CopyOptionMode::WRITE_ONLY);
		known_options["encoding"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
		binder.CheckCopyOptions(known_options, copy_info);
		auto rows_function = JSONFunctions::GetJSONCopyFunction();
		rows_function.plan = nullptr;
		return binder.BindCopyTo(stmt, rows_function, CopyToType::COPY_TO_FILE);
	}

	copy_info.format = "csv";
	copy_info.options = std::move(csv_copy_options);
	copy_info.options["quote"] = {""};
	copy_info.options["escape"] = {""};
	copy_info.options["delimiter"] = {"\n"};
	copy_info.options["header"] = {{0}};
	return binder.Bind(stmt);
}

static BoundStatement CopyToJSONPlan(Binder &binder, CopyStatement &stmt) {
	return CopyToJSONPlanInternal(binder, stmt, JSONCopyToFormat::JSON);
}

static BoundStatement CopyToGeoJSONPlan(Binder &binder, CopyStatement &stmt) {
	return CopyToJSONPlanInternal(binder, stmt, JSONCopyToFormat::GEOJSON);
}

//! COPY ... FROM reads through the multi-file wrapper around read_single_json_file. COPY takes its columns from
//! the target table, so the reader binds every file against those columns instead of auto-detecting a schema
static void SetJSONCopyFromFunction(CopyFunction &function, Identifier name) {
	function.copy_from_bind = TableFunctionMultiFileWrapper::MultiFileBindCopy;
	function.copy_from_function = JSONFunctions::GetJSONTableFunction(
	    std::move(name), make_shared_ptr<JSONScanInfo>(JSONScanType::READ_JSON, JSONFormat::AUTO_DETECT,
	                                                   JSONRecordType::RECORDS, false));
}

namespace {

static constexpr idx_t JSON_COPY_BUFFER_BYTES = idx_t(4) << 20;
static constexpr const char *JSON_ARRAY_PREFIX = "[\n\t";
static constexpr const char *JSON_ARRAY_SUFFIX = "\n]\n";
static constexpr const char *JSON_ARRAY_SEPARATOR = ",\n\t";
static constexpr const char *JSON_LINE_SEPARATOR = "\n";

struct JSONCopyBindData : public TableFunctionData {
	unique_ptr<FunctionData> formats;
	bool array = false;
	FileCompressionType compression = FileCompressionType::AUTO_DETECT;
	optional<int64_t> compression_level;
	std::optional<TextEncoding> encoding;

	std::string_view Separator() const {
		return array ? JSON_ARRAY_SEPARATOR : JSON_LINE_SEPARATOR;
	}

	string Encode(std::string_view text) const {
		if (!encoding) {
			return string(text);
		}
		string encoded;
		CopyEncoder encoder(*encoding);
		encoder.Encode(text, encoded);
		return encoded;
	}
};

struct JSONCopyLocalState : public LocalFunctionData {
	explicit JSONCopyLocalState(ClientContext &context) : json(context) {
	}

	JSONFunctionLocalState json;
	string buffer;
	string encoded;
	unique_ptr<PieceCompressor> compressor;
	unique_ptr<CompressedPiece> piece;
};

struct JSONCopyGlobalState : public GlobalFunctionData {
	JSONCopyGlobalState(ClientContext &context, const string &file_path, const JSONCopyBindData &bind_data)
	    : file(context, file_path, bind_data.compression, bind_data.Encode(bind_data.Separator()),
	           bind_data.compression_level) {
	}

	void WriteFrame(const JSONCopyBindData &bind_data, std::string_view text) {
		const auto frame = bind_data.Encode(text);
		file.WriteFrame(const_data_ptr_cast(frame.data()), frame.size());
	}

	CopyFileWriter file;
	atomic<bool> wrote_rows {false};
	mutex local_states_lock;
	vector<unique_ptr<JSONCopyLocalState>> local_states;
};

struct JSONCopyBatchData : public PreparedBatchData {
	explicit JSONCopyBatchData(unique_ptr<JSONCopyLocalState> local_state_p) : local_state(std::move(local_state_p)) {
	}

	unique_ptr<JSONCopyLocalState> local_state;
};

std::string_view BufferedRows(const JSONCopyBindData &bind_data, JSONCopyLocalState &lstate) {
	const auto separator = bind_data.Separator().size();
	const std::string_view rows(lstate.buffer.data() + separator, lstate.buffer.size() - separator);
	if (!bind_data.encoding) {
		return rows;
	}
	lstate.encoded.clear();
	CopyEncoder encoder(*bind_data.encoding);
	encoder.Encode(rows, lstate.encoded);
	return lstate.encoded;
}

void WriteBufferedRows(const JSONCopyBindData &bind_data, JSONCopyGlobalState &gstate, JSONCopyLocalState &lstate) {
	if (lstate.piece) {
		gstate.file.WriteRows(std::move(lstate.piece));
		gstate.wrote_rows = true;
	}
	if (lstate.buffer.empty()) {
		return;
	}
	const auto rows = BufferedRows(bind_data, lstate);
	gstate.file.WriteRows(const_data_ptr_cast(rows.data()), rows.size(), lstate.compressor);
	gstate.wrote_rows = true;
	lstate.buffer.clear();
}

void EncodeRows(ClientContext &context, const JSONCopyBindData &bind_data, JSONCopyLocalState &lstate,
                DataChunk &input) {
	input.data[0].Flatten(input.size());
	JSONFunctions::WriteJSONCopyRows(context, *bind_data.formats, lstate.json, input.data[0], input.size(),
	                                 bind_data.Separator(), lstate.buffer);
}

unique_ptr<FunctionData> JSONCopyBind(ClientContext &context, CopyFunctionBindInput &input,
                                      const vector<Identifier> &names, const vector<LogicalType> &sql_types) {
	if (sql_types.size() != 1 || sql_types[0].id() != LogicalTypeId::STRUCT) {
		throw InternalException("COPY (FORMAT JSON) expects one STRUCT payload column");
	}
	auto result = make_uniq<JSONCopyBindData>();
	string date_format;
	string timestamp_format;
	identifier_map_t<vector<Value>> file_options;
	for (auto &[name, values] : input.info.options) {
		if (name == "array") {
			result->array = BooleanValue::Get(values[0]);
		} else if (name == "dateformat") {
			date_format = StringValue::Get(values[0]);
		} else if (name == "timestampformat") {
			timestamp_format = StringValue::Get(values[0]);
		} else if (name == "compression" || name == "compression_level" || name == "encoding") {
			file_options[name] = values;
		} else {
			throw InternalException("Unexpected COPY (FORMAT JSON) option %s", name);
		}
	}
	const auto options = ParseCopyFormatOptions(CopyFormat::CSV, false, file_options);
	result->compression = options.compression;
	result->compression_level = options.compression_level;
	result->encoding = CopyOutputEncoding(options.encoding);
	result->formats = JSONFunctions::BindJSONCopyFormats(context, date_format, timestamp_format);
	AppendCompressionExtension(input.file_extension, result->compression);
	return std::move(result);
}

vector<unique_ptr<Expression>> JSONCopySelect(CopyToSelectInput &input) {
	vector<unique_ptr<Expression>> result;
	auto &payload = input.select_list[0];
	const auto &type = payload->GetReturnType();
	auto json_type = JSONFunctions::GetJSONCopyPayloadType(input.context, type);
	if (json_type == type) {
		return result;
	}
	auto alias = payload->GetAlias();
	payload = BoundCastExpression::AddCastToType(input.context, std::move(payload), json_type);
	payload->SetAlias(std::move(alias));
	for (auto &expression : input.select_list) {
		result.push_back(std::move(expression));
	}
	return result;
}

unique_ptr<GlobalFunctionData> JSONCopyInitializeGlobal(ClientContext &context, FunctionData &bind_data_p,
                                                        const string &file_path) {
	auto &bind_data = bind_data_p.Cast<JSONCopyBindData>();
	auto result = make_uniq<JSONCopyGlobalState>(context, file_path, bind_data);
	if (bind_data.array) {
		result->WriteFrame(bind_data, JSON_ARRAY_PREFIX);
	}
	return std::move(result);
}

unique_ptr<LocalFunctionData> JSONCopyInitializeLocal(ExecutionContext &context, FunctionData &) {
	return make_uniq<JSONCopyLocalState>(context.client);
}

void JSONCopySink(ExecutionContext &context, FunctionData &bind_data_p, GlobalFunctionData &gstate_p,
                  LocalFunctionData &lstate_p, DataChunk &input) {
	auto &bind_data = bind_data_p.Cast<JSONCopyBindData>();
	auto &lstate = lstate_p.Cast<JSONCopyLocalState>();
	EncodeRows(context.client, bind_data, lstate, input);
	if (lstate.buffer.size() >= JSON_COPY_BUFFER_BYTES) {
		WriteBufferedRows(bind_data, gstate_p.Cast<JSONCopyGlobalState>(), lstate);
	}
}

void JSONCopyCombine(ExecutionContext &, FunctionData &bind_data_p, GlobalFunctionData &gstate_p,
                     LocalFunctionData &lstate_p) {
	WriteBufferedRows(bind_data_p.Cast<JSONCopyBindData>(), gstate_p.Cast<JSONCopyGlobalState>(),
	                  lstate_p.Cast<JSONCopyLocalState>());
}

void JSONCopyFinalize(ClientContext &, FunctionData &bind_data_p, GlobalFunctionData &gstate_p) {
	auto &bind_data = bind_data_p.Cast<JSONCopyBindData>();
	auto &gstate = gstate_p.Cast<JSONCopyGlobalState>();
	if (bind_data.array) {
		gstate.WriteFrame(bind_data, JSON_ARRAY_SUFFIX);
	} else if (gstate.wrote_rows) {
		gstate.WriteFrame(bind_data, JSON_LINE_SEPARATOR);
	}
	gstate.file.Close();
}

unique_ptr<PreparedBatchData> JSONCopyPrepareBatch(ClientContext &context, FunctionData &bind_data_p,
                                                   GlobalFunctionData &gstate_p,
                                                   unique_ptr<ColumnDataCollection> collection) {
	auto &bind_data = bind_data_p.Cast<JSONCopyBindData>();
	auto &gstate = gstate_p.Cast<JSONCopyGlobalState>();
	unique_ptr<JSONCopyLocalState> lstate;
	{
		lock_guard<mutex> guard(gstate.local_states_lock);
		if (!gstate.local_states.empty()) {
			lstate = std::move(gstate.local_states.back());
			gstate.local_states.pop_back();
		}
	}
	if (!lstate) {
		lstate = make_uniq<JSONCopyLocalState>(context);
	}
	for (auto &chunk : collection->Chunks()) {
		EncodeRows(context, bind_data, *lstate, chunk);
	}
	if (gstate.file.Pieced() && !lstate->buffer.empty()) {
		const auto rows = BufferedRows(bind_data, *lstate);
		const std::span<const data_t> bytes(const_data_ptr_cast(rows.data()), rows.size());
		lstate->piece = gstate.file.Compress({&bytes, 1}, lstate->compressor);
		lstate->buffer.clear();
	}
	return make_uniq<JSONCopyBatchData>(std::move(lstate));
}

void JSONCopyFlushBatch(ClientContext &, FunctionData &bind_data_p, GlobalFunctionData &gstate_p,
                        PreparedBatchData &batch_p) {
	auto &gstate = gstate_p.Cast<JSONCopyGlobalState>();
	auto &batch = batch_p.Cast<JSONCopyBatchData>();
	WriteBufferedRows(bind_data_p.Cast<JSONCopyBindData>(), gstate, *batch.local_state);
	lock_guard<mutex> guard(gstate.local_states_lock);
	gstate.local_states.push_back(std::move(batch.local_state));
}

idx_t JSONCopyFileSizeBytes(GlobalFunctionData &gstate) {
	return gstate.Cast<JSONCopyGlobalState>().file.FileSize();
}

} // namespace

CopyFunction JSONFunctions::GetGeoJSONCopyFunction() {
	CopyFunction function("geojson");
	function.extension = "geojson";

	function.plan = CopyToGeoJSONPlan;

	SetJSONCopyFromFunction(function, "read_json");

	return function;
}

CopyFunction JSONFunctions::GetJSONCopyFunction() {
	CopyFunction function("json");
	function.extension = "json";

	function.plan = CopyToJSONPlan;
	function.copy_to_bind = JSONCopyBind;
	function.copy_to_select = JSONCopySelect;
	function.copy_to_initialize_global = JSONCopyInitializeGlobal;
	function.copy_to_initialize_local = JSONCopyInitializeLocal;
	function.copy_to_sink = JSONCopySink;
	function.copy_to_combine = JSONCopyCombine;
	function.copy_to_finalize = JSONCopyFinalize;
	function.execution_mode = CopyFunction::ParallelUnlessOrdered;
	function.prepare_batch = JSONCopyPrepareBatch;
	function.flush_batch = JSONCopyFlushBatch;
	function.file_size_bytes = JSONCopyFileSizeBytes;
	function.parallel_sink = true;
	SetJSONCopyFromFunction(function, "read_json");

	return function;
}

} // namespace duckdb
