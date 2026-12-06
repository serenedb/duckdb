
#include "duckdb/optimizer/rule/constant_folding.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

namespace duckdb {

//! The ConstantFoldingExpressionMatcher matches on any expression a constant can replace if it is foldable
class ConstantFoldingExpressionMatcher : public FoldableConstantMatcher {
public:
	bool Match(Expression &expr, vector<reference<Expression>> &bindings) override {
		if (!CanMatch(expr.GetExpressionClass(), expr.GetExpressionType(), nullptr)) {
			return false;
		}
		bindings.push_back(expr);
		return true;
	}
	bool CanMatch(ExpressionClass expression_class, ExpressionType expression_type,
	              optional_ptr<const Identifier> function_name) const override {
		// we also do not match on ConstantExpressions, because we cannot fold those any further
		return expression_type != ExpressionType::VALUE_CONSTANT &&
		       FoldableConstantMatcher::CanMatch(expression_class, expression_type, function_name);
	}
};

ConstantFoldingRule::ConstantFoldingRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	auto op = make_uniq<ConstantFoldingExpressionMatcher>();
	root = std::move(op);
	folds_constants = true;
}

unique_ptr<Expression> ConstantFoldingRule::Fold(ClientContext &context, const Expression &expr) {
	// use an ExpressionExecutor to execute the expression
	Value result_value;
	if (!ExpressionExecutor::TryEvaluateFoldable(context, expr, result_value)) {
		return nullptr;
	}
	D_ASSERT(result_value.type().InternalType() == expr.GetReturnType().InternalType());
	// now get the value from the result vector and insert it back into the plan as a constant expression
	return make_uniq<BoundConstantExpression>(result_value);
}

unique_ptr<Expression> ConstantFoldingRule::TryFold(ClientContext &context, Expression &expr) {
	ConstantFoldingExpressionMatcher matcher;
	vector<reference<Expression>> bindings;
	if (!matcher.Match(expr, bindings) || !expr.IsFoldable()) {
		return nullptr;
	}
	return Fold(context, expr);
}

unique_ptr<Expression> ConstantFoldingRule::Apply(LogicalOperator &op, vector<reference<Expression>> &bindings,
                                                  bool &changes_made, bool is_root) {
	return TryFold(GetContext(), bindings[0].get());
}

unique_ptr<Expression> ConstantFoldingRule::Apply(LogicalOperator &op, vector<reference<Expression>> &bindings,
                                                  bool &changes_made, bool is_root, RewriteState &state) {
	return Fold(GetContext(), bindings[0].get());
}

} // namespace duckdb
