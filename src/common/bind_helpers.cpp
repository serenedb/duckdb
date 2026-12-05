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

void ParseColumnsParameter(ClientContext &context, const Value &value, const string &function,
                           vector<Identifier> &names, vector<LogicalType> &types) {
	auto &type = value.type();
	if (type.id() != LogicalTypeId::STRUCT) {
		throw BinderException("%s \"columns\" requires a struct of column names and type names", function);
	}
	if (value.IsNull()) {
		throw BinderException("%s columns cannot be NULL", function);
	}
	auto &children = StructValue::GetChildren(value);
	for (idx_t i = 0; i < children.size(); i++) {
		auto &name = StructType::GetChildName(type, i);
		auto &child = children[i];
		if (child.type().id() != LogicalTypeId::VARCHAR) {
			throw BinderException("%s requires a type specification as string for column \"%s\"", function,
			                      name.GetIdentifierName());
		}
		if (child.IsNull()) {
			throw BinderException("%s columns cannot have a NULL type", function);
		}
		names.emplace_back(name);
		types.push_back(TransformStringToLogicalType(StringValue::Get(child), context));
	}
	if (names.empty()) {
		throw BinderException("%s \"columns\" needs at least one column", function);
	}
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
