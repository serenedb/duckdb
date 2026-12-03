//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/utf8_validation.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/types/string_type.hpp"

#include <string_view>

namespace duckdb {

class Vector;

enum class Utf8Validation : uint8_t { STRICT_UTF8 = 1, REPLACE_UTF8 = 2, IGNORE_UTF8 = 3 };

Utf8Validation ParseUtf8Validation(const string &value);

std::string_view Utf8Replacement(Utf8Validation mode);

void RepairUtf8(const char *data, idx_t size, std::string_view replacement, string &out);

string_t RepairUtf8(Utf8Validation mode, Vector &result, const char *data, idx_t size);

} // namespace duckdb
