#include "duckdb/optimizer/rule/concat_flattening.hpp"

#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar/string_functions.hpp"
#include "duckdb/optimizer/matcher/expression_matcher.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

bool ConcatFlatteningRule::IsConcatOperator(const BoundFunctionExpression &function) {
	static const auto concat_bind = ConcatOperatorFun::GetFunction().GetBindCallback();
	auto &definition = function.Function().GetDefinition();
	return function.IsOperator() && definition && definition->GetBindCallback() == concat_bind;
}

namespace {

bool IsConcatOperator(const Expression &expr, const LogicalType &type) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || expr.GetReturnType() != type) {
		return false;
	}
	return ConcatFlatteningRule::IsConcatOperator(expr.Cast<BoundFunctionExpression>());
}

bool HasNestedConcatOperator(const Expression &expr, const LogicalType &type) {
	if (!IsConcatOperator(expr, type)) {
		return false;
	}
	for (auto &child : expr.Cast<BoundFunctionExpression>().GetChildren()) {
		if (IsConcatOperator(*child, type)) {
			return true;
		}
	}
	return false;
}

void CollectConcatOperands(unique_ptr<Expression> &expr, const LogicalType &type,
                           vector<unique_ptr<Expression>> &operands) {
	vector<reference<unique_ptr<Expression>>> stack;
	stack.push_back(expr);
	while (!stack.empty()) {
		auto &current = stack.back().get();
		stack.pop_back();
		if (!IsConcatOperator(*current, type)) {
			operands.push_back(std::move(current));
			continue;
		}
		auto &children = current->Cast<BoundFunctionExpression>().GetChildrenMutable();
		for (idx_t i = children.size(); i > 0; i--) {
			stack.push_back(children[i - 1]);
		}
	}
}

} // namespace

ConcatFlatteningRule::ConcatFlatteningRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	auto func = make_uniq<FunctionExpressionMatcher>();
	func->function = make_uniq<SpecificFunctionMatcher>(ConcatOperatorFun::Name);
	func->policy = SetMatcher::Policy::SOME;
	root = std::move(func);
}

unique_ptr<Expression> ConcatFlatteningRule::Apply(LogicalOperator &op, vector<reference<Expression>> &bindings,
                                                   bool &changes_made, bool is_root) {
	RewriteState state;
	return Apply(op, bindings, changes_made, is_root, state);
}

unique_ptr<Expression> ConcatFlatteningRule::Apply(LogicalOperator &op, vector<reference<Expression>> &bindings,
                                                   bool &changes_made, bool is_root, RewriteState &state) {
	auto &concat = bindings[0].get().Cast<BoundFunctionExpression>();
	auto type = concat.GetReturnType();
	if (!HasNestedConcatOperator(concat, type) || (state.parent && IsConcatOperator(*state.parent, type))) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> operands;
	for (auto &child : concat.GetChildrenMutable()) {
		CollectConcatOperands(child, type, operands);
	}
	FunctionBinder binder(GetContext());
	auto result = binder.BindScalarFunction(concat.Function().GetDefinition(), std::move(operands), true);
	if (result->GetReturnType() != type) {
		return BoundCastExpression::AddCastToType(GetContext(), std::move(result), type);
	}
	return result;
}

} // namespace duckdb
