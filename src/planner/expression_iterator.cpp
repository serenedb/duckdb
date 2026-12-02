#include "duckdb/planner/expression_iterator.hpp"

#include "duckdb/planner/expression/bound_lambda_expression.hpp"

namespace duckdb {

static void ReplaceExpressionInPlace(unique_ptr<Expression> &expr, const Expression &target,
                                     const Expression &replacement) {
	if (expr->Equals(target)) {
		expr = replacement.Copy();
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<Expression> &child) { ReplaceExpressionInPlace(child, target, replacement); });
}

unique_ptr<Expression> ExpressionIterator::ReplaceExpression(const Expression &expr, const Expression &target,
                                                             const Expression &replacement) {
	auto result = expr.Copy();
	ReplaceExpressionInPlace(result, target, replacement);
	return result;
}

bool ExpressionIterator::IsComputed(const Expression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_REF:
		return false;
	default:
		return true;
	}
}

bool ExpressionIterator::CapturesErrors(const Expression &expr, bool lazy_arguments) {
	const auto expression_type = expr.GetExpressionType();
	if (expression_type == ExpressionType::OPERATOR_TRY || expression_type == ExpressionType::OPERATOR_HAS_ERROR) {
		return true;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA) {
		return lazy_arguments && CapturesErrors(*expr.Cast<BoundLambdaExpression>().LambdaExpr(), lazy_arguments);
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		lazy_arguments = lazy_arguments || expr.Cast<BoundFunctionExpression>().Function().GetLazyArguments();
	}
	return AnyChild(expr, [&](const Expression &child) { return CapturesErrors(child, lazy_arguments); });
}

} // namespace duckdb
