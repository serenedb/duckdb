#include "duckdb/planner/expression_iterator.hpp"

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

bool ExpressionIterator::CapturesErrors(const Expression &expr) {
	const auto expression_type = expr.GetExpressionType();
	return expression_type == ExpressionType::OPERATOR_TRY || expression_type == ExpressionType::OPERATOR_HAS_ERROR ||
	       AnyChild(expr, [](const Expression &child) { return CapturesErrors(child); });
}

} // namespace duckdb
