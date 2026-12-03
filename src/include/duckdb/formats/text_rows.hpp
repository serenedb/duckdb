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
#include "duckdb/common/types/vector.hpp"

#include <string_view>

namespace duckdb {

class VectorRows {
public:
	explicit VectorRows(const UnifiedVectorFormat &data) : sel(data.sel->data()), validity(data.validity.GetData()) {
	}
	idx_t Index(idx_t row) const {
		return sel ? sel[row] : row;
	}
	bool Valid(idx_t idx) const {
		return !validity || ValidityMask::RowIsValid(validity[idx / ValidityMask::BITS_PER_VALUE],
		                                             idx % ValidityMask::BITS_PER_VALUE);
	}

private:
	const sel_t *sel;
	const validity_t *validity;
};

struct TextRowShape {
	char tag = '\0';
	bool field_count = false;
	std::string_view delimiter;
	std::string_view first;
	bool first_without_before = false;
	std::string_view before;
	std::string_view after;
	const UnifiedVectorFormat *row_validity = nullptr;
	std::string_view null_row;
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

struct TextListSyntax {
	std::string_view open;
	std::string_view close;
	std::string_view separator;
	std::string_view null_text;
};

class TextListColumn {
public:
	TextColumn Bind(const UnifiedVectorFormat &lists, const TextColumn &child, const TextListSyntax &syntax);

private:
	static void SizeLists(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes);
	static void WriteLists(const TextColumn &column, idx_t begin, idx_t count, char **cursors);

	const UnifiedVectorFormat *lists = nullptr;
	TextColumn child;
	TextListSyntax syntax;
	idx_t child_first = 0;
	vector<uint32_t> child_sizes;
	vector<char *> child_cursors;
};

class TextRows {
public:
	static constexpr idx_t ROW_TAG_BYTES = 5;

	void Measure(const vector<TextColumn> &columns, idx_t begin, idx_t count, const TextRowShape &shape);
	idx_t RowSize(idx_t row) const {
		return row_sizes[row];
	}
	idx_t Write(const vector<TextColumn> &columns, const TextRowShape &shape, idx_t first, idx_t last, char *base);
	void WriteAt(const vector<TextColumn> &columns, const TextRowShape &shape, idx_t first, idx_t last,
	             char **row_cursors);

private:
	void WriteRows(const vector<TextColumn> &columns, const TextRowShape &shape, idx_t first, idx_t rows);

	vector<uint32_t> field_sizes;
	vector<idx_t> row_sizes;
	vector<bool> null_rows;
	vector<char> null_scratch;
	vector<char *> cursors;
	idx_t begin = 0;
	idx_t count = 0;
};

class TextNestedColumn {
public:
	TextColumn Bind(const vector<TextColumn> &members, const TextRowShape &shape);

private:
	static void Size(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes);
	static void Write(const TextColumn &column, idx_t begin, idx_t count, char **cursors);

	const vector<TextColumn> *members = nullptr;
	TextRowShape shape;
	TextRows rows;
	idx_t measured = 0;
};

} // namespace duckdb
