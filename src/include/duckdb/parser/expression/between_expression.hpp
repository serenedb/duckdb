//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/expression/between_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {

class BetweenExpression : public ParsedExpression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BETWEEN;

public:
	DUCKDB_API BetweenExpression(unique_ptr<ParsedExpression> input, unique_ptr<ParsedExpression> lower,
	                             unique_ptr<ParsedExpression> upper, bool symmetric = false);

public:
	string ToString() const override;

	bool Equals(const ParsedExpression &other) const override;
	hash_t NodeHash() const override;

	unique_ptr<ParsedExpression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<ParsedExpression> Deserialize(Deserializer &deserializer);

	const ParsedExpression &Input() const {
		return *input;
	}
	const ParsedExpression &LowerBound() const {
		return *lower;
	}
	const ParsedExpression &UpperBound() const {
		return *upper;
	}
	unique_ptr<ParsedExpression> &InputMutable() {
		return input;
	}
	unique_ptr<ParsedExpression> &LowerBoundMutable() {
		return lower;
	}
	unique_ptr<ParsedExpression> &UpperBoundMutable() {
		return upper;
	}
	bool IsSymmetric() const {
		return symmetric;
	}

public:
	template <class T>
	static string ToString(const T &input, const T &lower, const T &upper, bool symmetric = false) {
		return "(" + input.ToString() + (symmetric ? " BETWEEN SYMMETRIC " : " BETWEEN ") + lower.ToString() + " AND " +
		       upper.ToString() + ")";
	}

private:
	BetweenExpression();

private:
	unique_ptr<ParsedExpression> input;
	unique_ptr<ParsedExpression> lower;
	unique_ptr<ParsedExpression> upper;
	bool symmetric;
};
} // namespace duckdb
