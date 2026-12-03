//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/text_rows.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/vector.hpp"

#include <string_view>

namespace duckdb {

struct TextRowShape {
	char tag = '\0';
	bool field_count = false;
	std::string_view delimiter;
	std::string_view first;
	bool first_without_before = false;
	std::string_view before;
	std::string_view after;
};

struct TextColumn {
	using Size = void (*)(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes);
	using Write = void (*)(const TextColumn &column, idx_t begin, idx_t count, char **cursors);

	Size size = nullptr;
	Write write = nullptr;
	const void *state = nullptr;
	const void *data = nullptr;
	std::string_view prefix;
};

class TextRenderedColumn {
public:
	using Bounds = void (*)(const void *state, idx_t begin, idx_t count, idx_t *bounds);
	using Render = void (*)(const void *state, idx_t begin, idx_t count, char **cursors);

	TextColumn Bind(Render render, Bounds bounds, idx_t fixed_bound, const void *state);

private:
	static void SizeRendered(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes);
	static void WriteRendered(const TextColumn &column, idx_t begin, idx_t count, char **cursors);

	Render render = nullptr;
	Bounds bounds = nullptr;
	idx_t fixed_bound = 0;
	const void *state = nullptr;
	idx_t first = 0;
	vector<char> scratch;
	vector<idx_t> offsets;
	vector<char *> slots;
	vector<uint32_t> sizes;
};

class TextRows {
public:
	static constexpr idx_t ROW_TAG_BYTES = 5;

	void Measure(const vector<TextColumn> &columns, idx_t begin, idx_t count, const TextRowShape &shape);
	idx_t RowSize(idx_t row) const {
		return row_sizes[row];
	}
	idx_t Write(const vector<TextColumn> &columns, const TextRowShape &shape, idx_t first, idx_t last, char *base);

private:
	vector<uint32_t> field_sizes;
	vector<idx_t> row_sizes;
	vector<char *> cursors;
	idx_t begin = 0;
	idx_t count = 0;
};

} // namespace duckdb
