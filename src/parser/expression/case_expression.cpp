#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"

namespace duckdb {

CaseExpression::CaseExpression() : ParsedExpression(ExpressionType::CASE_EXPR, ExpressionClass::CASE) {
}

string CaseExpression::ToString() const {
	return ToString<CaseExpression, ParsedExpression>(*this, operand.get());
}

void CaseExpression::Serialize(Serializer &serializer) const {
	ParsedExpression::Serialize(serializer);
	const auto keeps_operand = serializer.ShouldSerialize(StorageVersion::SDB_V1);
	if (operand && !keeps_operand) {
		vector<CaseCheck> checks;
		checks.reserve(case_checks.size());
		for (auto &check : case_checks) {
			const auto type =
			    ComparisonExpression::ValueComparison(ExpressionType::COMPARE_EQUAL, *operand, *check.when_expr);
			checks.push_back({make_uniq<ComparisonExpression>(type, operand->Copy(), check.when_expr->Copy()),
			                  check.then_expr->Copy()});
		}
		serializer.WritePropertyWithDefault<vector<CaseCheck>>(200, "case_checks", checks);
	} else {
		serializer.WritePropertyWithDefault<vector<CaseCheck>>(200, "case_checks", case_checks);
	}
	serializer.WritePropertyWithDefault<unique_ptr<ParsedExpression>>(201, "else_expr", else_expr);
	if (keeps_operand) {
		serializer.WritePropertyWithDefault<unique_ptr<ParsedExpression>>(16586, "operand", operand);
	}
}

unique_ptr<ParsedExpression> CaseExpression::Deserialize(Deserializer &deserializer) {
	auto result = duckdb::unique_ptr<CaseExpression>(new CaseExpression());
	deserializer.ReadPropertyWithDefault<vector<CaseCheck>>(200, "case_checks", result->case_checks);
	deserializer.ReadPropertyWithDefault<unique_ptr<ParsedExpression>>(201, "else_expr", result->else_expr);
	deserializer.ReadPropertyWithDefault<unique_ptr<ParsedExpression>>(16586, "operand", result->operand);
	return std::move(result);
}

} // namespace duckdb
