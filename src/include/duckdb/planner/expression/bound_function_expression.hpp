//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_function_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ScalarFunctionCatalogEntry;

//! Represents a function call that has been bound to a base function
class BoundFunctionExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_FUNCTION;

public:
	BoundFunctionExpression(BoundScalarFunction bound_function, vector<unique_ptr<Expression>> arguments,
	                        cow_ptr<FunctionData> bind_info, bool is_operator = false, Identifier alias = Identifier(),
	                        QueryLocation location = QueryLocation());

public:
	const BoundScalarFunction &Function() const {
		return function;
	}
	BoundScalarFunction &FunctionMutable() {
		return function;
	}
	const vector<unique_ptr<Expression>> &GetChildren() const {
		return children;
	}
	vector<unique_ptr<Expression>> &GetChildrenMutable() {
		return children;
	}
	const cow_ptr<FunctionData> &BindInfo() const {
		return bind_info;
	}
	cow_ptr<FunctionData> &BindInfoMutable() {
		return bind_info;
	}
	bool IsOperator() const {
		return is_operator;
	}
	bool &IsOperatorMutable() {
		return is_operator;
	}
	optional_idx BoundRole() const {
		return bound_role;
	}
	optional_idx &BoundRoleMutable() {
		return bound_role;
	}
	const shared_ptr<const vector<CatalogSearchEntry>> &BoundSearchPath() const {
		return bound_search_path;
	}
	shared_ptr<const vector<CatalogSearchEntry>> &BoundSearchPathMutable() {
		return bound_search_path;
	}

	using Expression::IsVolatile;
	bool IsConsistent() const override;
	bool IsFoldable() const override;
	bool CanThrow() const override;
	FunctionStability GetStability() const override;
	bool RequiresOrderedExecution() const override;
	string ToString() const override;
	bool PropagatesNullValues() const override;
	bool Equals(const BaseExpression &other) const override;

	unique_ptr<Expression> Copy() const override;
	unique_ptr<Expression> CopyWithChildren(vector<unique_ptr<Expression>> new_children) const;
	void Verify() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<Expression> Deserialize(Deserializer &deserializer);

protected:
	bool IsNodeVolatile() const override;
	hash_t NodeHash() const override;

private:
	static ExpressionType GetFunctionExpressionType(const BoundScalarFunction &bound_function,
	                                                const vector<unique_ptr<Expression>> &arguments,
	                                                optional_ptr<const FunctionData> bind_info);

private:
	//! The bound function expression
	BoundScalarFunction function;
	//! List of child-expressions of the function
	vector<unique_ptr<Expression>> children;
	//! The bound function data (if any)
	cow_ptr<FunctionData> bind_info;
	//! Whether or not the function is an operator, only used for rendering
	bool is_operator;
	optional_idx bound_role;
	shared_ptr<const vector<CatalogSearchEntry>> bound_search_path;
};

} // namespace duckdb
