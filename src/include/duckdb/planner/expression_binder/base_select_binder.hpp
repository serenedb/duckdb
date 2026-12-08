//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/base_select_binder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/expression_map.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb {
class BoundColumnRefExpression;
class WindowExpression;

class BoundSelectNode;
struct BoundUnnestNode;

class FunctionalDependencies {
public:
	void Add(const Expression &expression);
	void Remove(const Expression &expression);
	bool IsDependent(const Expression &expression) const;

private:
	hash_t Visit(const Expression &expression, bool &dependent) const;

private:
	unordered_map<hash_t, vector<reference<const Expression>>> dependencies;
};

//! The BaseSelectBinder is the base binder of the SELECT, HAVING and QUALIFY binders. It can bind aggregates and window
//! functions.
class BaseSelectBinder : public ExpressionBinder {
	friend class ColumnQualifier;

public:
	BaseSelectBinder(Binder &binder, ClientContext &context, BoundSelectNode &node);

	bool BoundAggregates() {
		return bound_aggregate;
	}
	void ResetBindings() {
		this->bound_aggregate = false;
		this->bound_columns.clear();
	}

	static bool IsFunctionallyDependent(const unique_ptr<Expression> &expr, const vector<reference<Expression>> &deps);

protected:
	BindResult BindExpression(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth,
	                          bool root_expression = false) override;

	BindResult BindAggregate(FunctionExpression &expr, AggregateFunctionCatalogEntry &function, idx_t depth) override;
	unique_ptr<Expression> BindAggregateInput(const ParsedExpression &input, idx_t depth, ErrorData &error) override;

	BindResult BindGroupingFunction(OperatorExpression &op, idx_t depth) override;

	//! Binds a WINDOW expression and returns the result.
	virtual BindResult BindWindowExpression(WindowExpression &expr, idx_t depth);
	virtual BindResult BindColumnRef(unique_ptr<ParsedExpression> &expr_ptr, idx_t depth, bool root_expression);

	//! Rewrites a qualified COUNT or supplies its already-bound row-presence argument
	unique_ptr<ParsedExpression> TryRewriteQualifiedCountStar(const ParsedExpression &expr,
	                                                          unique_ptr<Expression> &presence);

	ProjectionIndex TryBindGroup(ParsedExpression &expr);
	ProjectionIndex FindGroup(ParsedExpression &expr);
	bool MatchesGroup(ParsedExpression &expr) override;
	bool MatchesGroupWithoutSubquery(ParsedExpression &expr) override;
	bool HasCompoundGroups() override;
	unique_ptr<Expression> TryBindCasePredicate(ParsedExpression &predicate, idx_t depth) override;
	bool ClaimsAlias(ColumnRefExpression &colref) override;
	BindResult BindGroup(ParsedExpression &expr, idx_t depth, ProjectionIndex group_index);
	unique_ptr<Expression> BindRowValue(const ParsedExpression &value, bool aggregate_input, bool window_input,
	                                    ErrorData &error) override;
	virtual BoundUnnestNode &RowValues(bool window_input);

protected:
	bool inside_window = false;
	bool inside_aggregate = false;
	bool bound_aggregate = false;
	bool inside_aggregate_filter = false;

	BoundSelectNode &node;
};

} // namespace duckdb
