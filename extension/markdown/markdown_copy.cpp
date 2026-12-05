#include "markdown_copy.hpp"
#include "markdown_utils.hpp"
#include "md_block_vocabulary.hpp"
#include "md_block_functions.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/formats/copy_options.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {

using Vocab = MdBlockVocabulary;

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

void MarkdownCopyFunction::Register(ExtensionLoader &loader) {
	CopyFunction func("markdown");
	func.extension = "md";

	func.copy_to_bind = Bind;
	func.copy_options = CopyOptions;
	SetCopyRowsCallbacks(func);
	func.execution_mode = ExecutionMode;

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
	auto compression = ParseFileCompressionOptions(context, options);
	result->compression = std::move(compression.file);
	result->compression_level = compression.level;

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
		} else if (loption == "header") {
			result->header = CopyOptionBool(value, option.first);
		} else if (loption == "escape_pipes") {
			result->escape_pipes = CopyOptionBool(value, option.first);
		} else if (loption == "escape_newlines") {
			result->escape_newlines = CopyOptionBool(value, option.first);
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

	auto &expressions = result->cast_expressions;
	const auto cast_column = [&](idx_t column, const LogicalType &type) {
		expressions.push_back(BoundCastExpression::AddCastToType(
		    context, make_uniq<BoundReferenceExpression>(names[column], sql_types[column], column), type));
		return expressions.size() - 1;
	};
	const auto find_column = [&](const string &column, const LogicalType &type) {
		const auto found = FindCopyColumn(names, column);
		return found.IsValid() ? cast_column(found.GetIndex(), type) : DConstants::INVALID_INDEX;
	};

	// For table mode, detect alignments
	if (result->markdown_mode == WriteMarkdownBindData::MarkdownMode::TABLE) {
		for (idx_t i = 0; i < sql_types.size(); i++) {
			const auto &type = sql_types[i];
			result->alignments.push_back(DetectAlignment(type));
			const bool casts = ValueTextColumn::Source(type) == ValueTextSource::CAST;
			cast_column(i, casts ? LogicalType(LogicalType::VARCHAR) : type);
		}
	}

	// For document mode, resolve column indices
	if (result->markdown_mode == WriteMarkdownBindData::MarkdownMode::DOCUMENT) {
		result->level_col_idx = find_column(result->level_column, LogicalType::INTEGER);
		result->title_col_idx = find_column(result->title_column, LogicalType::VARCHAR);
		result->content_col_idx = find_column(result->content_column, LogicalType::VARCHAR);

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
		result->kind_col_idx = find_column(result->kind_column, LogicalType::VARCHAR);
		result->element_type_col_idx = find_column(result->element_type_column, LogicalType::VARCHAR);
		result->content_col_idx = find_column(result->content_column, LogicalType::VARCHAR);
		result->level_col_idx = find_column(result->level_column, LogicalType::INTEGER);
		result->encoding_col_idx = find_column(result->encoding_column, LogicalType::VARCHAR);
		result->attributes_col_idx =
		    find_column(result->attributes_column, LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));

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

void WriteMarkdownBindData::WriteHeader(ClientContext &, message::Buffer &out) const {
	string head;
	if (markdown_mode == MarkdownMode::TABLE) {
		if (header) {
			head = MarkdownCopyFunction::RenderTableHeader(*this);
		}
	} else if (!frontmatter.empty()) {
		head = MarkdownCopyFunction::RenderFrontmatter(*this);
	}
	if (!head.empty()) {
		message::Writer writer(out);
		writer.Write(head);
		writer.Commit(false);
	}
}

//===--------------------------------------------------------------------===//
// Initialize Local
//===--------------------------------------------------------------------===//

static ByteSet CellSpecials(const WriteMarkdownBindData &bind_data) {
	ByteSet specials;
	if (bind_data.escape_pipes) {
		specials.Add('|');
	}
	if (bind_data.escape_newlines) {
		specials.Add('\n');
		specials.Add('\r');
	}
	return specials;
}

struct MarkdownCellEscape {
	static idx_t Size(std::string_view value, const void *specials) {
		return markdown_utils::TableCellSize(value, *static_cast<const ByteSet *>(specials));
	}
	static constexpr idx_t PLAIN_EXTRA = 0;
	static char *Write(char *out, std::string_view value, const void *specials) {
		return markdown_utils::WriteTableCell(out, value, *static_cast<const ByteSet *>(specials));
	}
	static char *WritePlain(char *out, std::string_view value) {
		memcpy(out, value.data(), value.size());
		return out + value.size();
	}
};

void MarkdownCopyFunction::InitializeLocalState(const WriteMarkdownBindData &bind_data,
                                                WriteMarkdownLocalState &lstate) {
	auto result = &lstate;
	result->cell_specials = CellSpecials(bind_data);
	const auto columns = bind_data.cast_expressions.size();
	result->cell_sources.reserve(columns);
	for (const auto &expression : bind_data.cast_expressions) {
		result->cell_sources.push_back(ValueTextColumn::Source(expression->GetReturnType()));
	}
	result->cell_data.resize(columns);
	result->cell_values.resize(columns);
	result->cell_texts.resize(columns);
	result->cell_columns.resize(columns);
	const auto &null_value = bind_data.null_value;
	const auto null_size = markdown_utils::TableCellSize(null_value, result->cell_specials);
	result->escaped_null.resize_and_overwrite(null_size, [&](char *out, size_t) {
		markdown_utils::WriteTableCell(out, null_value, result->cell_specials);
		return null_size;
	});
}

namespace {

class MarkdownCopyEncoder final : public CopyRowsEncoder {
public:
	MarkdownCopyEncoder(ClientContext &context, const WriteMarkdownBindData &bind_data)
	    : bind_data(bind_data), lstate(BufferAllocator::Get(context)), executor(context, bind_data.cast_expressions) {
		MarkdownCopyFunction::InitializeLocalState(bind_data, lstate);
		lstate.zone = TimestampTzZone::ForContext(context);
		vector<LogicalType> types;
		for (auto &expression : bind_data.cast_expressions) {
			types.push_back(expression->GetReturnType());
		}
		cast_chunk.Initialize(Allocator::Get(context), types);
	}

	void Encode(DataChunk &chunk, message::Buffer &out) final {
		cast_chunk.Reset();
		executor.Execute(chunk, cast_chunk);
		MarkdownCopyFunction::RenderChunk(bind_data, lstate, cast_chunk, out);
	}

	void Finish(message::Buffer &out) final {
		MarkdownCopyFunction::RenderBlocks(lstate, out);
	}

private:
	const WriteMarkdownBindData &bind_data;
	WriteMarkdownLocalState lstate;
	ExpressionExecutor executor;
	DataChunk cast_chunk;
};

} // namespace

unique_ptr<CopyRowsEncoder> WriteMarkdownBindData::MakeEncoder(ClientContext &context) const {
	return make_uniq<MarkdownCopyEncoder>(context, *this);
}

static bool LoadColumn(const DataChunk &chunk, idx_t column, UnifiedVectorFormat &data) {
	if (column == DConstants::INVALID_INDEX) {
		return false;
	}
	chunk.data[column].ToUnifiedFormat(data);
	return true;
}

void MarkdownCopyFunction::RenderChunk(const WriteMarkdownBindData &bind_data, WriteMarkdownLocalState &lstate,
                                       DataChunk &input, message::Buffer &out) {
	if (bind_data.markdown_mode == WriteMarkdownBindData::MarkdownMode::TABLE) {
		// Table mode: render rows
		const auto count = input.size();
		lstate.cell_arena.Reset();
		ValueTextFraming framing;
		framing.null_text = lstate.escaped_null;
		framing.zone = lstate.zone.get();
		for (idx_t col_idx = 0; col_idx < input.ColumnCount(); col_idx++) {
			auto &data = lstate.cell_data[col_idx];
			auto &vector = input.data[col_idx];
			vector.ToUnifiedFormat(data);
			if (lstate.cell_sources[col_idx] == ValueTextSource::VALUE) {
				lstate.cell_columns[col_idx] =
				    lstate.cell_values[col_idx].Bind<TextForm::DuckDB>(vector.GetType(), data, framing);
				continue;
			}
			auto &cell = lstate.cell_texts[col_idx];
			cell.data = &data;
			cell.context = &lstate.cell_specials;
			cell.null_text = lstate.escaped_null;
			cell.arena = &lstate.cell_arena;
			lstate.cell_columns[col_idx] = BindTextStrings<MarkdownCellEscape>(cell);
		}
		AppendTableRows(lstate, count, out);
	} else if (bind_data.markdown_mode == WriteMarkdownBindData::MarkdownMode::DOCUMENT) {
		// Document mode: render sections
		const auto count = input.size();
		UnifiedVectorFormat level_data;
		UnifiedVectorFormat title_data;
		UnifiedVectorFormat content_data;
		const bool has_level = LoadColumn(input, bind_data.level_col_idx, level_data);
		const bool has_title = LoadColumn(input, bind_data.title_col_idx, title_data);
		const bool has_content = LoadColumn(input, bind_data.content_col_idx, content_data);
		message::Writer writer(out);
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			int32_t level = 1;
			if (has_level) {
				const auto idx = level_data.sel->get_index(row_idx);
				if (level_data.validity.RowIsValid(idx)) {
					level = UnifiedVectorFormat::GetData<int32_t>(level_data)[idx];
				}
			}
			std::string_view title;
			if (has_title) {
				const auto idx = title_data.sel->get_index(row_idx);
				if (title_data.validity.RowIsValid(idx)) {
					title = UnifiedVectorFormat::GetData<string_t>(title_data)[idx].AsView();
				}
			}
			std::string_view content;
			if (has_content) {
				const auto idx = content_data.sel->get_index(row_idx);
				if (content_data.validity.RowIsValid(idx)) {
					content = UnifiedVectorFormat::GetData<string_t>(content_data)[idx].AsView();
				}
			}

			WriteSection(writer, level, title, content, bind_data);
		}
		writer.Commit(false);
	} else {
		const auto count = input.size();
		UnifiedVectorFormat kind_data;
		UnifiedVectorFormat element_type_data;
		UnifiedVectorFormat content_data;
		UnifiedVectorFormat level_data;
		UnifiedVectorFormat encoding_data;
		const bool has_kind = LoadColumn(input, bind_data.kind_col_idx, kind_data);
		LoadColumn(input, bind_data.element_type_col_idx, element_type_data);
		LoadColumn(input, bind_data.content_col_idx, content_data);
		const bool has_level = LoadColumn(input, bind_data.level_col_idx, level_data);
		const bool has_encoding = LoadColumn(input, bind_data.encoding_col_idx, encoding_data);
		RecursiveUnifiedVectorFormat attribute_data;
		const bool has_attributes = bind_data.attributes_col_idx != DConstants::INVALID_INDEX;
		if (has_attributes) {
			Vector::RecursiveToUnifiedFormat(input.data[bind_data.attributes_col_idx], attribute_data);
		}
		auto &arena = lstate.block_arena;
		const auto own = [&](std::string_view text) {
			if (text.empty()) {
				return std::string_view();
			}
			auto data = char_ptr_cast(arena.Allocate(text.size()));
			memcpy(data, text.data(), text.size());
			return std::string_view(data, text.size());
		};
		const auto text = [&](bool present, const UnifiedVectorFormat &data, idx_t row_idx, const char *absent) {
			if (present) {
				const auto idx = data.sel->get_index(row_idx);
				if (data.validity.RowIsValid(idx)) {
					const auto &value = UnifiedVectorFormat::GetData<string_t>(data)[idx];
					return own(std::string_view(value.GetData(), value.GetSize()));
				}
			}
			return std::string_view(absent);
		};
		vector<std::pair<std::string_view, std::string_view>> row_attributes;
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			MdBlockView block;
			block.valid = true;
			block.kind = text(has_kind, kind_data, row_idx, Vocab::KIND_BLOCK);
			block.element_type = text(true, element_type_data, row_idx, "");
			block.content = text(true, content_data, row_idx, "");
			if (has_level) {
				const auto level_idx = level_data.sel->get_index(row_idx);
				if (level_data.validity.RowIsValid(level_idx)) {
					block.level = UnifiedVectorFormat::GetData<int32_t>(level_data)[level_idx];
					block.has_level = true;
				}
			}
			block.encoding = text(has_encoding, encoding_data, row_idx, Vocab::ENCODING_TEXT);
			if (has_attributes) {
				row_attributes.clear();
				ForEachMdBlockAttribute(attribute_data, row_idx, [&](std::string_view key, std::string_view value) {
					row_attributes.emplace_back(own(key), own(value));
				});
				if (!row_attributes.empty()) {
					auto entries = reinterpret_cast<std::pair<std::string_view, std::string_view> *>(
					    arena.AllocateAligned(row_attributes.size() * sizeof(row_attributes[0])));
					std::copy(row_attributes.begin(), row_attributes.end(), entries);
					block.attributes.entries = entries;
					block.attributes.count = row_attributes.size();
				}
			}
			lstate.blocks.push_back(block);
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

void MarkdownCopyFunction::RenderBlocks(WriteMarkdownLocalState &lstate, message::Buffer &out) {
	if (lstate.blocks.empty()) {
		return;
	}
	// ONE renderer for md_blocks, shared with md_blocks_to_md. This path
	// used to have its own row-at-a-time walk, which could not absorb inline
	// runs and rendered `# H` + empty paragraph + inlines with two spurious
	// blank lines between heading and body.
	JSONTreeParser parser;
	const auto text = MdBlockFunctions::RenderMdBlocksToMarkdown(parser, lstate.blocks);
	lstate.blocks.clear();
	lstate.block_arena.Reset();
	message::Writer writer(out);
	writer.Write(text);
	writer.Commit(false);
}

//===--------------------------------------------------------------------===//
// Table Mode Helpers
//===--------------------------------------------------------------------===//

string MarkdownCopyFunction::DetectAlignment(const LogicalType &type) {
	if (type.IsNumeric() || type.id() == LogicalTypeId::BIGNUM) {
		return "right";
	}
	return type.id() == LogicalTypeId::BOOLEAN ? "center" : "left";
}

string MarkdownCopyFunction::RenderTableHeader(const WriteMarkdownBindData &bind_data) {
	string result;
	markdown_utils::AppendTableRow(result, bind_data.column_names, CellSpecials(bind_data));
	markdown_utils::AppendTableSeparator(result, bind_data.alignments.size(), bind_data.alignments);
	return result;
}

void MarkdownCopyFunction::AppendTableRows(WriteMarkdownLocalState &lstate, idx_t count, message::Buffer &out) {
	TextRowShape shape;
	shape.before = "| ";
	shape.delimiter = " | ";
	shape.after = " |\n";
	lstate.rows.Measure(lstate.cell_columns, 0, count, shape);
	idx_t total = 0;
	for (idx_t row = 0; row < count; row++) {
		total += lstate.rows.RowSize(row);
	}
	message::Writer writer(out);
	writer.Write(total, [&](uint8_t *data) {
		return lstate.rows.Write(lstate.cell_columns, shape, 0, count, char_ptr_cast(data));
	});
	writer.Commit(false);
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

void MarkdownCopyFunction::WriteSection(message::Writer &writer, int32_t level, std::string_view title,
                                        std::string_view content, const WriteMarkdownBindData &bind_data) {
	if (level == 0) {
		// Level 0 sections output raw content (typically YAML frontmatter)
		if (!content.empty()) {
			writer.Write("---\n");
			writer.Write(content);
			writer.Write("\n---\n\n");
		}
		return;
	}

	if (!title.empty()) {
		writer.Write(std::string_view("######", NumericCast<size_t>(MinValue(MaxValue(level, 1), 6))));
		writer.Write(" ");
		writer.Write(title);
		writer.Write("\n");
	}

	// Content
	if (!content.empty()) {
		writer.Write("\n");
		writer.Write(content);
		writer.Write("\n");
	}

	// Blank lines between sections
	for (int32_t i = 0; i < bind_data.blank_lines; i++) {
		writer.Write("\n");
	}
}

} // namespace duckdb
