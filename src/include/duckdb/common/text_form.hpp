//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/text_form.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

namespace duckdb {

struct TextForm {
	struct Postgres {};
	struct DuckDB {};
	struct Json {};
};

} // namespace duckdb
