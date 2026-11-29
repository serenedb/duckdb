#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

Parser::Parser(ClientContext &context) : Parser(context.GetParserOptions()) {
}

Parser::Parser(ClientContext &context, IdentifierCaseMode identifier_case_mode) : Parser(context) {
	options.identifier_case_mode = identifier_case_mode;
}

const CompiledGrammar &CompiledGrammar::Get(const ClientContext &context) {
	if (context.IsConnected()) {
		return Passthrough();
	}
	auto &grammar = ClientConfig::GetConfig(context).grammar;
	return grammar ? *grammar : Base();
}

} // namespace duckdb
