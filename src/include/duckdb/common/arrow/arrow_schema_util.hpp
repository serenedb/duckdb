//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/arrow/arrow_schema_util.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/pair.hpp"

namespace duckdb {

using ArrowMetadataPairs = vector<pair<string, string>>;

//! Makes out a schema node that owns its strings, children and dictionary; its children are allocated with a null
//! release for the caller to fill, and releasing out releases every child and the dictionary that are set
DUCKDB_API void ArrowSchemaInitOwned(ArrowSchema &out, string format, string name, idx_t n_children, int64_t flags = 0,
                                     string metadata = string());
//! Allocates the dictionary of an owned schema node, with a null release for the caller to fill
DUCKDB_API ArrowSchema &ArrowSchemaAddDictionary(ArrowSchema &owned);
//! Replaces the metadata of an owned schema node
DUCKDB_API void ArrowSchemaSetMetadata(ArrowSchema &owned, string metadata);
//! Replaces the name of an owned schema node
DUCKDB_API void ArrowSchemaSetName(ArrowSchema &owned, string name);
//! Copies a schema into an owned one
DUCKDB_API void ArrowSchemaCopy(const ArrowSchema &source, ArrowSchema &out);
//! Moves a schema, leaving the source released
DUCKDB_API void ArrowSchemaMoveTo(ArrowSchema &source, ArrowSchema &out);

//! The key-value pairs of the C data interface's metadata encoding, in order
DUCKDB_API ArrowMetadataPairs ArrowMetadataRead(const char *metadata);
DUCKDB_API string ArrowMetadataEncode(const ArrowMetadataPairs &pairs);

} // namespace duckdb
