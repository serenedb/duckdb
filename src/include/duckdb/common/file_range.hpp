//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/file_range.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/typedefs.hpp"

namespace duckdb {

//! A byte range in a file, represented by its offset and size.
struct FileRange {
	idx_t offset = 0;
	idx_t size = 0;

	bool Contains(const FileRange &other) const {
		return other.offset >= offset && other.offset - offset <= size && other.size <= size - (other.offset - offset);
	}

	bool operator==(const FileRange &other) const = default;
};

} // namespace duckdb
