//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/expression_rewriter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/optimizer/rule.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/unordered_map.hpp"

namespace duckdb {
class ClientContext;

//! The ExpressionRewriter performs a set of fixed rewrite rules on the expressions that occur in a SQL statement
class ExpressionRewriter : public LogicalOperatorVisitor {
public:
	explicit ExpressionRewriter(ClientContext &context) : context(context) {
	}

public:
	ClientContext &context;

public:
	void VisitOperator(LogicalOperator &op) override;
	void VisitExpression(unique_ptr<Expression> *expression) override;
	void VisitOperatorWithoutDerivation(LogicalOperator &op);

	//! Adds a custom rule; a rewriter with custom rules skips the default rule set
	void AddRule(unique_ptr<Rule> rule);

	// Generates either a constant_or_null(child) expression
	static unique_ptr<Expression> ConstantOrNull(ClientContext &context, unique_ptr<Expression> child, Value value);
	static unique_ptr<Expression> ConstantOrNull(ClientContext &context, vector<unique_ptr<Expression>> children,
	                                             Value value);

	optional_ptr<Expression> CurrentParent() const {
		return current_parent;
	}

private:
	struct RuleSet {
		vector<reference<Rule>> rules;
		identifier_map_t<vector<reference<Rule>>> function_rules;
	};

	//! Returns the custom rules if any were added, otherwise the default rules shared by the client context
	const vector<unique_ptr<Rule>> &GetRules();
	//! Creates the default rules, which only use the rewriter to reach its client context
	static vector<unique_ptr<Rule>> CreateDefaultRules(ExpressionRewriter &rewriter);

	//! Apply a set of rules to a specific expression
	unique_ptr<Expression> ApplyRules(LogicalOperator &op, const vector<rewrite_barrier_t> &barriers,
	                                  unique_ptr<Expression> expr, bool &changes_made, bool is_root = false);
	const vector<reference<Rule>> &RulesFor(const Expression &expr);
	vector<reference<Rule>> SelectRules(ExpressionClass expression_class, ExpressionType expression_type,
	                                    optional_ptr<const Identifier> function_name);

	//! The set of rules as known by the Expression Rewriter
	vector<unique_ptr<Rule>> rules;
	optional_ptr<LogicalOperator> op;
	optional_ptr<Expression> current_parent;
	vector<rewrite_barrier_t> to_apply_barriers;
	bool derives_filters = true;
	unordered_map<uint32_t, RuleSet> rule_sets;
};

} // namespace duckdb
