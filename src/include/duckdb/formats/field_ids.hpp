//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/field_ids.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

struct FieldID;
class Context;
class Deserializer;
class Serializer;

struct ChildFieldIDs {
	ChildFieldIDs();
	ChildFieldIDs Copy() const;
	optional_ptr<const FieldID> Find(const Identifier &name) const;
	unique_ptr<identifier_map_t<FieldID>> ids;

	void Serialize(Serializer &serializer) const;
	static ChildFieldIDs Deserialize(Deserializer &source);
};

struct FieldID {
public:
	static constexpr const auto DUCKDB_FIELD_ID = "__duckdb_field_id";
	static constexpr const auto DUCKDB_NULLABLE = "__duckdb_nullable";

	FieldID();
	explicit FieldID(int32_t field_id, bool nullable = true);
	FieldID Copy() const;
	bool set;
	int32_t field_id = 0;
	bool nullable = true;
	ChildFieldIDs child_field_ids;

	void Serialize(Serializer &serializer) const;
	static FieldID Deserialize(Deserializer &source);

public:
	static ChildFieldIDs Parse(Context &context, const Value &input, const vector<Identifier> &names,
	                           const vector<LogicalType> &types, const char *element = "element");
};

} // namespace duckdb
