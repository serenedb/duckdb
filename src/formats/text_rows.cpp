#include "duckdb/formats/text_rows.hpp"

#include "duckdb/common/numeric_utils.hpp"

#include <cstring>

namespace duckdb {

TextColumn TextRenderedColumn::Bind(Render render_p, Bounds bounds_p, idx_t fixed_bound_p, const void *state_p) {
	render = render_p;
	bounds = bounds_p;
	fixed_bound = fixed_bound_p;
	state = state_p;
	TextColumn column;
	column.size = SizeRendered;
	column.write = WriteRendered;
	column.state = this;
	return column;
}

void TextRenderedColumn::SizeRendered(const TextColumn &column, idx_t begin, idx_t count, uint32_t *sizes_out) {
	auto &rendered = *static_cast<TextRenderedColumn *>(const_cast<void *>(column.state));
	rendered.first = begin;
	rendered.offsets.assign(count + 1, rendered.fixed_bound);
	if (rendered.bounds) {
		rendered.bounds(rendered.state, begin, count, rendered.offsets.data());
	}
	idx_t total = 0;
	for (idx_t i = 0; i < count; i++) {
		const idx_t bound = rendered.offsets[i];
		rendered.offsets[i] = total;
		total += bound;
	}
	rendered.offsets[count] = total;
	rendered.scratch.resize(total);
	rendered.slots.resize(count);
	for (idx_t i = 0; i < count; i++) {
		rendered.slots[i] = rendered.scratch.data() + rendered.offsets[i];
	}
	rendered.render(rendered.state, begin, count, rendered.slots.data());
	rendered.sizes.resize(count);
	for (idx_t i = 0; i < count; i++) {
		rendered.sizes[i] = NumericCast<uint32_t>(rendered.slots[i] - (rendered.scratch.data() + rendered.offsets[i]));
	}
	if (count > 0) {
		memcpy(sizes_out, rendered.sizes.data(), count * sizeof(uint32_t));
	}
}

void TextRenderedColumn::WriteRendered(const TextColumn &column, idx_t begin, idx_t count, char **cursors) {
	const auto &rendered = *static_cast<const TextRenderedColumn *>(column.state);
	for (idx_t i = 0; i < count; i++) {
		const idx_t slot = begin + i - rendered.first;
		const auto size = rendered.sizes[slot];
		if (size == 0) {
			continue;
		}
		memcpy(cursors[i], rendered.scratch.data() + rendered.offsets[slot], size);
		cursors[i] += size;
	}
}

void TextRows::Measure(const vector<TextColumn> &columns, idx_t begin_p, idx_t count_p, const TextRowShape &shape) {
	begin = begin_p;
	count = count_p;
	const idx_t column_count = columns.size();
	field_sizes.resize(column_count * count);
	idx_t fixed = (shape.tag != '\0' ? ROW_TAG_BYTES : 0) + (shape.field_count ? 2 : 0) + shape.before.size() +
	              shape.after.size() + (column_count > 0 ? (column_count - 1) * shape.delimiter.size() : 0);
	for (const auto &column : columns) {
		fixed += column.prefix.size();
	}
	row_sizes.assign(count, fixed);
	for (idx_t column = 0; column < column_count; column++) {
		auto sizes = field_sizes.data() + column * count;
		columns[column].size(columns[column], begin, count, sizes);
		for (idx_t row = 0; row < count; row++) {
			row_sizes[row] += sizes[row];
		}
	}
	if (count > 0) {
		row_sizes[0] += shape.first.size();
		if (shape.first_without_before) {
			row_sizes[0] -= shape.before.size();
		}
	}
	null_rows.clear();
	if (shape.row_validity) {
		const VectorRows validity(*shape.row_validity);
		idx_t scratch = 0;
		for (idx_t row = 0; row < count; row++) {
			if (validity.Valid(validity.Index(begin + row))) {
				continue;
			}
			if (null_rows.empty()) {
				null_rows.resize(count, false);
			}
			null_rows[row] = true;
			scratch = MaxValue(scratch, row_sizes[row]);
			row_sizes[row] = shape.null_row.size();
		}
		null_scratch.resize(scratch);
	}
}

namespace {

void WriteAffix(char **cursors, idx_t rows, std::string_view text) {
	switch (text.size()) {
	case 0:
		return;
	case 1: {
		const char byte = text[0];
		for (idx_t i = 0; i < rows; i++) {
			*cursors[i]++ = byte;
		}
		return;
	}
	case 2: {
		char pair[2];
		memcpy(pair, text.data(), 2);
		for (idx_t i = 0; i < rows; i++) {
			memcpy(cursors[i], pair, 2);
			cursors[i] += 2;
		}
		return;
	}
	default:
		for (idx_t i = 0; i < rows; i++) {
			memcpy(cursors[i], text.data(), text.size());
			cursors[i] += text.size();
		}
	}
}

void WriteTag(char *&cursor, char tag, idx_t row_size) {
	cursor[0] = tag;
	const auto length = __builtin_bswap32(NumericCast<uint32_t>(row_size - 1));
	memcpy(cursor + 1, &length, sizeof(length));
	cursor += TextRows::ROW_TAG_BYTES;
}

void WriteFieldCount(char *&cursor, uint16_t fields) {
	cursor[0] = static_cast<char>(fields >> 8);
	cursor[1] = static_cast<char>(fields);
	cursor += 2;
}

} // namespace

idx_t TextRows::Write(const vector<TextColumn> &columns, const TextRowShape &shape, idx_t first, idx_t last,
                      char *base) {
	const idx_t rows = last - first;
	cursors.resize(rows);
	char *out = base;
	for (idx_t i = 0; i < rows; i++) {
		cursors[i] = out;
		out += row_sizes[first + i];
	}
	if (!null_rows.empty()) {
		for (idx_t i = 0; i < rows; i++) {
			if (null_rows[first + i]) {
				memcpy(cursors[i], shape.null_row.data(), shape.null_row.size());
				cursors[i] = null_scratch.data();
			}
		}
	}
	const auto fields = NumericCast<uint16_t>(columns.size());
	idx_t from = 0;
	if (first == 0 && rows > 0 && (!shape.first.empty() || shape.first_without_before)) {
		char *&cursor = cursors[0];
		if (shape.tag != '\0') {
			WriteTag(cursor, shape.tag, row_sizes[0]);
		}
		if (!shape.first.empty()) {
			memcpy(cursor, shape.first.data(), shape.first.size());
			cursor += shape.first.size();
		}
		if (shape.field_count) {
			WriteFieldCount(cursor, fields);
		}
		if (!shape.first_without_before && !shape.before.empty()) {
			memcpy(cursor, shape.before.data(), shape.before.size());
			cursor += shape.before.size();
		}
		from = 1;
	}
	if (shape.tag != '\0') {
		for (idx_t i = from; i < rows; i++) {
			WriteTag(cursors[i], shape.tag, row_sizes[first + i]);
		}
	}
	if (shape.field_count) {
		for (idx_t i = from; i < rows; i++) {
			WriteFieldCount(cursors[i], fields);
		}
	}
	WriteAffix(cursors.data() + from, rows - from, shape.before);
	for (idx_t column = 0; column < columns.size(); column++) {
		if (column > 0) {
			WriteAffix(cursors.data(), rows, shape.delimiter);
		}
		WriteAffix(cursors.data(), rows, columns[column].prefix);
		columns[column].write(columns[column], begin + first, rows, cursors.data());
	}
	WriteAffix(cursors.data(), rows, shape.after);
	return NumericCast<idx_t>(out - base);
}

} // namespace duckdb
