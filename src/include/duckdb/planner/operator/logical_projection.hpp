//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_projection.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include <span>

#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

//! LogicalProjection represents the projection list in a SELECT clause
class LogicalProjection : public LogicalOperator {
public:
	LogicalPlanSQLExportResult ToSQL(LogicalPlanSQLExportContext &context,
	                                 const LogicalPlanVerificationPath &path) override;

	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_PROJECTION;

public:
	LogicalProjection(TableIndex table_index, vector<unique_ptr<Expression>> select_list);

	TableIndex table_index;

public:
	//! Projects every column of the child unchanged
	static unique_ptr<LogicalProjection> CreateIdentity(TableIndex table_index, unique_ptr<LogicalOperator> child);
	static unique_ptr<LogicalProjection> CreateResolvedIdentity(TableIndex table_index,
	                                                            unique_ptr<LogicalOperator> child);

	vector<ColumnBinding> GetColumnBindings() override;
	void Serialize(Serializer &serializer) const override;
	static unique_ptr<LogicalOperator> Deserialize(Deserializer &deserializer);

	vector<TableIndex> GetTableIndex() const override;
	string GetName() const override;

	const Expression &GetExpression(ColumnBinding binding) const;
	const Expression &GetExpression(ProjectionIndex proj_index) const;
	bool ReachesExpressionPushdown() const;

	static optional_ptr<LogicalProjection> Writable(optional_ptr<LogicalOperator> op);
	template <class F>
	static bool TryInline(optional_ptr<LogicalOperator> op, std::span<unique_ptr<Expression>> inputs, F &&input_of);
	static bool TryInline(optional_ptr<LogicalOperator> op, std::span<unique_ptr<Expression>> inputs, TableIndex table);
	static bool TryInlineChild(LogicalOperator &op);
	static bool TryInlineChild(LogicalOperator &op, const unordered_set<TableIndex> &children);

protected:
	void ResolveTypes() override;
};

template <class F>
bool LogicalProjection::TryInline(optional_ptr<LogicalOperator> op, std::span<unique_ptr<Expression>> inputs,
                                  F &&input_of) {
	auto projection = Writable(op);
	return projection &&
	       ExpressionIterator::TryInline<BoundColumnRefExpression>(projection->expressions, inputs, input_of);
}

} // namespace duckdb
