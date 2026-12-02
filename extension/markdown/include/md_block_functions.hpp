#pragma once

#include "duckdb.hpp"
#include "duckdb/common/json_document.hpp"
#include "duckdb/function/scalar_function.hpp"

namespace duckdb {

/**
 * @brief Duck Block conversion functions for converting md_block types to Markdown
 *
 * This class provides functions for:
 * - Converting a single md_block to Markdown (md_block_to_md)
 * - Converting a list of md_blocks to Markdown (md_blocks_to_md)
 * - Converting md_blocks to sections format (md_blocks_to_sections)
 *
 * Duck block type (from md_block_utils):
 *   STRUCT(kind, element_type, content, level, encoding, attributes, element_order)
 *
 * These functions enable round-trip document processing:
 *   read_markdown_blocks() -> manipulate -> md_blocks_to_md()
 */
class MdBlockFunctions {
public:
	/**
	 * @brief Register all md_block functions with DuckDB
	 */
	static void Register(ExtensionLoader &loader);

	/**
	 * @brief Render a single md_block to Markdown string
	 *
	 * @param kind 'block' or 'inline'
	 * @param element_type The type (heading, paragraph, bold, link, etc.)
	 * @param content The element content
	 * @param level The level (heading level via attribute, or nesting depth)
	 * @param encoding The content encoding (text, json, yaml, html, xml)
	 * @param attributes The element attributes as a MAP value
	 * @return The rendered Markdown string
	 */
	static string RenderMdBlockToMarkdown(JSONTreeParser &parser, const string &kind, const string &element_type,
	                                      const string &content, int32_t level, const string &encoding,
	                                      const Value &attributes);

	/**
	 * @brief Render a list of md_block structs to Markdown string
	 *
	 * @param blocks_value A LIST of md_block structs
	 * @return The concatenated Markdown string
	 */
	static string RenderMdBlocksToMarkdown(JSONTreeParser &parser, const Value &blocks_value);

	/**
	 * @brief Look up a key in a md_block's attributes MAP, or "" when absent
	 */
	static string GetAttribute(const Value &attributes, const string &key);

private:
	static void RegisterMdBlockToMdFunction(ExtensionLoader &loader);
	static void RegisterMdBlocksToMdFunction(ExtensionLoader &loader);
	static void RegisterMdBlocksToSectionsFunction(ExtensionLoader &loader);

	// Render block-level element to markdown
	static string RenderBlockElementToMarkdown(JSONTreeParser &parser, const string &element_type,
	                                           const string &content, int32_t level, const string &encoding,
	                                           const Value &attributes);

	// Render inline element to markdown
	static string RenderInlineElementToMarkdown(const string &element_type, const string &content,
	                                            const Value &attributes);

	// Helper to parse JSON list items
	static vector<string> ParseJsonListItems(JSONTreeParser &parser, const string &content);

	// Helper to parse JSON table
	static void ParseJsonTable(JSONTreeParser &parser, const string &content, vector<string> &headers,
	                           vector<vector<string>> &rows);

	// Check if content looks like Pandoc table format
	static bool IsPandocTableFormat(JSONTreeParser &parser, const string &content);

	// Parse Pandoc table format into headers and rows
	static void ParsePandocTable(JSONTreeParser &parser, const string &content, vector<string> &headers,
	                             vector<vector<string>> &rows);
};

} // namespace duckdb
