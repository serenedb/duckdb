//===----------------------------------------------------------------------===//
//                         DuckDB
//
// shell_grammar.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

namespace duckdb {
struct CompiledGrammar;

//! The base grammar with the CLI shorthand: a bare expression list ("1 + 1", "x: 42") or table name ("tbl") is a
//! statement
const CompiledGrammar &ShellGrammar();

} // namespace duckdb
