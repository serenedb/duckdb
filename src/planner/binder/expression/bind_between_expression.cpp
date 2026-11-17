#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/enums/sql_compatibility.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {

static bool TryOrderConstantBounds(ClientContext &context, unique_ptr<Expression> &lower,
                                   unique_ptr<Expression> &upper) {
	if (!lower->IsFoldable() || !upper->IsFoldable()) {
		return false;
	}
	auto in_order =
	    BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHANOREQUALTO, lower->Copy(), upper->Copy());
	Value value;
	if (!ExpressionExecutor::TryEvaluateFoldable(context, *in_order, value) || value.IsNull()) {
		return false;
	}
	if (!BooleanValue::Get(value)) {
		std::swap(lower, upper);
	}
	return true;
}

static bool IsColumnOrConstant(const Expression &expr) {
	reference<const Expression> source(expr);
	while (BoundCastExpression::IsCast(source)) {
		source = BoundCastExpression::Child(source.get().Cast<BoundFunctionExpression>());
	}
	switch (source.get().GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_PARAMETER:
		return true;
	default:
		return false;
	}
}

static unique_ptr<Expression> CreateOrderedBound(ExpressionType comparison_type, const Expression &left,
                                                 const Expression &right) {
	auto result = make_uniq<BoundCaseExpression>(left.GetReturnType());
	auto add_check = [&](const Expression &bound, const Expression &other) {
		BoundCaseCheck check;
		check.when_expr = BoundComparisonExpression::Create(comparison_type, bound.Copy(), other.Copy());
		check.then_expr = bound.Copy();
		result->CaseChecksMutable().push_back(std::move(check));
	};
	add_check(left, right);
	add_check(right, left);
	result->ElseMutable() = make_uniq<BoundConstantExpression>(Value(left.GetReturnType()));
	return std::move(result);
}

static void OrderBounds(unique_ptr<Expression> &lower, unique_ptr<Expression> &upper) {
	auto least = CreateOrderedBound(ExpressionType::COMPARE_LESSTHANOREQUALTO, *lower, *upper);
	upper = CreateOrderedBound(ExpressionType::COMPARE_GREATERTHANOREQUALTO, *lower, *upper);
	lower = std::move(least);
}

static unique_ptr<Expression> InvokeSymmetricBetween(ClientContext &context, unique_ptr<Expression> input,
                                                     unique_ptr<Expression> lower, unique_ptr<Expression> upper) {
	const Identifier input_name("input");
	const Identifier lower_name("lower");
	const Identifier upper_name("upper");
	auto input_ref = make_uniq<BoundReferenceExpression>(input_name, input->GetReturnType(), idx_t(2));
	unique_ptr<Expression> lower_ref =
	    make_uniq<BoundReferenceExpression>(lower_name, lower->GetReturnType(), idx_t(1));
	unique_ptr<Expression> upper_ref =
	    make_uniq<BoundReferenceExpression>(upper_name, upper->GetReturnType(), idx_t(0));
	OrderBounds(lower_ref, upper_ref);
	auto body = BoundBetweenExpression::Create(context, std::move(input_ref), std::move(lower_ref),
	                                           std::move(upper_ref), true, true);
	auto lambda =
	    make_uniq<BoundLambdaExpression>(ExpressionType::LAMBDA, LogicalType::LAMBDA, std::move(body), idx_t(3));
	lambda->SetParameterNames({input_name, lower_name, upper_name});

	vector<unique_ptr<Expression>> arguments;
	arguments.push_back(std::move(lambda));
	arguments.push_back(std::move(input));
	arguments.push_back(std::move(lower));
	arguments.push_back(std::move(upper));
	FunctionBinder function_binder(context);
	return function_binder.BindScalarFunction(Identifier::DefaultSchema(), "invoke", std::move(arguments));
}

bool ExpressionBinder::ComparesRowBounds(const BetweenExpression &expr) const {
	return Catalog::DefaultCompatibility(context) == SqlCompatibility::POSTGRES &&
	       expr.Input().GetExpressionClass() == ExpressionClass::FUNCTION &&
	       expr.Input().Cast<FunctionExpression>().FunctionName() == "row";
}

BindResult ExpressionBinder::BindExpression(BetweenExpression &expr, idx_t depth) {
	if (ComparesRowBounds(expr)) {
		const auto compare = [&](ExpressionType type, const ParsedExpression &bound) {
			auto comparison = make_uniq<ComparisonExpression>(type, expr.Input().Copy(), bound.Copy());
			comparison->SetQueryLocation(expr.GetQueryLocation());
			return comparison;
		};
		const auto compare_bounds = [&](const ParsedExpression &lower, const ParsedExpression &upper) {
			return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
			                                        compare(ExpressionType::COMPARE_GREATERTHANOREQUALTO, lower),
			                                        compare(ExpressionType::COMPARE_LESSTHANOREQUALTO, upper));
		};
		unique_ptr<ParsedExpression> bounds = compare_bounds(expr.LowerBound(), expr.UpperBound());
		if (expr.IsSymmetric()) {
			bounds = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(bounds),
			                                          compare_bounds(expr.UpperBound(), expr.LowerBound()));
		}
		return Bind(bounds, depth);
	}

	// first try to bind the children of the case expression
	ErrorData error;
	auto input = BindChild(expr.InputMutable(), depth, error);
	auto lower = BindChild(expr.LowerBoundMutable(), depth, error);
	auto upper = BindChild(expr.UpperBoundMutable(), depth, error);
	if (error.HasError()) {
		return BindResult(std::move(error));
	}

	auto input_sql_type = ExpressionBinder::GetExpressionReturnType(*input);
	auto lower_sql_type = ExpressionBinder::GetExpressionReturnType(*lower);
	auto upper_sql_type = ExpressionBinder::GetExpressionReturnType(*upper);

	// cast the input types to the same type
	// now obtain the result type of the input types
	LogicalType input_type;
	const auto decimal_width_limit = binder.GetDecimalWidthLimit();
	if (!BoundComparisonExpression::TryBindComparison(context, input_sql_type, lower_sql_type, input_type,
	                                                  expr.GetExpressionType(), decimal_width_limit)) {
		throw BinderException(expr,
		                      "Cannot mix values of type %s and %s in BETWEEN clause - an explicit cast is required",
		                      input_sql_type.ToString(), lower_sql_type.ToString());
	}
	if (!BoundComparisonExpression::TryBindComparison(context, input_type, upper_sql_type, input_type,
	                                                  expr.GetExpressionType(), decimal_width_limit)) {
		throw BinderException(expr,
		                      "Cannot mix values of type %s and %s in BETWEEN clause - an explicit cast is required",
		                      input_type.ToString(), upper_sql_type.ToString());
	}
	// add casts (if necessary)
	input = BoundCastExpression::AddCastToType(context, std::move(input), input_type);
	lower = BoundCastExpression::AddCastToType(context, std::move(lower), input_type);
	upper = BoundCastExpression::AddCastToType(context, std::move(upper), input_type);
	// handle collation
	PushCollation(context, input, input_type);
	PushCollation(context, lower, input_type);
	PushCollation(context, upper, input_type);

	if (expr.IsSymmetric() && !TryOrderConstantBounds(context, lower, upper)) {
		if (!IsColumnOrConstant(*lower) || !IsColumnOrConstant(*upper)) {
			return BindResult(InvokeSymmetricBetween(context, std::move(input), std::move(lower), std::move(upper)));
		}
		OrderBounds(lower, upper);
	}

	if (input->GetExpressionType() == ExpressionType::BOUND_COLUMN_REF) {
		// the input is a column reference and can be copied cheaply: create two comparisons
		// the reason we do this is that individual comparisons are easier to handle in optimizers
		// if both comparisons remain they will be folded together again into a single BETWEEN in the optimizer
		auto left_compare = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		                                                      input->Copy(), std::move(lower));
		auto right_compare = BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHANOREQUALTO,
		                                                       std::move(input), std::move(upper));
		return BindResult(make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
		                                                        std::move(left_compare), std::move(right_compare)));
	} else {
		// expression has side effects: we cannot duplicate it
		// create a bound_between directly
		return BindResult(
		    BoundBetweenExpression::Create(context, std::move(input), std::move(lower), std::move(upper), true, true));
	}
}

} // namespace duckdb
