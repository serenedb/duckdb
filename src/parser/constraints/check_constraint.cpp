#include "duckdb/parser/constraints/check_constraint.hpp"

namespace duckdb {

CheckConstraint::CheckConstraint(unique_ptr<ParsedExpression> expression)
    : Constraint(ConstraintType::CHECK), expression(std::move(expression)) {
}

string CheckConstraint::ToString() const {
	return "CHECK(" + expression->ToString() + ")";
}

unique_ptr<Constraint> CheckConstraint::Copy() const {
	return make_uniq<CheckConstraint>(expression->Copy());
}

bool CheckConstraint::Equals(const Constraint &other) const {
	return Constraint::Equals(other) && ParsedExpression::Equals(expression, other.Cast<CheckConstraint>().expression);
}

} // namespace duckdb
