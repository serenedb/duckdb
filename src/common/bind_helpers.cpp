#include "duckdb/common/bind_helpers.hpp"
#include "duckdb/common/common.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression_binder/relation_binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/main/config.hpp"

#include <numeric>

namespace duckdb {

Value ConvertVectorToValue(vector<Value> set) {
	if (set.empty()) {
		return Value::LIST(LogicalType::BOOLEAN, std::move(set));
	}
	return Value::LIST(std::move(set));
}

idx_t ParseBytesArg(Context &context, const Identifier &name, const Value &arg) {
	if (arg.IsNull()) {
		throw BinderException("NULL is not supported as a valid option for COPY option \"%s\"",
		                      StringUtil::Upper(name.GetIdentifierName()));
	}
	optional_idx result;
	if (arg.type().id() == LogicalTypeId::VARCHAR) {
		result = DBConfig::ParseMemoryLimit(arg.ToString());
	} else {
		auto cast_arg = arg.TryCastAs(context, LogicalType::UBIGINT);
		if (!cast_arg) {
			throw BinderException("Unable to parse bytes from \"%s\" for copy option \"%s\" ", arg.ToString(),
			                      StringUtil::Upper(name.GetIdentifierName()));
		}
		auto bytes = cast_arg->GetValue<idx_t>();
		if (bytes != DConstants::INVALID_INDEX) {
			result = bytes;
		}
	}
	if (!result.IsValid()) {
		// e.g. '-1' or 'none', which ParseMemoryLimit parses as unlimited
		throw BinderException("Copy option \"%s\" must be a valid size, not \"%s\"",
		                      StringUtil::Upper(name.GetIdentifierName()), arg.ToString());
	}
	return result.GetIndex();
}

vector<bool> ParseColumnList(const vector<Value> &set, const vector<Identifier> &names, const Identifier &option_name) {
	vector<bool> result;

	if (set.empty()) {
		throw BinderException("%s expects a column list or * as parameter", option_name);
	}
	// list of options: parse the list
	identifier_map_t<bool> option_map;
	for (idx_t i = 0; i < set.size(); i++) {
		option_map[Identifier(set[i].ToString())] = false;
	}
	result.resize(names.size(), false);
	for (idx_t i = 0; i < names.size(); i++) {
		auto entry = option_map.find(names[i]);
		if (entry != option_map.end()) {
			result[i] = true;
			entry->second = true;
		}
	}
	for (auto &entry : option_map) {
		if (!entry.second) {
			throw BinderException("%s expected to find %s, but it was not found in the table", option_name,
			                      entry.first.c_str());
		}
	}
	return result;
}

vector<bool> ParseColumnList(const Value &value, const vector<Identifier> &names, const Identifier &option_name) {
	vector<bool> result;

	// Only accept a list of arguments
	if (value.type().id() != LogicalTypeId::LIST) {
		// Support a single argument if it's '*'
		if (value.type().id() == LogicalTypeId::VARCHAR && value.GetValue<string>() == "*") {
			result.resize(names.size(), true);
			return result;
		}
		throw BinderException("%s expects a column list or * as parameter", option_name);
	}
	if (value.IsNull()) {
		throw BinderException("%s expects a column list or * as parameter, it can't be a NULL value", option_name);
	}
	auto &children = ListValue::GetChildren(value);
	// accept '*' as single argument
	if (children.size() == 1 && children[0].type().id() == LogicalTypeId::VARCHAR &&
	    children[0].GetValue<string>() == "*") {
		result.resize(names.size(), true);
		return result;
	}
	return ParseColumnList(children, names, option_name);
}

vector<idx_t> ParseColumnsOrdered(const vector<Value> &set, const vector<Identifier> &names,
                                  const Identifier &option_name, bool case_sensitive) {
	vector<idx_t> result;

	if (set.empty()) {
		throw BinderException("%s expects a column list or * as parameter", option_name);
	}

	// Maps option to bool indicating if its found and the index in the original set
	identifier_map_t<pair<bool, idx_t>> option_map(0, IdentifierHashFunction(case_sensitive),
	                                               IdentifierEquality(case_sensitive));
	for (idx_t i = 0; i < set.size(); i++) {
		const auto [it, inserted] = option_map.emplace(make_pair(set[i].ToString(), make_pair(false, i)));
		if (!inserted) {
			throw BinderException("%s does now allow duplicate columns (found: %s)", option_name, set[i].ToString());
		}
	}
	result.resize(option_map.size());

	for (idx_t i = 0; i < names.size(); i++) {
		auto entry = option_map.find(names[i]);
		if (entry != option_map.end()) {
			result[entry->second.second] = i;
			entry->second.first = true;
		}
	}
	for (auto &entry : option_map) {
		if (!entry.second.first) {
			throw BinderException("%s expected to find %s, but it was not found in the table", option_name,
			                      entry.first.c_str());
		}
	}
	return result;
}

vector<idx_t> ParseColumnsOrdered(const Value &value, const vector<Identifier> &names, const Identifier &option_name,
                                  bool case_sensitive) {
	vector<idx_t> result;

	// Only accept a list of arguments
	if (value.type().id() != LogicalTypeId::LIST) {
		// Support a single argument if it's '*'
		if (value.type().id() == LogicalTypeId::VARCHAR && value.GetValue<string>() == "*") {
			result.resize(names.size(), 0);
			std::iota(std::begin(result), std::end(result), 0);
			return result;
		}
		throw BinderException("%s expects a column list or * as parameter", option_name);
	}
	auto &children = ListValue::GetChildren(value);
	// accept '*' as single argument
	if (children.size() == 1 && children[0].type().id() == LogicalTypeId::VARCHAR &&
	    children[0].GetValue<string>() == "*") {
		result.resize(names.size(), 0);
		std::iota(std::begin(result), std::end(result), 0);
		return result;
	}
	return ParseColumnsOrdered(children, names, option_name, case_sensitive);
}

vector<BoundOrderByNode> BindOrderByNodes(Binder &binder, TableIndex table_index, const Identifier &alias,
                                          const vector<Identifier> &names, const vector<LogicalType> &types,
                                          vector<OrderByNode> &orders) {
	auto child_binder = Binder::CreateBinder(binder.context, &binder);
	child_binder->bind_context.AddGenericBinding(table_index, alias, names, types);
	RelationBinder expr_binder(*child_binder, binder.context, "ORDER_BY");
	vector<BoundOrderByNode> bound_orders;
	for (auto &order : orders) {
		auto expression = expr_binder.Bind(order.expression);
		ExpressionBinder::PushCollation(binder.context, expression, expression->GetReturnType());
		bound_orders.emplace_back(order.type, order.null_order, std::move(expression));
	}
	return bound_orders;
}

vector<BoundOrderByNode> ParseOrderByColumns(Binder &binder, const vector<Value> &set,
                                             const BoundStatement &bound_statement) {
	// Parse
	vector<string> order_by_strings;
	for (auto &value : set) {
		order_by_strings.push_back(value.ToString());
	}
	const auto order_by_clause = StringUtil::Join(order_by_strings, ", ");
	auto parsed_orders = Parser(binder.context).ParseOrderList(order_by_clause);

	// Bind
	auto &config = DBConfig::GetConfig(binder.context);
	for (auto &parsed_order : parsed_orders) {
		parsed_order.type = config.ResolveOrder(binder.context, parsed_order.type);
		parsed_order.null_order = config.ResolveNullOrder(binder.context, parsed_order.type, parsed_order.null_order);
	}
	auto bound_orders = BindOrderByNodes(binder, binder.GenerateTableIndex(), "__copy_input", bound_statement.names,
	                                     bound_statement.types, parsed_orders);

	// Convert BoundColumnRefExpression to BoundReferenceExpression
	for (auto &bound_order : bound_orders) {
		ExpressionIterator::VisitExpressionClassMutable(
		    bound_order.expression, ExpressionClass::BOUND_COLUMN_REF, [&](unique_ptr<Expression> &child) {
			    auto &colref = child->Cast<BoundColumnRefExpression>();
			    child = make_uniq<BoundReferenceExpression>(Identifier(colref.ToString()), colref.GetReturnType(),
			                                                colref.Binding().column_index.GetIndex());
		    });
	}
	return bound_orders;
}

} // namespace duckdb
