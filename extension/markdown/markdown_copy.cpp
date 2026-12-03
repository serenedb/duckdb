#include "markdown_copy.hpp"
#include "md_block_vocabulary.hpp"
#include "md_block_functions.hpp"
#include "markdown_types.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"

namespace duckdb {

using Vocab = MdBlockVocabulary;

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

void MarkdownCopyFunction::Register(ExtensionLoader &loader) {
	CopyFunction func("markdown");
	func.extension = "md";

	func.copy_to_bind = Bind;
	func.copy_to_initialize_global = InitializeGlobal;
	func.copy_to_initialize_local = InitializeLocal;
	func.copy_to_sink = Sink;
	func.copy_to_combine = Combine;
	func.copy_to_finalize = Finalize;
	func.copy_options = CopyOptions;
	func.execution_mode = ExecutionMode;
	func.prepare_batch = PrepareBatch;
	func.flush_batch = FlushBatch;
	func.parallel_sink = true;

	loader.RegisterFunction(func);
}

//===--------------------------------------------------------------------===//
// Copy Options
//===--------------------------------------------------------------------===//

void MarkdownCopyFunction::CopyOptions(ClientContext &context, CopyOptionsInput &input) {
	// Core options
	input.options["markdown_mode"] = CopyOption(LogicalType::VARCHAR);
	input.options["null_value"] = CopyOption(LogicalType::VARCHAR);
	input.options["compression"] = CopyOption(LogicalType::VARCHAR);
	input.options["compression_level"] = CopyOption(LogicalType::BIGINT);

	// Table mode options
	input.options["header"] = CopyOption(LogicalType::BOOLEAN);
	input.options["escape_pipes"] = CopyOption(LogicalType::BOOLEAN);
	input.options["escape_newlines"] = CopyOption(LogicalType::BOOLEAN);

	// Document mode options
	input.options["frontmatter"] = CopyOption(LogicalType::VARCHAR);
	input.options["content_column"] = CopyOption(LogicalType::VARCHAR);
	input.options["title_column"] = CopyOption(LogicalType::VARCHAR);
	input.options["level_column"] = CopyOption(LogicalType::VARCHAR);
	input.options["blank_lines"] = CopyOption(LogicalType::INTEGER);

	// Blocks mode options (uses md_block naming)
	input.options["kind_column"] = CopyOption(LogicalType::VARCHAR);
	input.options["element_type_column"] = CopyOption(LogicalType::VARCHAR);
	input.options["encoding_column"] = CopyOption(LogicalType::VARCHAR);
	input.options["attributes_column"] = CopyOption(LogicalType::VARCHAR);
}

//===--------------------------------------------------------------------===//
// Bind
//===--------------------------------------------------------------------===//

unique_ptr<FunctionData> MarkdownCopyFunction::Bind(ClientContext &context, CopyFunctionBindInput &input,
                                                    const vector<Identifier> &names,
                                                    const vector<LogicalType> &sql_types) {
	auto result = make_uniq<WriteMarkdownBindData>();
	auto &options = input.info.options;

	// Store schema info. Converted element-wise rather than assigned: on DuckDB
	// v2.0 `names` is a vector<Identifier>, and Identifier does not implicitly
	// convert to string -- deliberately, because it carries case-insensitive
	// comparison semantics that a silent conversion would discard.
	result->column_names.reserve(names.size());
	for (auto &name : names) {
		result->column_names.push_back(name.GetIdentifierName());
	}
	result->column_types = sql_types;

	// Parse options
	for (auto &option : options) {
		auto loption = StringUtil::Lower(option.first.GetIdentifierName());
		auto &value = option.second;

		if (loption == "markdown_mode") {
			auto mode_str = StringUtil::Lower(StringValue::Get(value[0]));
			if (mode_str == "table") {
				result->markdown_mode = WriteMarkdownBindData::MarkdownMode::TABLE;
			} else if (mode_str == "document") {
				result->markdown_mode = WriteMarkdownBindData::MarkdownMode::DOCUMENT;
			} else if (mode_str == "blocks" || mode_str == "md_block") {
				result->markdown_mode = WriteMarkdownBindData::MarkdownMode::BLOCKS;
			} else {
				throw InvalidInputException(
				    "Invalid markdown_mode: '%s'. Expected 'table', 'document', 'blocks', or 'md_block'", mode_str);
			}
		} else if (loption == "null_value") {
			result->null_value = StringValue::Get(value[0]);
		} else if (loption == "compression") {
			result->compression = FileCompressionType(StringValue::Get(value[0]));
		} else if (loption == "compression_level") {
			result->compression_level = value[0].GetValue<int64_t>();
		} else if (loption == "header") {
			result->header = BooleanValue::Get(value[0]);
		} else if (loption == "escape_pipes") {
			result->escape_pipes = BooleanValue::Get(value[0]);
		} else if (loption == "escape_newlines") {
			result->escape_newlines = BooleanValue::Get(value[0]);
		} else if (loption == "frontmatter") {
			result->frontmatter = StringValue::Get(value[0]);
		} else if (loption == "content_column") {
			result->content_column = StringValue::Get(value[0]);
		} else if (loption == "title_column") {
			result->title_column = StringValue::Get(value[0]);
		} else if (loption == "level_column") {
			result->level_column = StringValue::Get(value[0]);
		} else if (loption == "blank_lines") {
			result->blank_lines = IntegerValue::Get(value[0]);
		} else if (loption == "kind_column") {
			result->kind_column = StringValue::Get(value[0]);
		} else if (loption == "element_type_column") {
			result->element_type_column = StringValue::Get(value[0]);
		} else if (loption == "encoding_column") {
			result->encoding_column = StringValue::Get(value[0]);
		} else if (loption == "attributes_column") {
			result->attributes_column = StringValue::Get(value[0]);
		}
	}

	AppendCompressionExtension(input.file_extension, result->compression);

	// For table mode, detect alignments
	if (result->markdown_mode == WriteMarkdownBindData::MarkdownMode::TABLE) {
		for (const auto &type : sql_types) {
			result->alignments.push_back(DetectAlignment(type));
		}
	}

	// For document mode, resolve column indices
	if (result->markdown_mode == WriteMarkdownBindData::MarkdownMode::DOCUMENT) {
		for (idx_t i = 0; i < names.size(); i++) {
			auto lower_name = StringUtil::Lower(names[i].GetIdentifierName());
			if (lower_name == StringUtil::Lower(result->level_column)) {
				result->level_col_idx = i;
			} else if (lower_name == StringUtil::Lower(result->title_column)) {
				result->title_col_idx = i;
			} else if (lower_name == StringUtil::Lower(result->content_column)) {
				result->content_col_idx = i;
			}
		}

		// Validate required columns for document mode
		if (result->level_col_idx == DConstants::INVALID_INDEX) {
			throw InvalidInputException("Document mode requires a '%s' column", result->level_column);
		}
		if (result->title_col_idx == DConstants::INVALID_INDEX) {
			throw InvalidInputException("Document mode requires a '%s' column", result->title_column);
		}
		// content_column is optional - sections can have empty content
	}

	// For blocks mode, resolve column indices (uses md_block naming)
	if (result->markdown_mode == WriteMarkdownBindData::MarkdownMode::BLOCKS) {
		for (idx_t i = 0; i < names.size(); i++) {
			auto lower_name = StringUtil::Lower(names[i].GetIdentifierName());
			if (lower_name == StringUtil::Lower(result->kind_column)) {
				result->kind_col_idx = i;
			} else if (lower_name == StringUtil::Lower(result->element_type_column)) {
				result->element_type_col_idx = i;
			} else if (lower_name == StringUtil::Lower(result->content_column)) {
				result->content_col_idx = i;
			} else if (lower_name == StringUtil::Lower(result->level_column)) {
				result->level_col_idx = i;
			} else if (lower_name == StringUtil::Lower(result->encoding_column)) {
				result->encoding_col_idx = i;
			} else if (lower_name == StringUtil::Lower(result->attributes_column)) {
				result->attributes_col_idx = i;
			}
		}

		// Validate required columns for blocks mode
		if (result->element_type_col_idx == DConstants::INVALID_INDEX) {
			throw InvalidInputException("Blocks mode requires a '%s' column", result->element_type_column);
		}
		if (result->content_col_idx == DConstants::INVALID_INDEX) {
			throw InvalidInputException("Blocks mode requires a '%s' column", result->content_column);
		}
		// level, encoding, attributes are optional
	}

	return std::move(result);
}

//===--------------------------------------------------------------------===//
// Initialize Global
//===--------------------------------------------------------------------===//

unique_ptr<GlobalFunctionData> MarkdownCopyFunction::InitializeGlobal(ClientContext &context, FunctionData &bind_data_p,
                                                                      const string &file_path) {
	auto &bind_data = bind_data_p.Cast<WriteMarkdownBindData>();
	auto result = make_uniq<WriteMarkdownGlobalState>(context, file_path, bind_data);
	string head;
	if (bind_data.markdown_mode == WriteMarkdownBindData::MarkdownMode::TABLE) {
		if (bind_data.header) {
			head = RenderTableHeader(bind_data) + RenderTableSeparator(bind_data);
		}
	} else if (!bind_data.frontmatter.empty()) {
		head = RenderFrontmatter(bind_data);
	}
	result->file.WriteFrame(const_data_ptr_cast(head.data()), head.size());
	return std::move(result);
}

//===--------------------------------------------------------------------===//
// Initialize Local
//===--------------------------------------------------------------------===//

static constexpr idx_t WRITE_BUFFER_BYTES = idx_t(4) << 20;
static constexpr idx_t MAX_ESCAPED_BYTE = 4;

static inline char *CopyCell(char *out, std::string_view value) {
	memcpy(out, value.data(), value.size());
	return out + value.size();
}

static char *WriteEscapedCell(char *out, std::string_view value, const WriteMarkdownBindData &bind_data) {
	for (const char c : value) {
		if (c == '|' && bind_data.escape_pipes) {
			*out++ = '\\';
			*out++ = '|';
		} else if (c == '\n' && bind_data.escape_newlines) {
			memcpy(out, "<br>", MAX_ESCAPED_BYTE);
			out += MAX_ESCAPED_BYTE;
		} else if (c != '\r' || !bind_data.escape_newlines) {
			*out++ = c;
		}
	}
	return out;
}

static idx_t EscapedCellSize(std::string_view value, const WriteMarkdownBindData &bind_data) {
	idx_t size = 0;
	for (const char c : value) {
		if (c == '|' && bind_data.escape_pipes) {
			size += 2;
		} else if (c == '\n' && bind_data.escape_newlines) {
			size += MAX_ESCAPED_BYTE;
		} else if (c != '\r' || !bind_data.escape_newlines) {
			size++;
		}
	}
	return size;
}

static MarkdownCellKind CellKind(const LogicalType &type) {
	if (type.id() == LogicalTypeId::VARCHAR) {
		return MarkdownCellKind::TEXT;
	}
	if (ValueTextColumn::Supports(TextForm::DUCKDB_TEXT, type)) {
		return MarkdownCellKind::VALUE;
	}
	switch (type.id()) {
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return MarkdownCellKind::RAW_TEXT;
	default:
		return MarkdownCellKind::TEXT;
	}
}

static void SizeTextCells(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes) {
	auto &cell = *static_cast<MarkdownTextCell *>(const_cast<void *>(column.state));
	const auto &data = *cell.data;
	const VectorRows rows(data);
	const auto values = UnifiedVectorFormat::GetData<string_t>(data);
	cell.escaped.resize(count);
	for (idx_t row = 0; row < count; row++) {
		const auto idx = rows.Index(begin + row);
		if (!rows.Valid(idx)) {
			sizes[row] = NumericCast<uint32_t>(cell.null_text.size());
			cell.escaped[row] = false;
			continue;
		}
		const std::string_view value(values[idx].GetData(), values[idx].GetSize());
		const bool escaped = cell.check && cell.specials->In(value);
		cell.escaped[row] = escaped;
		sizes[row] = NumericCast<uint32_t>(escaped ? EscapedCellSize(value, *cell.bind_data) : value.size());
	}
}

static void WriteTextCells(const TextColumn &column, idx_t begin, idx_t count, char **cursors) {
	const auto &cell = *static_cast<const MarkdownTextCell *>(column.state);
	const auto &data = *cell.data;
	const VectorRows rows(data);
	const auto values = UnifiedVectorFormat::GetData<string_t>(data);
	const auto escaped = cell.escaped.data();
	for (idx_t row = 0; row < count; row++) {
		const auto idx = rows.Index(begin + row);
		if (!rows.Valid(idx)) {
			cursors[row] = CopyCell(cursors[row], cell.null_text);
			continue;
		}
		const std::string_view value(values[idx].GetData(), values[idx].GetSize());
		cursors[row] = escaped[row] ? WriteEscapedCell(cursors[row], value, *cell.bind_data)
		                            : CopyCell(cursors[row], value);
	}
}

unique_ptr<WriteMarkdownLocalState> MarkdownCopyFunction::CreateLocalState(const WriteMarkdownBindData &bind_data) {
	auto result = make_uniq<WriteMarkdownLocalState>();
	if (bind_data.escape_pipes) {
		result->cell_specials.Add('|');
	}
	if (bind_data.escape_newlines) {
		result->cell_specials.Add('\n');
		result->cell_specials.Add('\r');
	}
	for (const auto &type : bind_data.column_types) {
		result->cell_kinds.push_back(CellKind(type));
	}
	const auto columns = bind_data.column_types.size();
	result->cell_data.resize(columns);
	result->cell_values.resize(columns);
	result->cell_texts.resize(columns);
	result->cell_columns.resize(columns);
	result->block_type = MarkdownTypes::MdBlockType();
	const auto &null_value = bind_data.null_value;
	result->escaped_null.resize_and_overwrite(null_value.size() * MAX_ESCAPED_BYTE, [&](char *data, size_t) {
		return static_cast<size_t>(WriteEscapedCell(data, null_value, bind_data) - data);
	});
	return result;
}

unique_ptr<LocalFunctionData> MarkdownCopyFunction::InitializeLocal(ExecutionContext &context,
                                                                    FunctionData &bind_data_p) {
	return CreateLocalState(bind_data_p.Cast<WriteMarkdownBindData>());
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//

void MarkdownCopyFunction::Sink(ExecutionContext &context, FunctionData &bind_data_p, GlobalFunctionData &gstate_p,
                                LocalFunctionData &lstate_p, DataChunk &input) {
	auto &lstate = lstate_p.Cast<WriteMarkdownLocalState>();
	RenderChunk(bind_data_p.Cast<WriteMarkdownBindData>(), lstate, input);
	if (lstate.buffer.size() >= WRITE_BUFFER_BYTES) {
		WriteBuffer(gstate_p.Cast<WriteMarkdownGlobalState>(), lstate);
	}
}

void MarkdownCopyFunction::RenderChunk(const WriteMarkdownBindData &bind_data, WriteMarkdownLocalState &lstate,
                                       DataChunk &input) {
	if (bind_data.markdown_mode == WriteMarkdownBindData::MarkdownMode::TABLE) {
		// Table mode: render rows
		const auto count = input.size();
		vector<Vector> texts;
		texts.reserve(input.ColumnCount());
		ValueTextFraming framing;
		framing.null_text = lstate.escaped_null;
		for (idx_t col_idx = 0; col_idx < input.ColumnCount(); col_idx++) {
			auto &data = lstate.cell_data[col_idx];
			const auto kind = lstate.cell_kinds[col_idx];
			auto &vector = input.data[col_idx];
			if (kind == MarkdownCellKind::VALUE) {
				vector.ToUnifiedFormat(count, data);
				lstate.cell_columns[col_idx] = lstate.cell_values[col_idx].Bind(TextForm::DUCKDB_TEXT, vector.GetType(), data, framing);
				continue;
			}
			if (vector.GetType().id() == LogicalTypeId::VARCHAR) {
				vector.ToUnifiedFormat(count, data);
			} else {
				texts.emplace_back(LogicalType::VARCHAR);
				VectorOperations::DefaultCast(vector, texts.back(), count);
				texts.back().ToUnifiedFormat(count, data);
			}
			auto &cell = lstate.cell_texts[col_idx];
			cell.data = &data;
			cell.specials = &lstate.cell_specials;
			cell.bind_data = &bind_data;
			cell.null_text = lstate.escaped_null;
			cell.check = kind == MarkdownCellKind::TEXT;
			TextColumn column;
			column.size = SizeTextCells;
			column.write = WriteTextCells;
			column.state = &cell;
			lstate.cell_columns[col_idx] = column;
		}
		AppendTableRows(lstate, count);
	} else if (bind_data.markdown_mode == WriteMarkdownBindData::MarkdownMode::DOCUMENT) {
		// Document mode: render sections
		const auto count = input.size();
		Vector levels(LogicalType::INTEGER);
		Vector titles(LogicalType::VARCHAR);
		Vector contents(LogicalType::VARCHAR);
		UnifiedVectorFormat level_data;
		UnifiedVectorFormat title_data;
		UnifiedVectorFormat content_data;
		const bool has_level = bind_data.level_col_idx != DConstants::INVALID_INDEX;
		const bool has_title = bind_data.title_col_idx != DConstants::INVALID_INDEX;
		const bool has_content = bind_data.content_col_idx != DConstants::INVALID_INDEX;
		if (has_level) {
			VectorOperations::DefaultCast(input.data[bind_data.level_col_idx], levels, count);
			levels.ToUnifiedFormat(level_data);
		}
		if (has_title) {
			VectorOperations::DefaultCast(input.data[bind_data.title_col_idx], titles, count);
			titles.ToUnifiedFormat(title_data);
		}
		if (has_content) {
			VectorOperations::DefaultCast(input.data[bind_data.content_col_idx], contents, count);
			contents.ToUnifiedFormat(content_data);
		}
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			int32_t level = 1;
			if (has_level) {
				const auto idx = level_data.sel->get_index(row_idx);
				if (level_data.validity.RowIsValid(idx)) {
					level = UnifiedVectorFormat::GetData<int32_t>(level_data)[idx];
				}
			}
			string title;
			if (has_title) {
				const auto idx = title_data.sel->get_index(row_idx);
				if (title_data.validity.RowIsValid(idx)) {
					title = UnifiedVectorFormat::GetData<string_t>(title_data)[idx].GetString();
				}
			}
			string content;
			if (has_content) {
				const auto idx = content_data.sel->get_index(row_idx);
				if (content_data.validity.RowIsValid(idx)) {
					content = UnifiedVectorFormat::GetData<string_t>(content_data)[idx].GetString();
				}
			}

			lstate.buffer += RenderSection(level, title, content, bind_data);
		}
	} else {
		const auto count = input.size();
		const auto &block_type = lstate.block_type;
		const auto &attributes_type = StructType::GetChildType(block_type, Vocab::ATTRIBUTES_IDX);
		Vector kinds(LogicalType::VARCHAR);
		Vector element_types(LogicalType::VARCHAR);
		Vector contents(LogicalType::VARCHAR);
		Vector levels(LogicalType::INTEGER);
		Vector encodings(LogicalType::VARCHAR);
		Vector attributes(attributes_type);
		UnifiedVectorFormat kind_data;
		UnifiedVectorFormat element_type_data;
		UnifiedVectorFormat content_data;
		UnifiedVectorFormat level_data;
		UnifiedVectorFormat encoding_data;
		const auto load = [&](idx_t col_idx, Vector &target, UnifiedVectorFormat &data) {
			if (col_idx == DConstants::INVALID_INDEX) {
				return false;
			}
			VectorOperations::DefaultCast(input.data[col_idx], target, count);
			target.ToUnifiedFormat(data);
			return true;
		};
		const bool has_kind = load(bind_data.kind_col_idx, kinds, kind_data);
		load(bind_data.element_type_col_idx, element_types, element_type_data);
		load(bind_data.content_col_idx, contents, content_data);
		const bool has_level = load(bind_data.level_col_idx, levels, level_data);
		const bool has_encoding = load(bind_data.encoding_col_idx, encodings, encoding_data);
		UnifiedVectorFormat attribute_data;
		const bool has_attributes = load(bind_data.attributes_col_idx, attributes, attribute_data);
		const auto text = [](bool present, const UnifiedVectorFormat &data, idx_t row_idx, const char *absent) {
			if (present) {
				const auto idx = data.sel->get_index(row_idx);
				if (data.validity.RowIsValid(idx)) {
					return Value(UnifiedVectorFormat::GetData<string_t>(data)[idx].GetString());
				}
			}
			return Value(absent);
		};
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			vector<Value> fields;
			fields.reserve(Vocab::ELEMENT_ORDER_IDX + 1);
			fields.push_back(text(has_kind, kind_data, row_idx, "block"));
			fields.push_back(text(true, element_type_data, row_idx, ""));
			fields.push_back(text(true, content_data, row_idx, ""));
			Value level(LogicalType::INTEGER);
			if (has_level) {
				const auto level_idx = level_data.sel->get_index(row_idx);
				if (level_data.validity.RowIsValid(level_idx)) {
					level = Value::INTEGER(UnifiedVectorFormat::GetData<int32_t>(level_data)[level_idx]);
				}
			}
			fields.push_back(std::move(level));
			fields.push_back(text(has_encoding, encoding_data, row_idx, Vocab::ENCODING_TEXT));
			fields.push_back(has_attributes ? attributes.GetValue(row_idx) : Value(attributes_type));
			fields.push_back(Value(LogicalType::INTEGER));
			lstate.elements.push_back(Value::STRUCT(block_type, std::move(fields)));
		}
	}
}

//===--------------------------------------------------------------------===//
// Batches
//===--------------------------------------------------------------------===//

CopyFunctionExecutionMode MarkdownCopyFunction::ExecutionMode(bool preserve_insertion_order, bool supports_batch_index,
                                                              const FunctionData &bind_data) {
	if (bind_data.Cast<WriteMarkdownBindData>().markdown_mode == WriteMarkdownBindData::MarkdownMode::BLOCKS) {
		return supports_batch_index ? CopyFunctionExecutionMode::BATCH_COPY_TO_FILE
		                            : CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
	}
	return CopyFunction::ParallelUnlessOrdered(preserve_insertion_order, supports_batch_index, bind_data);
}

namespace {

struct WriteMarkdownBatchData : public PreparedBatchData {
	explicit WriteMarkdownBatchData(unique_ptr<WriteMarkdownLocalState> local_state_p)
	    : local_state(std::move(local_state_p)) {
	}

	unique_ptr<WriteMarkdownLocalState> local_state;
};

} // namespace

unique_ptr<PreparedBatchData> MarkdownCopyFunction::PrepareBatch(ClientContext &context, FunctionData &bind_data_p,
                                                                 GlobalFunctionData &gstate_p,
                                                                 unique_ptr<ColumnDataCollection> collection) {
	auto &bind_data = bind_data_p.Cast<WriteMarkdownBindData>();
	auto &gstate = gstate_p.Cast<WriteMarkdownGlobalState>();
	unique_ptr<WriteMarkdownLocalState> lstate;
	{
		lock_guard<mutex> guard(gstate.local_states_lock);
		if (!gstate.local_states.empty()) {
			lstate = std::move(gstate.local_states.back());
			gstate.local_states.pop_back();
		}
	}
	if (!lstate) {
		lstate = CreateLocalState(bind_data);
	}
	for (auto &chunk : collection->Chunks()) {
		RenderChunk(bind_data, *lstate, chunk);
	}
	if (gstate.file.Pieced() && !lstate->buffer.empty()) {
		const std::span<const data_t> rows(const_data_ptr_cast(lstate->buffer.data()), lstate->buffer.size());
		lstate->piece = gstate.file.Compress({&rows, 1}, lstate->compressor);
		lstate->buffer.clear();
	}
	return make_uniq<WriteMarkdownBatchData>(std::move(lstate));
}

void MarkdownCopyFunction::FlushBatch(ClientContext &context, FunctionData &bind_data_p, GlobalFunctionData &gstate_p,
                                      PreparedBatchData &batch_p) {
	auto &gstate = gstate_p.Cast<WriteMarkdownGlobalState>();
	auto &batch = batch_p.Cast<WriteMarkdownBatchData>();
	auto &lstate = *batch.local_state;
	for (auto &element : lstate.elements) {
		gstate.elements.push_back(std::move(element));
	}
	lstate.elements.clear();
	if (lstate.piece) {
		gstate.file.WriteRows(std::move(lstate.piece));
	}
	WriteBuffer(gstate, lstate);
	lock_guard<mutex> guard(gstate.local_states_lock);
	gstate.local_states.push_back(std::move(batch.local_state));
}

//===--------------------------------------------------------------------===//
// Combine
//===--------------------------------------------------------------------===//

void MarkdownCopyFunction::Combine(ExecutionContext &context, FunctionData &bind_data_p, GlobalFunctionData &gstate_p,
                                   LocalFunctionData &lstate_p) {
	auto &gstate = gstate_p.Cast<WriteMarkdownGlobalState>();
	auto &lstate = lstate_p.Cast<WriteMarkdownLocalState>();

	if (!lstate.elements.empty()) {
		// ONE renderer for md_blocks, shared with md_blocks_to_md. This path
		// used to have its own row-at-a-time walk, which could not absorb inline
		// runs and rendered `# H` + empty paragraph + inlines with two spurious
		// blank lines between heading and body.
		JSONTreeParser parser;
		lstate.buffer += MdBlockFunctions::RenderMdBlocksToMarkdown(
		    parser, Value::LIST(lstate.block_type, std::move(lstate.elements)));
		lstate.elements.clear();
	}

	WriteBuffer(gstate, lstate);
}

void MarkdownCopyFunction::WriteBuffer(WriteMarkdownGlobalState &gstate, WriteMarkdownLocalState &lstate) {
	if (lstate.buffer.empty()) {
		return;
	}
	gstate.file.WriteRows(const_data_ptr_cast(lstate.buffer.data()), lstate.buffer.size(), lstate.compressor);
	lstate.buffer.clear();
}

//===--------------------------------------------------------------------===//
// Finalize
//===--------------------------------------------------------------------===//

void MarkdownCopyFunction::Finalize(ClientContext &context, FunctionData &bind_data_p, GlobalFunctionData &gstate_p) {
	auto &gstate = gstate_p.Cast<WriteMarkdownGlobalState>();
	if (!gstate.elements.empty()) {
		JSONTreeParser parser;
		const auto text = MdBlockFunctions::RenderMdBlocksToMarkdown(
		    parser, Value::LIST(MarkdownTypes::MdBlockType(), std::move(gstate.elements)));
		gstate.file.WriteRows(const_data_ptr_cast(text.data()), text.size());
	}
	gstate.file.Close();
}

//===--------------------------------------------------------------------===//
// Table Mode Helpers
//===--------------------------------------------------------------------===//

string MarkdownCopyFunction::DetectAlignment(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
		return "right";
	case LogicalTypeId::BOOLEAN:
		return "center";
	default:
		return "left";
	}
}

string MarkdownCopyFunction::RenderTableHeader(const WriteMarkdownBindData &bind_data) {
	string result = "|";
	for (const auto &name : bind_data.column_names) {
		result += " " + name + " |";
	}
	result += "\n";
	return result;
}

string MarkdownCopyFunction::RenderTableSeparator(const WriteMarkdownBindData &bind_data) {
	string result = "|";
	for (const auto &alignment : bind_data.alignments) {
		if (alignment == "right") {
			result += "---:|";
		} else if (alignment == "center") {
			result += ":---:|";
		} else {
			result += "---|";
		}
	}
	result += "\n";
	return result;
}

void MarkdownCopyFunction::AppendTableRows(WriteMarkdownLocalState &lstate, idx_t count) {
	TextRowShape shape;
	shape.before = "| ";
	shape.delimiter = " | ";
	shape.after = " |\n";
	lstate.rows.Measure(lstate.cell_columns, 0, count, shape);
	idx_t total = 0;
	for (idx_t row = 0; row < count; row++) {
		total += lstate.rows.RowSize(row);
	}
	const auto old_size = lstate.buffer.size();
	lstate.buffer.resize_and_overwrite(old_size + total, [&](char *data, size_t) {
		return old_size + lstate.rows.Write(lstate.cell_columns, shape, 0, count, data + old_size);
	});
}

//===--------------------------------------------------------------------===//
// Document Mode Helpers
//===--------------------------------------------------------------------===//

string MarkdownCopyFunction::RenderFrontmatter(const WriteMarkdownBindData &bind_data) {
	if (bind_data.frontmatter.empty()) {
		return "";
	}
	return "---\n" + bind_data.frontmatter + "\n---\n\n";
}

string MarkdownCopyFunction::RenderSection(int32_t level, const string &title, const string &content,
                                           const WriteMarkdownBindData &bind_data) {
	string result;

	// Level 0 is treated as frontmatter content (if frontmatter option not set)
	if (level == 0) {
		// Level 0 sections output raw content (typically YAML frontmatter)
		if (!content.empty()) {
			result = "---\n" + content + "\n---\n\n";
		}
		return result;
	}

	// Regular heading (level 1-6)
	if (level > 0 && level <= 6 && !title.empty()) {
		result = string(level, '#') + " " + title + "\n";
	}

	// Content
	if (!content.empty()) {
		result += "\n" + content + "\n";
	}

	// Blank lines between sections
	for (int32_t i = 0; i < bind_data.blank_lines; i++) {
		result += "\n";
	}

	return result;
}

// The blocks-mode renderer that lived here -- RenderInlineElement,
// RenderBlockElement and RenderElement, ~340 lines -- is GONE. It was a second
// implementation of md_block rendering, and it had drifted: rendering one
// element at a time, it could not absorb a block's inline run, so a paragraph
// with NULL content and its inline children came out as separate blocks with
// spurious blank lines between them. Sink now rebuilds the md_block and
// Combine calls MdBlockFunctions::RenderMdBlocksToMarkdown -- the same
// renderer md_blocks_to_md uses.
//
// Worth recording what deleting it FOUND: routing this path through the shared
// renderer immediately failed a test this path had always passed, because the
// shared renderer deleted the inline run after an `hr`. Two renderers meant each
// bug was invisible to the tests that would have caught it in the other.

} // namespace duckdb
