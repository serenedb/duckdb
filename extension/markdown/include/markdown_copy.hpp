#pragma once

#include "duckdb.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/formats/copy_rows_writer.hpp"
#include "duckdb/formats/csv_encoder.hpp"
#include "duckdb/formats/value_text.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "md_block_functions.hpp"
#include <string>
#include <vector>

namespace duckdb {

//===--------------------------------------------------------------------===//
// Markdown Copy Bind Data
//===--------------------------------------------------------------------===//

struct WriteMarkdownBindData final : public CopyRowsBindData {
	// Mode (explicit, no auto-detect)
	enum class MarkdownMode { TABLE, DOCUMENT, BLOCKS };
	MarkdownMode markdown_mode = MarkdownMode::TABLE;

	// Common options
	string null_value = "";
	FileCompressionType compression = FileCompressionType::AUTO_DETECT;
	optional<int64_t> compression_level;

	// Table mode options
	bool header = true;
	bool escape_pipes = true;
	bool escape_newlines = true;

	// Document mode options (mirror reader)
	string frontmatter = ""; // Raw YAML or empty
	string content_column = "content";
	string title_column = "title";
	string level_column = "level";
	int32_t blank_lines = 1;

	// Blocks mode column names (configurable) - uses md_block naming
	string kind_column = "kind";
	string element_type_column = "element_type";
	string encoding_column = "encoding";
	string attributes_column = "attributes";

	// Resolved schema info
	idx_t level_col_idx = DConstants::INVALID_INDEX;
	idx_t title_col_idx = DConstants::INVALID_INDEX;
	idx_t content_col_idx = DConstants::INVALID_INDEX;
	// Blocks mode column indices
	idx_t kind_col_idx = DConstants::INVALID_INDEX;
	idx_t element_type_col_idx = DConstants::INVALID_INDEX;
	idx_t encoding_col_idx = DConstants::INVALID_INDEX;
	idx_t attributes_col_idx = DConstants::INVALID_INDEX;
	vector<string> alignments; // Per-column alignment for table mode
	vector<string> column_names;
	vector<LogicalType> column_types;

	unique_ptr<CopyRowsEncoder> MakeEncoder(ClientContext &context) const final;
	void WriteHeader(ClientContext &context, message::Buffer &out) const final;
	FileCompressionType Compression() const final {
		return compression;
	}
	optional<int64_t> CompressionLevel() const final {
		return compression_level;
	}
	bool WholeDocument() const final {
		return markdown_mode == MarkdownMode::BLOCKS;
	}
};

//===--------------------------------------------------------------------===//
// Markdown Copy Local State
//===--------------------------------------------------------------------===//

enum class MarkdownCellKind : uint8_t { TEXT, VALUE };

struct MarkdownTextCell {
	const UnifiedVectorFormat *data = nullptr;
	const ByteSet *specials = nullptr;
	std::string_view null_text;
	vector<uint8_t> escaped;
};

struct WriteMarkdownLocalState {
	//! Blocks mode: the elements seen so far, rendered as ONE list in Combine.
	//! Not rendered per row: a block absorbs the inline run that follows it, and
	//! a row-at-a-time renderer has already emitted the block's trailing newlines
	//! before it can see whether inlines follow. Accumulating across the local
	//! state also keeps a run intact when it spans two DataChunks.
	vector<MdBlockView> blocks;
	ArenaAllocator block_arena {Allocator::DefaultAllocator()};
	LogicalType block_type;
	ByteSet cell_specials;
	vector<MarkdownCellKind> cell_kinds;
	vector<UnifiedVectorFormat> cell_data;
	vector<ValueTextColumn> cell_values;
	vector<MarkdownTextCell> cell_texts;
	vector<TextColumn> cell_columns;
	TextRows rows;
	string escaped_null;
	shared_ptr<const TimestampTzZone> zone;
};

//===--------------------------------------------------------------------===//
// Markdown Copy Functions
//===--------------------------------------------------------------------===//

class MarkdownCopyFunction {
public:
	//! Register the markdown copy function
	static void Register(ExtensionLoader &loader);

	//! Bind function - parse options and set up schema info
	static unique_ptr<FunctionData> Bind(ClientContext &context, CopyFunctionBindInput &input,
	                                     const vector<Identifier> &names, const vector<LogicalType> &sql_types);

	//! Table and document rows are written in parallel unless their order is kept; blocks keep their order
	static CopyFunctionExecutionMode ExecutionMode(bool preserve_insertion_order, bool supports_batch_index,
	                                               const FunctionData &bind_data);

	//! Copy options registration
	static void CopyOptions(ClientContext &context, CopyOptionsInput &input);

	//===--------------------------------------------------------------------===//
	// Table Mode Helpers
	//===--------------------------------------------------------------------===//

	//! Detect alignment based on column type
	static string DetectAlignment(const LogicalType &type);

	//! Render the header row for table mode
	static string RenderTableHeader(const WriteMarkdownBindData &bind_data);

	//! Render the separator row with alignment indicators
	static string RenderTableSeparator(const WriteMarkdownBindData &bind_data);

	static void AppendTableRows(WriteMarkdownLocalState &lstate, idx_t count, message::Buffer &out);

	static void InitializeLocalState(const WriteMarkdownBindData &bind_data, WriteMarkdownLocalState &lstate);

	static void RenderChunk(const WriteMarkdownBindData &bind_data, WriteMarkdownLocalState &lstate, DataChunk &input,
	                        message::Buffer &out);

	static void RenderBlocks(WriteMarkdownLocalState &lstate, message::Buffer &out);

	//===--------------------------------------------------------------------===//
	// Document Mode Helpers
	//===--------------------------------------------------------------------===//

	//! Render frontmatter YAML block
	static string RenderFrontmatter(const WriteMarkdownBindData &bind_data);

	//! Render a section heading and content
	static string RenderSection(int32_t level, const string &title, const string &content,
	                            const WriteMarkdownBindData &bind_data);

	//===--------------------------------------------------------------------===//
	// Blocks Mode
	//
	// No render helpers here: blocks mode uses the SHARED md_block renderer
	// (MdBlockFunctions::RenderMdBlocksToMarkdown), called once per local
	// state in Combine, or once over every batch's rows in Finalize. Sink only
	// rebuilds each row into a md_block struct.
};

} // namespace duckdb
