//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/main/capi_v2/capi_v2_host.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/winapi.hpp"
#include "duckdb_v2.h"

#include <string>

namespace duckdb::capiv2 {

DUCKDB_API std::string SystemObjectPrefix(duckdb_v2_context_handle context);
DUCKDB_API void RequireSuperuser(duckdb_v2_table_function_handle function);

} // namespace duckdb::capiv2
