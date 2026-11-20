////////////////////////////////////////////////////////////////////////////////
/// DISCLAIMER
///
/// Copyright 2026 SereneDB GmbH, Berlin, Germany
///
/// Licensed under the Apache License, Version 2.0 (the "License");
/// you may not use this file except in compliance with the License.
/// You may obtain a copy of the License at
///
///     http://www.apache.org/licenses/LICENSE-2.0
///
/// Unless required by applicable law or agreed to in writing, software
/// distributed under the License is distributed on an "AS IS" BASIS,
/// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
/// See the License for the specific language governing permissions and
/// limitations under the License.
///
/// Copyright holder is SereneDB GmbH, Berlin, Germany
////////////////////////////////////////////////////////////////////////////////

#include "catch.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/filter/zonemap_checker.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

namespace {

class ZonemapCheckerCase {
public:
	ZonemapCheckerCase(ClientContext &context_p, const LogicalType &type_p, const vector<string> &ordered_values)
	    : context(context_p), type(type_p) {
		for (auto &value : ordered_values) {
			constants.push_back(Value(value).DefaultCastAs(type));
		}
		for (idx_t min_idx = 0; min_idx < constants.size(); min_idx++) {
			for (idx_t max_idx = min_idx; max_idx < constants.size(); max_idx++) {
				auto range = BaseStatistics::FromConstant(constants[min_idx]);
				range.Merge(BaseStatistics::FromConstant(constants[max_idx]));
				AddStatistics(std::move(range));
			}
		}
		AddStatistics(BaseStatistics::CreateEmpty(type));
		auto unknown_range = BaseStatistics::CreateUnknown(type);
		unknown_range.Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
		AddStatistics(std::move(unknown_range));
		constants.emplace_back(type);
	}

	unique_ptr<Expression> Column() const {
		return make_uniq<BoundReferenceExpression>(type, idx_t(0));
	}

	unique_ptr<Expression> Comparison(ExpressionType comparison, const Value &constant) const {
		return BoundComparisonExpression::Create(comparison, Column(), make_uniq<BoundConstantExpression>(constant));
	}

	unique_ptr<Expression> FlippedComparison(ExpressionType comparison, const Value &constant) const {
		return BoundComparisonExpression::Create(comparison, make_uniq<BoundConstantExpression>(constant), Column());
	}

	unique_ptr<Expression> Between(const Value &lower, const Value &upper, bool lower_inclusive,
	                               bool upper_inclusive) const {
		return BoundBetweenExpression::Create(context, Column(), make_uniq<BoundConstantExpression>(lower),
		                                      make_uniq<BoundConstantExpression>(upper), lower_inclusive,
		                                      upper_inclusive);
	}

	static unique_ptr<Expression> Not(unique_ptr<Expression> child) {
		return make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_NOT, LogicalType::BOOLEAN, std::move(child));
	}

	FilterPropagateResult Walk(const Expression &expression, const BaseStatistics &stats) const {
		return ExpressionFilter::CheckExpressionStatistics(context, expression, stats);
	}

	void RequireWalkVerdicts(const Expression &expression) const {
		INFO(expression.ToString());
		auto checker = ZonemapChecker::Compile(expression);
		REQUIRE(checker->IsFullyCompiled());
		for (auto &stats : statistics) {
			RequireVerdict(stats, checker->Check(stats, context), Walk(expression, stats));
		}
	}

	void RequireWalkVerdictsAlsoNegated(unique_ptr<Expression> expression) const {
		RequireWalkVerdicts(*expression);
		RequireWalkVerdicts(*Not(std::move(expression)));
	}

	void RequireConjunctionVerdicts(const Expression &conjunction,
	                                const vector<const_reference<Expression>> &children) const {
		INFO(conjunction.ToString());
		auto checker = ZonemapChecker::Compile(conjunction);
		REQUIRE(checker->IsFullyCompiled());
		for (auto &stats : statistics) {
			const auto verdict = checker->Check(stats, context);
			auto expected = Walk(conjunction, stats);
			if (expected == FilterPropagateResult::NO_PRUNING_POSSIBLE &&
			    ChildrenProve(conjunction.GetExpressionType(), children, stats, verdict)) {
				expected = verdict;
			}
			RequireVerdict(stats, verdict, expected);
		}
	}

private:
	bool ChildrenProve(ExpressionType conjunction_type, const vector<const_reference<Expression>> &children,
	                   const BaseStatistics &stats, FilterPropagateResult verdict) const {
		idx_t always_true = 0;
		idx_t true_or_null = 0;
		for (auto &child : children) {
			const auto child_verdict = Walk(child.get(), stats);
			if (child_verdict == FilterPropagateResult::FILTER_ALWAYS_TRUE) {
				always_true++;
			} else if (child_verdict == FilterPropagateResult::FILTER_TRUE_OR_NULL) {
				true_or_null++;
			}
		}
		if (conjunction_type == ExpressionType::CONJUNCTION_OR) {
			return verdict == FilterPropagateResult::FILTER_ALWAYS_TRUE && always_true > 0;
		}
		return verdict == FilterPropagateResult::FILTER_TRUE_OR_NULL && always_true + true_or_null == children.size();
	}

	void AddStatistics(BaseStatistics stats) {
		auto with_nulls = stats.Copy();
		with_nulls.SetHasNull();
		statistics.push_back(std::move(stats));
		statistics.push_back(std::move(with_nulls));
	}

	static void RequireVerdict(const BaseStatistics &stats, FilterPropagateResult verdict,
	                           FilterPropagateResult expected) {
		if (verdict != expected) {
			FAIL(stats.ToString() << ": " << EnumUtil::ToString(verdict) << " instead of "
			                      << EnumUtil::ToString(expected));
		}
	}

public:
	ClientContext &context;
	LogicalType type;
	vector<Value> constants;

private:
	vector<BaseStatistics> statistics;
};

void RequireWalkVerdictsForType(ClientContext &context, const LogicalType &type, const vector<string> &ordered_values) {
	const ZonemapCheckerCase checks(context, type, ordered_values);
	auto &constants = checks.constants;
	for (auto &constant : constants) {
		for (auto comparison : {ExpressionType::COMPARE_EQUAL, ExpressionType::COMPARE_NOTEQUAL,
		                        ExpressionType::COMPARE_LESSTHAN, ExpressionType::COMPARE_LESSTHANOREQUALTO,
		                        ExpressionType::COMPARE_GREATERTHAN, ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		                        ExpressionType::COMPARE_DISTINCT_FROM, ExpressionType::COMPARE_NOT_DISTINCT_FROM}) {
			checks.RequireWalkVerdictsAlsoNegated(checks.Comparison(comparison, constant));
			checks.RequireWalkVerdictsAlsoNegated(checks.FlippedComparison(comparison, constant));
		}
		for (auto &upper : constants) {
			for (auto lower_inclusive : {false, true}) {
				for (auto upper_inclusive : {false, true}) {
					checks.RequireWalkVerdictsAlsoNegated(
					    checks.Between(constant, upper, lower_inclusive, upper_inclusive));
				}
			}
		}
	}
	for (idx_t listed = 1; listed < (idx_t(1) << constants.size()); listed++) {
		vector<Value> values;
		for (idx_t i = constants.size(); i > 0; i--) {
			if (listed & (idx_t(1) << (i - 1))) {
				values.push_back(constants[i - 1]);
			}
		}
		auto repeated_values = values;
		repeated_values.insert(repeated_values.end(), values.begin(), values.end());
		auto values_and_untyped_null = values;
		values_and_untyped_null.emplace_back();
		checks.RequireWalkVerdictsAlsoNegated(ExpressionFilter::CreateInExpression(checks.Column(), std::move(values)));
		checks.RequireWalkVerdictsAlsoNegated(
		    ExpressionFilter::CreateInExpression(checks.Column(), std::move(repeated_values)));
		checks.RequireWalkVerdictsAlsoNegated(
		    ExpressionFilter::CreateInExpression(checks.Column(), std::move(values_and_untyped_null)));
	}
	for (auto null_check : {ExpressionType::OPERATOR_IS_NULL, ExpressionType::OPERATOR_IS_NOT_NULL}) {
		checks.RequireWalkVerdictsAlsoNegated(ExpressionFilter::CreateNullCheckExpression(checks.Column(), null_check));
	}
	if (type.id() == LogicalTypeId::BOOLEAN) {
		checks.RequireWalkVerdictsAlsoNegated(checks.Column());
	}
}

} // namespace

TEST_CASE("Compiled zonemap checks give the verdicts of the statistics walk", "[zonemap]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	RequireWalkVerdictsForType(context, LogicalType::BOOLEAN, {"false", "true"});
	RequireWalkVerdictsForType(context, LogicalType::TINYINT, {"-128", "-127", "0", "127"});
	RequireWalkVerdictsForType(context, LogicalType::SMALLINT, {"-32768", "0", "1", "32767"});
	RequireWalkVerdictsForType(context, LogicalType::INTEGER, {"-1", "0", "1", "3"});
	RequireWalkVerdictsForType(context, LogicalType::BIGINT,
	                           {"-9223372036854775808", "-9223372036854775807", "0", "9223372036854775807"});
	RequireWalkVerdictsForType(context, LogicalType::UTINYINT, {"0", "1", "2", "255"});
	RequireWalkVerdictsForType(context, LogicalType::USMALLINT, {"0", "1", "2", "65535"});
	RequireWalkVerdictsForType(context, LogicalType::UINTEGER, {"0", "1", "2", "4294967295"});
	RequireWalkVerdictsForType(context, LogicalType::UBIGINT, {"0", "1", "2", "18446744073709551615"});
	RequireWalkVerdictsForType(
	    context, LogicalType::HUGEINT,
	    {"-170141183460469231731687303715884105727", "0", "1", "170141183460469231731687303715884105727"});
	RequireWalkVerdictsForType(context, LogicalType::UHUGEINT,
	                           {"0", "1", "2", "340282366920938463463374607431768211455"});
	RequireWalkVerdictsForType(context, LogicalType::FLOAT, {"-inf", "-1.5", "0", "nan"});
	RequireWalkVerdictsForType(context, LogicalType::DOUBLE, {"-1.5", "0", "inf", "nan"});
	RequireWalkVerdictsForType(context, LogicalType::DATE, {"1992-01-01", "1992-01-02", "1992-01-03", "2020-02-29"});
	RequireWalkVerdictsForType(context, LogicalType::INTERVAL, {"1 day", "30 days", "1 month", "1 year"});
	RequireWalkVerdictsForType(context, LogicalType::DECIMAL(18, 2), {"-1.50", "0.00", "0.01", "99999.99"});
	RequireWalkVerdictsForType(context, LogicalType::DECIMAL(60, 2),
	                           {"-123456789012345678901234567890123456789012345678.25", "-1.00", "0.00",
	                            "98765432109876543210987654321098765432109876.50"});
	RequireWalkVerdictsForType(context, LogicalType::VARCHAR, {"", "apple", "bbbbbbbbbbbb", "bbbbbbbbbbbbcc"});
	RequireWalkVerdictsForType(context, LogicalType::LIST(LogicalType::INTEGER), {"[1]", "[1, 2]", "[2]"});
}

TEST_CASE("Compiled zonemap checks of conjunctions prune at least what the statistics walk prunes", "[zonemap]") {
	DuckDB db(nullptr);
	Connection con(db);
	const ZonemapCheckerCase checks(*con.context, LogicalType::BIGINT, {"0", "1", "2"});
	vector<unique_ptr<Expression>> leaves;
	leaves.push_back(checks.Comparison(ExpressionType::COMPARE_EQUAL, Value::BIGINT(1)));
	leaves.push_back(checks.Comparison(ExpressionType::COMPARE_EQUAL, Value(LogicalType::BIGINT)));
	leaves.push_back(
	    ExpressionFilter::CreateInExpression(checks.Column(), vector<Value> {Value::BIGINT(0), Value::BIGINT(1)}));
	leaves.push_back(ZonemapCheckerCase::Not(leaves.back()->Copy()));
	leaves.push_back(ExpressionFilter::CreateNullCheckExpression(checks.Column(), ExpressionType::OPERATOR_IS_NULL));
	leaves.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	leaves.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(false)));
	leaves.push_back(make_uniq<BoundConstantExpression>(Value(LogicalType::BOOLEAN)));
	for (auto &first : leaves) {
		for (auto &second : leaves) {
			for (auto &third : leaves) {
				for (auto type : {ExpressionType::CONJUNCTION_AND, ExpressionType::CONJUNCTION_OR}) {
					const BoundConjunctionExpression conjunction(
					    type, make_uniq<BoundConjunctionExpression>(type, first->Copy(), second->Copy()),
					    third->Copy());
					checks.RequireConjunctionVerdicts(conjunction, {*first, *second, *third});
				}
			}
		}
	}
}

TEST_CASE("Compiled zonemap checks follow the value of a dynamic filter", "[zonemap]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;
	auto filter_data = make_shared_ptr<DynamicFilterData>(ExpressionType::COMPARE_LESSTHAN, Value::BIGINT(0));
	auto dynamic_filter = CreateDynamicFilterExpression(filter_data, LogicalType::BIGINT);
	auto optional_filter = CreateOptionalFilterExpression(dynamic_filter->Copy(), LogicalType::BIGINT);
	auto dynamic_checker = ZonemapChecker::Compile(*dynamic_filter);
	auto optional_checker = ZonemapChecker::Compile(*optional_filter);
	REQUIRE(dynamic_checker->IsFullyCompiled());
	REQUIRE(optional_checker->IsFullyCompiled());
	const auto stats = BaseStatistics::FromConstant(Value::BIGINT(1));
	const auto require_verdict = [&](FilterPropagateResult expected) {
		REQUIRE(ExpressionFilter::CheckExpressionStatistics(context, *dynamic_filter, stats) == expected);
		REQUIRE(ExpressionFilter::CheckExpressionStatistics(context, *optional_filter, stats) == expected);
		REQUIRE(dynamic_checker->Check(stats, context) == expected);
		REQUIRE(optional_checker->Check(stats, context) == expected);
	};
	require_verdict(FilterPropagateResult::NO_PRUNING_POSSIBLE);
	filter_data->SetValue(Value::BIGINT(2));
	require_verdict(FilterPropagateResult::FILTER_ALWAYS_TRUE);
	filter_data->SetValue(Value::BIGINT(1));
	require_verdict(FilterPropagateResult::FILTER_ALWAYS_FALSE);
	filter_data->SetValue(Value::INTEGER(2));
	require_verdict(FilterPropagateResult::NO_PRUNING_POSSIBLE);
	filter_data->Reset();
	require_verdict(FilterPropagateResult::NO_PRUNING_POSSIBLE);
}

} // namespace duckdb
