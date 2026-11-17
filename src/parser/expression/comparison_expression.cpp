#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/common/stack_depth.hpp"

#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"

namespace duckdb {

bool ComparisonExpression::IsRowConstructor(const ParsedExpression &expression) {
	reference<const ParsedExpression> current = expression;
	while (current.get().GetExpressionClass() == ExpressionClass::CAST &&
	       !current.get().Cast<CastExpression>().IsTryCast()) {
		current = current.get().Cast<CastExpression>().Child();
	}
	return current.get().GetExpressionClass() == ExpressionClass::FUNCTION &&
	       current.get().Cast<FunctionExpression>().FunctionName() == "row";
}

unique_ptr<ParsedExpression> ComparisonExpression::ValueComparison(ExpressionType type,
                                                                   unique_ptr<ParsedExpression> left,
                                                                   unique_ptr<ParsedExpression> right) {
	if (type == ExpressionType::COMPARE_EQUAL) {
		type = ExpressionType::COMPARE_NOT_DISTINCT_FROM;
	} else if (type == ExpressionType::COMPARE_NOTEQUAL && IsRowConstructor(*left) && IsRowConstructor(*right)) {
		type = ExpressionType::COMPARE_DISTINCT_FROM;
	}
	if (type == ExpressionType::COMPARE_NOT_DISTINCT_FROM || type == ExpressionType::COMPARE_DISTINCT_FROM) {
		return make_uniq<ComparisonExpression>(type, std::move(left), std::move(right));
	}
	return FunctionCall(type, std::move(left), std::move(right));
}

unique_ptr<ParsedExpression> ComparisonExpression::FunctionCall(ExpressionType type, unique_ptr<ParsedExpression> left,
                                                                unique_ptr<ParsedExpression> right) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(std::move(left));
	arguments.push_back(std::move(right));
	return make_uniq<FunctionExpression>(QualifiedName("system", "main", Identifier(ExpressionTypeToOperator(type))),
	                                     std::move(arguments));
}

ComparisonExpression::ComparisonExpression() : ParsedExpression(ExpressionType::INVALID, ExpressionClass::COMPARISON) {
}

ComparisonExpression::ComparisonExpression(ExpressionType type) : ParsedExpression(type, ExpressionClass::COMPARISON) {
}

ComparisonExpression::ComparisonExpression(ExpressionType type, unique_ptr<ParsedExpression> left,
                                           unique_ptr<ParsedExpression> right)
    : ParsedExpression(type, ExpressionClass::COMPARISON), left(std::move(left)), right(std::move(right)) {
}

string ComparisonExpression::ToString() const {
	StackDepth::Check();
	return ToString<ParsedExpression>(type, Left(), Right());
}

} // namespace duckdb
