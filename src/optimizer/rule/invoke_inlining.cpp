#include "duckdb/optimizer/rule/invoke_inlining.hpp"

#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/scalar/generic_functions.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/optimizer/matcher/expression_matcher.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

namespace {

struct ColumnUse {
	idx_t references = 0;
	idx_t extracts = 0;
	bool captured = false;
};

enum class ParameterAction : uint8_t { KEEP, SUBSTITUTE, SPLIT };

bool IsCheap(const Expression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_PARAMETER:
	case ExpressionClass::BOUND_COLUMN_REF:
	case ExpressionClass::BOUND_REF:
		return true;
	default:
		return false;
	}
}

bool IsConstructor(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &function = expr.Cast<BoundFunctionExpression>();
	auto &name = function.Function().GetName();
	return (name == "list_value" || name == "struct_pack") && !function.GetChildren().empty();
}

bool IsInvoke(const BoundFunctionExpression &function) {
	return function.Function().GetName() == InvokeFun::Name && function.Function().HasBindLambdaCallback();
}

bool IsInvokedConstructor(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &function = expr.Cast<BoundFunctionExpression>();
	if (!IsInvoke(function)) {
		return false;
	}
	return IsConstructor(*function.GetChildren()[0]->Cast<BoundLambdaExpression>().LambdaExpr());
}

bool IsConstantExtract(const BoundFunctionExpression &function) {
	auto &name = function.Function().GetName();
	return (name == "list_extract" || name == "array_extract" || name == "struct_extract") &&
	       function.GetChildren()[1]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
}

void CountUses(const Expression &expr, vector<ColumnUse> &uses) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
		auto index = expr.Cast<BoundReferenceExpression>().Index();
		D_ASSERT(index < uses.size());
		uses[index].references++;
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &function = expr.Cast<BoundFunctionExpression>();
		auto &children = function.GetChildren();
		if (IsConstantExtract(function) && children[0]->GetExpressionClass() == ExpressionClass::BOUND_REF) {
			uses[children[0]->Cast<BoundReferenceExpression>().Index()].extracts++;
		}
		if (function.Function().HasBindLambdaCallback() && !function.Function().GetLazyArguments()) {
			for (idx_t i = 2; i < children.size(); i++) {
				if (children[i]->GetExpressionClass() == ExpressionClass::BOUND_REF) {
					uses[children[i]->Cast<BoundReferenceExpression>().Index()].captured = true;
				}
			}
		}
	}
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { CountUses(child, uses); });
}

bool CanInline(const BoundFunctionExpression &invoke, const vector<ColumnUse> &uses) {
	auto &children = invoke.GetChildren();
	const auto parameter_count = children[0]->Cast<BoundLambdaExpression>().ParameterCount();
	for (idx_t column = 0; column < parameter_count; column++) {
		auto &argument = *children[parameter_count - column];
		auto &use = uses[column];
		if (IsCheap(argument) || (use.references == 0 && !argument.IsVolatile())) {
			continue;
		}
		if (use.references != 1 || use.captured || argument.IsVolatile() ||
		    BoundCaseOperandExpression::HasFreeReference(argument)) {
			return false;
		}
	}
	return true;
}

unique_ptr<Expression> BindInvoke(ClientContext &context, cow_ptr<Expression> body, vector<Identifier> names,
                                  vector<unique_ptr<Expression>> parameters, vector<unique_ptr<Expression>> extra) {
	auto lambda = make_uniq<BoundLambdaExpression>(ExpressionType::LAMBDA, LogicalType::LAMBDA, std::move(body),
	                                               parameters.size());
	lambda->SetParameterNames(std::move(names));
	vector<unique_ptr<Expression>> arguments;
	arguments.reserve(parameters.size() + 1);
	arguments.push_back(std::move(lambda));
	for (auto &parameter : parameters) {
		arguments.push_back(std::move(parameter));
	}
	auto result = BindBuiltinScalarFunction(context, InvokeFun::Name, std::move(arguments));
	auto &children = result->GetChildrenMutable();
	for (auto &child : extra) {
		children.push_back(std::move(child));
	}
	return std::move(result);
}

void Inline(const BoundFunctionExpression &invoke, unique_ptr<Expression> &body) {
	auto &children = invoke.GetChildren();
	const idx_t parameter_count = children[0]->Cast<BoundLambdaExpression>().ParameterCount();
	ExpressionIterator::VisitExpressionClassMutable(body, ExpressionClass::BOUND_REF, [&](unique_ptr<Expression> &ref) {
		const auto column = ref->Cast<BoundReferenceExpression>().Index();
		ref = children[column < parameter_count ? parameter_count - column : column + 1]->Copy();
	});
}

unique_ptr<Expression> InvokeOperand(ClientContext &context, const BoundFunctionExpression &invoke,
                                     const vector<ColumnUse> &uses, unique_ptr<Expression> operand) {
	auto &children = invoke.GetChildren();
	auto &lambda = children[0]->Cast<BoundLambdaExpression>();
	const auto parameter_count = lambda.ParameterCount();
	vector<idx_t> columns(uses.size());
	idx_t column_count = 0;
	for (idx_t column = 0; column < uses.size(); column++) {
		columns[column] = column_count;
		column_count += uses[column].references > 0 ? 1 : 0;
	}
	ExpressionIterator::VisitExpressionClassMutable(operand, ExpressionClass::BOUND_REF,
	                                                [&](unique_ptr<Expression> &ref_expr) {
		                                                auto &ref = ref_expr->Cast<BoundReferenceExpression>();
		                                                ref_expr = ref.WithIndex(columns[ref.Index()]);
	                                                });
	vector<Identifier> names;
	vector<unique_ptr<Expression>> parameters;
	for (idx_t parameter = 0; parameter < parameter_count; parameter++) {
		if (uses[parameter_count - 1 - parameter].references > 0) {
			names.push_back(lambda.ParameterNames()[parameter]);
			parameters.push_back(children[parameter + 1]->Copy());
		}
	}
	vector<unique_ptr<Expression>> extra;
	for (idx_t column = parameter_count; column < uses.size(); column++) {
		if (uses[column].references > 0) {
			extra.push_back(children[column + 1]->Copy());
		}
	}
	return BindInvoke(context, std::move(operand), std::move(names), std::move(parameters), std::move(extra));
}

bool IsPredicate(const Expression &expr) {
	if (expr.GetReturnType().id() != LogicalTypeId::BOOLEAN) {
		return false;
	}
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CASE:
	case ExpressionClass::BOUND_CONJUNCTION:
	case ExpressionClass::BOUND_OPERATOR:
		return true;
	case ExpressionClass::BOUND_FUNCTION:
		return !expr.Cast<BoundFunctionExpression>().Function().HasBindLambdaCallback();
	default:
		return false;
	}
}

void SplitColumnBetween(unique_ptr<Expression> &expr) {
	if (expr->GetExpressionType() != ExpressionType::COMPARE_BETWEEN) {
		return;
	}
	auto &between = expr->Cast<BoundFunctionExpression>();
	auto &input = BoundBetweenExpression::InputMutable(between);
	if (input->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
		return;
	}
	auto lower = BoundComparisonExpression::Create(BoundBetweenExpression::LowerComparisonType(between), input->Copy(),
	                                               std::move(BoundBetweenExpression::LowerBoundMutable(between)));
	auto upper =
	    BoundComparisonExpression::Create(BoundBetweenExpression::UpperComparisonType(between), std::move(input),
	                                      std::move(BoundBetweenExpression::UpperBoundMutable(between)));
	expr = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(lower), std::move(upper));
}

void InlineOperands(ClientContext &context, const BoundFunctionExpression &invoke, unique_ptr<Expression> &expr) {
	if (IsPredicate(*expr)) {
		ExpressionIterator::EnumerateChildren(
		    *expr, [&](unique_ptr<Expression> &operand) { InlineOperands(context, invoke, operand); });
		SplitColumnBetween(expr);
		return;
	}
	vector<ColumnUse> uses(invoke.GetChildren().size() - 1);
	CountUses(*expr, uses);
	if (CanInline(invoke, uses) || BoundCaseOperandExpression::HasFreeReference(*expr)) {
		Inline(invoke, expr);
	} else {
		expr = InvokeOperand(context, invoke, uses, std::move(expr));
	}
}

} // namespace

InvokeInliningRule::InvokeInliningRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	auto func = make_uniq<FunctionExpressionMatcher>();
	func->function = make_uniq<SpecificFunctionMatcher>(InvokeFun::Name);
	func->policy = SetMatcher::Policy::SOME;
	root = std::move(func);
}

unique_ptr<Expression> InvokeInliningRule::Apply(LogicalOperator &op, vector<reference<Expression>> &bindings,
                                                 bool &changes_made, bool is_root) {
	auto &invoke = bindings[0].get().Cast<BoundFunctionExpression>();
	if (!IsInvoke(invoke)) {
		return nullptr;
	}
	auto &children = invoke.GetChildrenMutable();
	auto &lambda = children[0]->Cast<BoundLambdaExpression>();
	const idx_t parameter_count = lambda.ParameterCount();
	auto &body = *lambda.LambdaExpr();
	vector<ColumnUse> uses(children.size() - 1);
	CountUses(body, uses);
	const auto column_of = [&](idx_t parameter) {
		return parameter_count - 1 - parameter;
	};

	if (CanInline(invoke, uses)) {
		auto result = body.Copy();
		Inline(invoke, result);
		return result;
	}

	vector<ParameterAction> actions(parameter_count, ParameterAction::KEEP);
	vector<idx_t> first(parameter_count);
	idx_t new_count = 0;
	bool changed = false;
	for (idx_t parameter = 0; parameter < parameter_count; parameter++) {
		auto &argument = *children[parameter + 1];
		auto &use = uses[column_of(parameter)];
		first[parameter] = new_count;
		if (argument.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT ||
		    (use.references == 0 && !argument.IsVolatile())) {
			actions[parameter] = ParameterAction::SUBSTITUTE;
			changed = true;
		} else if (use.references > 0 && use.extracts == use.references && IsConstructor(argument)) {
			actions[parameter] = ParameterAction::SPLIT;
			new_count += argument.Cast<BoundFunctionExpression>().GetChildren().size();
			changed = true;
		} else {
			new_count++;
		}
	}
	vector<optional_idx> extra_columns(children.size() - 1 - parameter_count);
	idx_t extra_count = 0;
	for (idx_t i = 0; i < extra_columns.size(); i++) {
		if (uses[parameter_count + i].references == 0) {
			changed = true;
			continue;
		}
		extra_columns[i] = new_count + extra_count++;
	}

	if (!changed) {
		for (idx_t parameter = 0; parameter < parameter_count; parameter++) {
			auto &use = uses[column_of(parameter)];
			if (use.references == 0 || use.extracts != use.references ||
			    !IsInvokedConstructor(*children[parameter + 1])) {
				continue;
			}
			auto &inner = children[parameter + 1]->Cast<BoundFunctionExpression>();
			auto &inner_children = inner.GetChildrenMutable();
			auto &inner_lambda = inner_children[0]->Cast<BoundLambdaExpression>();
			const idx_t inner_parameter_count = inner_lambda.ParameterCount();
			const idx_t inner_columns = inner_children.size() - 1;
			vector<Identifier> capture_names;
			vector<unique_ptr<Expression>> captures;
			auto &inner_names = inner_lambda.ParameterNames();
			const auto existing_column = [&](const Expression &child) -> unique_ptr<Expression> {
				if (child.IsVolatile()) {
					return nullptr;
				}
				for (idx_t i = 1; i < inner_children.size(); i++) {
					if (!Expression::Equals(*inner_children[i], child)) {
						continue;
					}
					if (i > inner_parameter_count) {
						return make_uniq<BoundReferenceExpression>(inner_children[i]->GetAlias(), child.GetReturnType(),
						                                           i - 1);
					}
					return make_uniq<BoundReferenceExpression>(inner_names[i - 1], child.GetReturnType(),
					                                           inner_parameter_count - i);
				}
				for (idx_t i = 0; i < captures.size(); i++) {
					if (Expression::Equals(*captures[i], child)) {
						return make_uniq<BoundReferenceExpression>(capture_names[i], child.GetReturnType(),
						                                           inner_columns + i);
					}
				}
				return nullptr;
			};
			vector<unique_ptr<Expression>> floated_children;
			floated_children.reserve(children.size());
			floated_children.push_back(children[0]->Copy());
			for (idx_t i = 1; i < children.size(); i++) {
				if (i == parameter + 1) {
					floated_children.push_back(inner_lambda.LambdaExpr()->Copy());
					continue;
				}
				auto &child = children[i];
				auto reference = existing_column(*child);
				if (!reference) {
					capture_names.push_back(i <= parameter_count ? lambda.ParameterNames()[i - 1] : child->GetName());
					reference = make_uniq<BoundReferenceExpression>(capture_names.back(), child->GetReturnType(),
					                                                inner_columns + captures.size());
					captures.push_back(std::move(child));
				}
				floated_children.push_back(std::move(reference));
			}
			cow_ptr<Expression> floated = invoke.CopyWithChildren(std::move(floated_children));
			vector<Identifier> floated_names;
			vector<unique_ptr<Expression>> floated_parameters;
			for (idx_t i = captures.size(); i > 0; i--) {
				floated_names.push_back(std::move(capture_names[i - 1]));
				floated_parameters.push_back(std::move(captures[i - 1]));
			}
			for (idx_t i = inner_children.size() - 1; i > inner_parameter_count; i--) {
				floated_names.push_back(inner_children[i]->GetName());
				floated_parameters.push_back(std::move(inner_children[i]));
			}
			for (idx_t i = 1; i <= inner_parameter_count; i++) {
				floated_names.push_back(inner_names[i - 1]);
				floated_parameters.push_back(std::move(inner_children[i]));
			}
			QueryResult::DeduplicateColumns(floated_names);
			return BindInvoke(GetContext(), std::move(floated), std::move(floated_names), std::move(floated_parameters),
			                  {});
		}
		return nullptr;
	}

	auto &old_names = lambda.ParameterNames();
	D_ASSERT(old_names.size() == parameter_count);
	vector<Identifier> names;
	for (idx_t parameter = 0; parameter < parameter_count; parameter++) {
		switch (actions[parameter]) {
		case ParameterAction::KEEP:
			names.push_back(old_names[parameter]);
			break;
		case ParameterAction::SUBSTITUTE:
			break;
		case ParameterAction::SPLIT: {
			auto elements = children[parameter + 1]->Cast<BoundFunctionExpression>().GetChildren().size();
			for (idx_t i = 0; i < elements; i++) {
				names.emplace_back(old_names[parameter].GetIdentifierName() + "_" + to_string(i + 1));
			}
			break;
		}
		}
	}

	auto new_body = body.Copy();
	ExpressionIterator::VisitExpressionClassMutable(
	    new_body, ExpressionClass::BOUND_REF, [&](unique_ptr<Expression> &ref_expr) {
		    auto &ref = ref_expr->Cast<BoundReferenceExpression>();
		    const auto column = ref.Index();
		    if (column >= parameter_count) {
			    ref_expr = ref.WithIndex(extra_columns[column - parameter_count].GetIndex());
			    return;
		    }
		    const auto parameter = parameter_count - 1 - column;
		    auto &argument = *children[parameter + 1];
		    switch (actions[parameter]) {
		    case ParameterAction::KEEP:
			    ref_expr = ref.WithIndex(new_count - 1 - first[parameter]);
			    return;
		    case ParameterAction::SUBSTITUTE:
			    ref_expr = argument.Copy();
			    return;
		    case ParameterAction::SPLIT: {
			    auto &constructor = argument.Cast<BoundFunctionExpression>();
			    auto &elements = constructor.GetChildren();
			    vector<unique_ptr<Expression>> references;
			    references.reserve(elements.size());
			    for (idx_t i = 0; i < elements.size(); i++) {
				    const auto position = first[parameter] + i;
				    references.push_back(make_uniq<BoundReferenceExpression>(
				        names[position], elements[i]->GetReturnType(), new_count - 1 - position));
			    }
			    ref_expr = constructor.CopyWithChildren(std::move(references));
			    return;
		    }
		    }
	    });

	vector<unique_ptr<Expression>> parameters;
	parameters.reserve(new_count);
	for (idx_t parameter = 0; parameter < parameter_count; parameter++) {
		switch (actions[parameter]) {
		case ParameterAction::KEEP:
			parameters.push_back(std::move(children[parameter + 1]));
			break;
		case ParameterAction::SUBSTITUTE:
			break;
		case ParameterAction::SPLIT:
			for (auto &element : children[parameter + 1]->Cast<BoundFunctionExpression>().GetChildrenMutable()) {
				parameters.push_back(std::move(element));
			}
			break;
		}
	}
	vector<unique_ptr<Expression>> extra;
	extra.reserve(extra_count);
	for (idx_t i = 0; i < extra_columns.size(); i++) {
		if (extra_columns[i].IsValid()) {
			extra.push_back(std::move(children[parameter_count + 1 + i]));
		}
	}
	return BindInvoke(GetContext(), std::move(new_body), std::move(names), std::move(parameters), std::move(extra));
}

void InvokeInliningRule::InlinePredicate(ClientContext &context, unique_ptr<Expression> &predicate) {
	if (predicate->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION ||
	    predicate->GetExpressionType() == ExpressionType::OPERATOR_NOT) {
		ExpressionIterator::EnumerateChildren(*predicate,
		                                      [&](unique_ptr<Expression> &child) { InlinePredicate(context, child); });
		return;
	}
	if (predicate->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return;
	}
	auto &invoke = predicate->Cast<BoundFunctionExpression>();
	auto &children = invoke.GetChildren();
	if (!IsInvoke(invoke) ||
	    std::any_of(children.begin() + 1, children.end(), [](const unique_ptr<Expression> &argument) {
		    return argument->IsVolatile() || argument->HasSubquery();
	    })) {
		return;
	}
	auto body = children[0]->Cast<BoundLambdaExpression>().LambdaExpr()->Copy();
	InlinePredicate(context, body);
	if (!IsPredicate(*body)) {
		vector<ColumnUse> uses(children.size() - 1);
		CountUses(*body, uses);
		if (!CanInline(invoke, uses)) {
			return;
		}
	}
	InlineOperands(context, invoke, body);
	predicate = std::move(body);
}

} // namespace duckdb
