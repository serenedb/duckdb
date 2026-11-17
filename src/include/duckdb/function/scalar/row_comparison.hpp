//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/scalar/row_comparison.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

struct RowComparison {
	static unique_ptr<Expression> Create(ExpressionType type, vector<unique_ptr<Expression>> pairs);
};

} // namespace duckdb
