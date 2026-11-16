//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/select_bind_state.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/planner/bound_query_node.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/group_by_node.hpp"

namespace duckdb {
class BindContext;
class ColumnRefExpression;

struct SelectExpressionEquality {
	using skip_absl_hash_eq_consistent = void;

	SelectExpressionEquality() = default;
	SelectExpressionEquality(const BindContext &bind_context, bool case_sensitive)
	    : bind_context(bind_context), case_sensitive(case_sensitive) {
	}

	bool operator()(const const_reference<ParsedExpression> &a, const const_reference<ParsedExpression> &b) const {
		return a.get().Equals(b.get()) && !TellsApart(a.get(), b.get());
	}

	bool TellsApart(const ParsedExpression &a, const ParsedExpression &b) const;
	bool TellsApart(const ColumnRefExpression &colref, const Identifier &name) const;

	optional_ptr<const BindContext> bind_context;
	bool case_sensitive = false;
};

template <class T>
using select_expression_map_t = unordered_map<const_reference<ParsedExpression>, T,
                                              ExpressionHashFunction<ParsedExpression>, SelectExpressionEquality>;

//! Bind state during a SelectNode
struct SelectBindState {
	// Mapping of (alias -> index) and a mapping of (Expression -> index) for the SELECT list
	identifier_map_t<idx_t> alias_map;
	select_expression_map_t<idx_t> projection_map;
	//! The original unparsed expressions. This is exported after binding, because the binding might change the
	//! expressions (e.g. when a * clause is present)
	vector<unique_ptr<ParsedExpression>> original_expressions;
	vector<unique_ptr<ParsedExpression>> unbound_groups;
	select_expression_map_t<ProjectionIndex> group_map;
	//! Searched forms of repeatable groups containing CASE. Exact group keys take precedence.
	select_expression_map_t<ProjectionIndex> searched_case_groups;
	identifier_map_t<ProjectionIndex> group_alias_map;
	//! Whether any group is an expression other than a plain column reference
	bool has_compound_groups = false;
	unordered_map<ProjectionIndex, ProjectionIndex> collated_groups;
	unordered_set<idx_t> used_group_aliases;
	unordered_map<idx_t, unique_ptr<Expression>> constant_aliases;

public:
	void Initialize(const BindContext &bind_context, bool case_sensitive);
	void SetCaseSensitiveAliases(bool case_sensitive);
	void RegisterCaseGroup(const ParsedExpression &parsed, const Expression &bound, ProjectionIndex index);
	static unique_ptr<ParsedExpression> SearchedCaseGroupKey(const ParsedExpression &expr);

	unique_ptr<ParsedExpression> BindAlias(idx_t index);
	void ReferenceAlias(idx_t index);
	bool IsExpandedColumn(idx_t index) const {
		return index + 1 < expanded_column_indices.size() &&
		       expanded_column_indices[index + 1].GetIndex() - expanded_column_indices[index].GetIndex() != 1;
	}

	void SetExpressionIsVolatile(idx_t index);
	void SetExpressionHasSubquery(idx_t index);

	bool AliasHasSubquery(idx_t index) const;

	void AddExpandedColumn(idx_t expand_count);
	void AddRegularColumn();
	ProjectionIndex GetFinalIndex(idx_t index) const;

private:
	//! The set of referenced aliases
	unordered_set<idx_t> referenced_aliases;
	//! The set of expressions that is volatile
	unordered_set<idx_t> volatile_expressions;
	//! The set of expressions that contains a subquery
	unordered_set<idx_t> subquery_expressions;
	//! Column indices after expansion of Expanded expressions (e.g. UNNEST(STRUCT) clauses)
	vector<ProjectionIndex> expanded_column_indices;
};

} // namespace duckdb
