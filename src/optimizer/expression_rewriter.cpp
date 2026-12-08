#include "duckdb/optimizer/expression_rewriter.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/fault_points.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/function/scalar/generic_functions.hpp"
#include "duckdb/function/scalar/generic_common.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/optimizer/rule/contains_to_in_clause.hpp"
#include "duckdb/optimizer/rule/distinct_aggregate_optimizer.hpp"
#include "duckdb/optimizer/rule/empty_needle_removal.hpp"
#include "duckdb/optimizer/rule/equal_or_null_simplification.hpp"
#include "duckdb/optimizer/rule/in_clause_simplification.hpp"
#include "duckdb/optimizer/rule/invoke_inlining.hpp"
#include "duckdb/optimizer/rule/join_dependent_filter.hpp"
#include "duckdb/optimizer/rule/list.hpp"
#include "duckdb/optimizer/rule/monotone_preimage.hpp"
#include "duckdb/optimizer/rule/predicate_factoring.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"

#include <absl/algorithm/container.h>
#include <absl/cleanup/cleanup.h>
#include <absl/time/clock.h>

namespace duckdb {

vector<unique_ptr<Rule>> ExpressionRewriter::CreateDefaultRules(ExpressionRewriter &rewriter) {
	vector<unique_ptr<Rule>> rules;
	rules.push_back(make_uniq<ConstantFoldingRule>(rewriter));
	rules.push_back(make_uniq<ConcatFlatteningRule>(rewriter));
	rules.push_back(make_uniq<StructExtractStructPackFoldingRule>(rewriter));
	rules.push_back(make_uniq<ListExtractListValueFoldingRule>(rewriter));
	rules.push_back(make_uniq<InvokeInliningRule>(rewriter));
	rules.push_back(make_uniq<ListTransformUnrollingRule>(rewriter));
	rules.push_back(make_uniq<DistributivityRule>(rewriter));
	rules.push_back(make_uniq<ArithmeticSimplificationRule>(rewriter));
	rules.push_back(make_uniq<LeastGreatestSimplificationRule>(rewriter));
	rules.push_back(make_uniq<CaseSimplificationRule>(rewriter));
	rules.push_back(make_uniq<ConjunctionSimplificationRule>(rewriter));
	rules.push_back(make_uniq<OrRangeMergeRule>(rewriter));
	rules.push_back(make_uniq<DatePartSimplificationRule>(rewriter));
	rules.push_back(make_uniq<MonotonePredicateRule>(rewriter));
	rules.push_back(make_uniq<DateTruncSimplificationRule>(rewriter));
	rules.push_back(make_uniq<ComparisonSimplificationRule>(rewriter));
	rules.push_back(make_uniq<BetweenNullSimplificationRule>(rewriter));
	rules.push_back(make_uniq<BetweenCastSimplificationRule>(rewriter));
	rules.push_back(make_uniq<RowComparisonSimplificationRule>(rewriter));
	rules.push_back(make_uniq<InClauseSimplificationRule>(rewriter));
	rules.push_back(make_uniq<InEnumSimplificationRule>(rewriter));
	rules.push_back(make_uniq<EnumCompareSimplificationRule>(rewriter));
	rules.push_back(make_uniq<EqualOrNullSimplification>(rewriter));
	rules.push_back(make_uniq<MoveConstantsRule>(rewriter));
	rules.push_back(make_uniq<MoveUnaryMinusRule>(rewriter));
	rules.push_back(make_uniq<MonotonePreimageRule>(rewriter));
	rules.push_back(make_uniq<LikeOptimizationRule>(rewriter));
	rules.push_back(make_uniq<StringPrefixRule>(rewriter));
	rules.push_back(make_uniq<InstrPrefixRule>(rewriter));
	rules.push_back(make_uniq<OrderedAggregateOptimizer>(rewriter));
	rules.push_back(make_uniq<DistinctAggregateOptimizer>(rewriter));
	rules.push_back(make_uniq<DistinctWindowedOptimizer>(rewriter));
	rules.push_back(make_uniq<RegexOptimizationRule>(rewriter));
	rules.push_back(make_uniq<RegexpReplaceExtractRule>(rewriter));
	rules.push_back(make_uniq<EmptyNeedleRemovalRule>(rewriter));
	rules.push_back(make_uniq<NoopReplaceRemovalRule>(rewriter));
	rules.push_back(make_uniq<EnumComparisonRule>(rewriter));
	rules.push_back(make_uniq<JoinDependentFilterRule>(rewriter));
	rules.push_back(make_uniq<TimeStampComparison>(rewriter));
	rules.push_back(make_uniq<PredicateFactoringRule>(rewriter));
	rules.push_back(make_uniq<ListComprehensionRewriteRule>(rewriter));
	rules.push_back(make_uniq<ContainsToInClauseRule>(rewriter));
	rules.push_back(make_uniq<NotComparisonSimplificationRule>(rewriter));
	rules.push_back(make_uniq<NotConjunctionSimplificationRule>(rewriter));
	rules.push_back(make_uniq<NotConstantOrNullSimplificationRule>(rewriter));

#ifdef DEBUG
	for (auto &rule : rules) {
		// root not defined in rule
		D_ASSERT(rule->root);
	}
#endif
	return rules;
}

const vector<unique_ptr<Rule>> &ExpressionRewriter::GetRules() {
	if (!rules.empty()) {
		return rules;
	}
	auto &client_data = ClientData::Get(context);
	CallOnce(client_data.default_expression_rewriter_once, [&]() {
		auto default_rewriter = make_uniq<ExpressionRewriter>(context);
		default_rewriter->rules = CreateDefaultRules(*default_rewriter);
		client_data.default_expression_rewriter = std::move(default_rewriter);
	});
	return client_data.default_expression_rewriter->rules;
}

void ExpressionRewriter::AddRule(unique_ptr<Rule> rule) {
	D_ASSERT(rule->root);
	rules.push_back(std::move(rule));
	rule_sets.clear();
}

struct RewriteFrame {
	reference<unique_ptr<Expression>> expr;
	bool is_root;
	bool children_visited;
	optional_idx parent_frame;
	RewriteState state;
};

static bool ApplyRule(LogicalOperator &op, const vector<reference<Rule>> &rules, unique_ptr<Expression> &expr,
                      bool is_root, RewriteState &state) {
	vector<reference<Expression>> bindings;
	for (auto &rule : rules) {
		if (rule.get().folds_constants && (state.child_not_foldable || !expr->IsFoldable())) {
			state.not_foldable = true;
			continue;
		}
		bindings.clear();
		if (rule.get().root->Match(*expr, bindings)) {
			// the rule matches! try to apply it
			bool rule_made_change = false;
#ifdef D_ASSERT_IS_ENABLED
			auto return_type = expr->GetReturnType();
#endif
			auto result = rule.get().Apply(op, bindings, rule_made_change, is_root, state);
			if (result) {
				D_ASSERT(result->GetReturnType() != return_type ||
				         result->GetReturnType().EqualsIncludingCollation(return_type));
				// the base node changed: the rule applied changes
				if (expr->HasAlias()) {
					result->SetAlias(expr->GetAlias());
				}
				if ((expr->GetRewriteGuard() == RewriteGuard::SCORED ||
				     expr->GetRewriteGuard() == RewriteGuard::DERIVED) &&
				    result->GetRewriteGuard() == RewriteGuard::NONE) {
					result->SetRewriteGuard(expr->GetRewriteGuard());
				}
				expr = std::move(result);
				return true;
			}
			if (rule_made_change) {
				return true;
			}
			// else nothing changed, continue to the next rule
		}
	}
	return false;
}

static void CollectChildren(Expression &expr, vector<reference<unique_ptr<Expression>>> &children) {
	children.clear();
	ExpressionIterator::EnumerateChildren(expr, [&](unique_ptr<Expression> &child) { children.push_back(child); });
}

vector<reference<Rule>> ExpressionRewriter::SelectRules(ExpressionClass expression_class,
                                                        ExpressionType expression_type,
                                                        optional_ptr<const Identifier> function_name) {
	vector<reference<Rule>> result;
	for (auto &rule : GetRules()) {
		if ((derives_filters || !rule->derives_filters) &&
		    rule->root->CanMatch(expression_class, expression_type, function_name)) {
			result.push_back(*rule);
		}
	}
	return result;
}

const vector<reference<Rule>> &ExpressionRewriter::RulesFor(const Expression &expr) {
	const auto expression_class = expr.GetExpressionClass();
	const auto expression_type = expr.GetExpressionType();
	auto [rule_set, inserted] =
	    rule_sets.try_emplace(static_cast<uint32_t>(derives_filters) << 16 |
	                          static_cast<uint32_t>(expression_class) << 8 | static_cast<uint32_t>(expression_type));
	if (expression_class != ExpressionClass::BOUND_FUNCTION) {
		if (inserted) {
			rule_set->second.rules = SelectRules(expression_class, expression_type, nullptr);
		}
		return rule_set->second.rules;
	}
	auto &name = expr.Cast<BoundFunctionExpression>().Function().GetName();
	auto [function_rules, function_inserted] = rule_set->second.function_rules.try_emplace(name);
	if (function_inserted) {
		function_rules->second = SelectRules(expression_class, expression_type, name);
	}
	return function_rules->second;
}

unique_ptr<Expression> ExpressionRewriter::ApplyRules(LogicalOperator &op, unique_ptr<Expression> expr,
                                                      bool &changes_made, bool is_root) {
	vector<RewriteFrame> stack;
	vector<reference<unique_ptr<Expression>>> children;
	stack.push_back({expr, is_root, false});

	while (!stack.empty()) {
		SDB_IF_FAILURE("slow_expression_rewrite") {
			absl::SleepFor(absl::Milliseconds(1));
		}
		context.FastInterruptCheck();
		auto &frame = stack.back();
		auto &current_expr = frame.expr.get();
		D_ASSERT(current_expr);
		if (!frame.children_visited) {
			frame.children_visited = true;
			frame.state = RewriteState {frame.state.parent};
			// Rewrite the subtree bottom-up so parent rules see already-simplified children.
			CollectChildren(*current_expr, children);
			const RewriteState child_state {current_expr.get()};
			const optional_idx parent_frame(stack.size() - 1);
			for (idx_t i = children.size(); i > 0; i--) {
				stack.push_back({children[i - 1], false, false, parent_frame, child_state});
			}
			continue;
		}
		if (RewriteLambdaBody(op, *current_expr)) {
			changes_made = true;
		}
		if (ApplyRule(op, RulesFor(*current_expr), current_expr, frame.is_root, frame.state)) {
			changes_made = true;
			frame.children_visited = false;
			continue;
		}
		if (frame.parent_frame.IsValid()) {
			auto &parent_state = stack[frame.parent_frame.GetIndex()].state;
			parent_state.child_not_foldable |= frame.state.not_foldable;
			parent_state.child_throws |= frame.state.throws;
		}
		stack.pop_back();
	}
	return expr;
}

bool ExpressionRewriter::RewriteLambdaBody(LogicalOperator &op, Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &function = expr.Cast<BoundFunctionExpression>();
	if (!function.Function().HasBindLambdaCallback()) {
		return false;
	}
	auto &children = function.GetChildrenMutable();
	auto child = absl::c_find_if(children, [](const unique_ptr<Expression> &child) {
		return child->GetExpressionClass() == ExpressionClass::BOUND_LAMBDA;
	});
	D_ASSERT(child != children.end());
	auto &lambda = (*child)->Cast<BoundLambdaExpression>();
	bool changed = false;
	cow_ptr<Expression> body = ApplyRules(op, lambda.LambdaExpr()->Copy(), changed);
	if (!changed) {
		return false;
	}
	lambda.SetLambdaExpr(body);
	function.BindInfoMutable().write().Cast<LambdaFunctionData>().SetLambdaExpression(std::move(body));
	return true;
}

unique_ptr<Expression> ExpressionRewriter::ConstantOrNull(ClientContext &context, unique_ptr<Expression> child,
                                                          Value value) {
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(child));
	return ConstantOrNull(context, std::move(children), std::move(value));
}

unique_ptr<Expression> ExpressionRewriter::ConstantOrNull(ClientContext &context,
                                                          vector<unique_ptr<Expression>> children, Value value) {
	for (auto &child : children) {
		if (child->GetReturnType().id() == LogicalTypeId::SQLNULL) {
			// an untyped NULL child folds the call before its types are resolved: keep the type of the constant
			return make_uniq<BoundConstantExpression>(Value(value.type()));
		}
	}
	children.insert(children.begin(), make_uniq<BoundConstantExpression>(std::move(value)));
	// constant_or_null has the type of the leading constant, also when a typed NULL child folds the call
	return BindBuiltinScalarExpression(context, ConstantOrNullFun::Name, std::move(children));
}

void ExpressionRewriter::VisitOperator(LogicalOperator &op) {
	VisitOperatorChildren(op);
	this->op = &op;

	if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
		// For FILTER we want to ensure we always visit the split predicates
		// Rewrites can add more predicates, so we need to loop
		auto &filter = op.Cast<LogicalFilter>();
		for (auto &expression : filter.expressions) {
			InvokeInliningRule::InlinePredicate(context, expression);
		}
		idx_t visited_until = 0;
		do {
			for (idx_t i = visited_until; i < filter.expressions.size(); i++) {
				VisitExpression(&filter.expressions[i]);
			}
			visited_until = filter.expressions.size();
		} while (LogicalFilter::SplitPredicates(filter.expressions));
	} else {
		VisitOperatorExpressions(op);
	}
}

void ExpressionRewriter::VisitOperatorWithoutDerivation(LogicalOperator &op) {
	derives_filters = false;
	absl::Cleanup restore = [&] {
		derives_filters = true;
	};
	VisitOperator(op);
}

void ExpressionRewriter::VisitExpression(unique_ptr<Expression> *expression) {
	bool changes_made = false;
	*expression = ApplyRules(*op, std::move(*expression), changes_made, true);
}

ClientContext &Rule::GetContext() const {
	return rewriter.context;
}

} // namespace duckdb
