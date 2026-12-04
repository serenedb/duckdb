#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {

namespace {

//! Whether a lambda source converts to the type implicitly, through a cast registered for it
bool TakesLambdaSource(ClientContext &context, const LogicalType &type) {
	auto &casts = CastFunctionSet::Get(context);
	const auto source = FunctionSignature::LambdaSourceType();
	return casts.HasExactRegisteredCast(source, type) && casts.ImplicitCastCost(&context, source, type) >= 0;
}

} // namespace

BindResult ExpressionBinder::BindExpression(CastExpression &expr, idx_t depth) {
	if (HoldsLambda(expr.Child())) {
		auto target_type = binder.BindLogicalType(expr.TargetType());
		if (TakesLambdaSource(context, target_type)) {
			ErrorData error;
			auto child = BindLambdaSource(expr.ChildMutable(), depth, error);
			if (!child) {
				return BindResult(std::move(error));
			}
			return BindResult(
			    BoundCastExpression::AddCastToType(context, std::move(child), target_type, expr.IsTryCast()));
		}
	}
	// first try to bind the child of the cast expression
	auto result = Bind(expr.ChildMutable(), depth);
	if (result.HasError()) {
		return result;
	}
	// FIXME: We can also implement 'hello'::schema.custom_type; and pass by the schema down here.
	// Right now just considering its DEFAULT_SCHEMA always
	auto target_type = binder.BindLogicalType(expr.TargetType());
	// the children have been successfully resolved
	auto child = std::move(result.expression);
	if (expr.IsTryCast()) {
		if (ExpressionBinder::GetExpressionReturnType(*child) == target_type) {
			// no cast required: type matches
			return BindResult(std::move(child));
		}
		child = BoundCastExpression::AddCastToType(context, std::move(child), target_type, true);
		// TRY_CAST makes NULL of a value a domain rejects, which is no value of the domain, so its result has the base
		// type, and a column of the domain checks it when it is stored
		auto value_type = TypeCatalogEntry::StripDomains(target_type);
		if (value_type != target_type) {
			child = BoundCastExpression::AddCastToType(context, std::move(child), value_type);
		}
	} else {
		// otherwise add a cast to the target type
		child = BoundCastExpression::AddCastToType(context, std::move(child), target_type);
	}
	return BindResult(std::move(child));
}
} // namespace duckdb
