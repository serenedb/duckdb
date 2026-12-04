#include "duckdb/main/config.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/peg/ast/generic_copy_option.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/external_resource_statement.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include <absl/strings/str_cat.h>

namespace duckdb {

//! Fold `(k v, ...)` create params onto the statement; they are resolved at bind time.
static void ApplyOptions(const optional<vector<GenericCopyOption>> &options, ExternalResourceStatement &stmt) {
	if (!options) {
		return;
	}
	PEGTransformerFactory::CollectGenericOptions(*options, stmt.options, "EXTERNAL RESOURCE");
}

//! A resource type spelled without quotes, as a dotted name (aws.s3tables.bucket) or a plain word, is folded to
//! lowercase: types are registered in lowercase and looked up by their exact name. A type in single quotes is taken as
//! written, for one with other characters in it ('aws:cloudformation:quack-on-ec2', 'quack@local') or in another case.
string PEGTransformerFactory::TransformExternalResourceTypeName(PEGTransformer &transformer,
                                                                const Identifier &bare_name) {
	return StringUtil::Lower(bare_name.GetIdentifierName());
}

unique_ptr<SQLStatement> PEGTransformerFactory::TransformCreateExternalResourceStmt(
    PEGTransformer &transformer, const string &external_resource_type, const optional<Identifier> &attach_alias,
    const optional<vector<GenericCopyOption>> &external_resource_creation_options) {
	auto result = make_uniq<ExternalResourceStatement>(ExternalResourceOperation::CREATE);
	result->type = external_resource_type;
	if (attach_alias) {
		result->name = Identifier(*attach_alias);
	}
	ApplyOptions(external_resource_creation_options, *result);
	return std::move(result);
}

unique_ptr<SQLStatement> PEGTransformerFactory::TransformRegisterExternalResourceStmt(
    PEGTransformer &transformer, const string &external_resource_type, const optional<Identifier> &attach_alias,
    unique_ptr<ParsedExpression> expression) {
	auto result = make_uniq<ExternalResourceStatement>(ExternalResourceOperation::REGISTER);
	result->type = external_resource_type;
	if (attach_alias) {
		result->name = Identifier(*attach_alias);
	}
	result->handle = std::move(expression);
	return std::move(result);
}

unique_ptr<SQLStatement> PEGTransformerFactory::TransformDestroyExternalResourceStmt(PEGTransformer &transformer,
                                                                                     const Identifier &col_id) {
	auto result = make_uniq<ExternalResourceStatement>(ExternalResourceOperation::DESTROY);
	result->name = col_id;
	return std::move(result);
}

//! A named argument of a table function call: the name goes on the argument and, for the binder, on the expression.
static void AddNamedArgument(vector<FunctionArgument> &children, const string &name,
                             unique_ptr<ParsedExpression> value) {
	value->SetAlias(Identifier(name));
	children.emplace_back(Identifier(name), std::move(value));
}

static unique_ptr<QueryNode> SelectFromSystemFunction(const PEGTransformer &transformer, std::string_view name,
                                                      vector<FunctionArgument> arguments) {
	auto context = transformer.options.context;
	auto function_name =
	    context ? DBConfig::GetConfig(context->GetDatabase()).SystemObjectName(name) : absl::StrCat("duckdb_", name);
	auto table_function = make_uniq<TableFunctionRef>();
	table_function->function =
	    make_uniq<FunctionExpression>(Identifier(std::move(function_name)), std::move(arguments));

	auto select_node = make_uniq<SelectNode>();
	select_node->select_list.push_back(make_uniq<StarExpression>());
	select_node->from_table = std::move(table_function);
	return std::move(select_node);
}

// SHOW [ALL] EXTERNAL RESOURCES [WITH TYPE t] is the query
// `SELECT * FROM duckdb_external_resources(discover := <all>, type := t)`, so it can be used wherever a query can,
// such as a subquery.
unique_ptr<QueryNode>
PEGTransformerFactory::TransformShowExternalResources(PEGTransformer &transformer, const ShowType &show_rule,
                                                      const bool &has_result,
                                                      optional<string> show_external_resources_type) {
	vector<FunctionArgument> children;
	if (has_result) {
		AddNamedArgument(children, "discover", ConstantExpression::Boolean(true));
	}
	if (show_external_resources_type) {
		auto type = ConstantExpression::String(*show_external_resources_type);
		AddNamedArgument(children, "type", std::move(type));
	}
	return SelectFromSystemFunction(transformer, "external_resources", std::move(children));
}

// SHOW EXTERNAL RESOURCE TYPES -> SELECT * FROM duckdb_external_resource_types()
unique_ptr<QueryNode> PEGTransformerFactory::TransformShowExternalResourceTypes(PEGTransformer &transformer,
                                                                                const ShowType &show_rule) {
	return SelectFromSystemFunction(transformer, "external_resource_types", {});
}

} // namespace duckdb
