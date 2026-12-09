#pragma once

#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {

struct DomainInfo {
	unique_ptr<ParsedExpression> default_value;
	vector<unique_ptr<Constraint>> constraints;
	idx_t base_domain_oid = 0;

	bool IsNotNull() const;

	unique_ptr<DomainInfo> Copy() const;
	void Serialize(Serializer &serializer) const;
	static unique_ptr<DomainInfo> Deserialize(Deserializer &deserializer);
};

} // namespace duckdb
