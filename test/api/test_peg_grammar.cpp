#include "catch.hpp"
#include <algorithm>
#include "test_helpers.hpp"

#include "duckdb/main/client_config.hpp"
#include "duckdb/main/parse_iterator.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/keyword_helper/default_keyword_maps.hpp"
#include "duckdb/parser/peg/keyword_helper/parsed_grammar_keyword_helper.hpp"
#include "duckdb/parser/peg/matcher/list.hpp"
#include "duckdb/parser/peg/matcher_factory.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"

using namespace duckdb;

class GrammarExtensionTestValueTransformProcess final : public TransformProcess {
public:
	explicit GrammarExtensionTestValueTransformProcess(PEGTransformer &transformer_p) : transformer(transformer_p) {
	}

	TransformStep Resume(arena_ptr<TransformResultValue> child_result) override {
		D_ASSERT(!child_result);
		return TransformStep::Complete(transformer.MakeResult<bool>(true));
	}

private:
	PEGTransformer &transformer;
};

class GrammarExtensionTestTransformProcess final : public TransformProcess {
public:
	GrammarExtensionTestTransformProcess(PEGTransformer &transformer_p, ParseResult &parse_result_p)
	    : transformer(transformer_p), parse_result(parse_result_p) {
	}

	TransformStep Resume(arena_ptr<TransformResultValue> child_result) override {
		if (!child_result) {
			auto &list = parse_result.Cast<ListParseResult>();
			return TransformStep::Child({transformer.GetRule("GrammarExtensionTestValue"), list.GetChild(0)});
		}
		D_ASSERT(TryGetTransformResult<bool>(*child_result));
		auto statement = make_uniq<SelectStatement>();
		auto select_node = make_uniq<SelectNode>();
		select_node->select_list.push_back(ConstantExpression::Integer(42));
		select_node->from_table = make_uniq<EmptyTableRef>();
		statement->node = std::move(select_node);
		return TransformStep::Complete(transformer.MakeResult<unique_ptr<SelectStatement>>(std::move(statement)));
	}

private:
	PEGTransformer &transformer;
	ParseResult &parse_result;
};

static arena_ptr<TransformProcess> StartGrammarExtensionTestValueTransform(PEGTransformer &transformer, ParseResult &) {
	return transformer.MakeProcess<GrammarExtensionTestValueTransformProcess>(transformer);
}

static arena_ptr<TransformProcess> StartGrammarExtensionTestTransform(PEGTransformer &transformer,
                                                                      ParseResult &parse_result) {
	return transformer.MakeProcess<GrammarExtensionTestTransformProcess>(transformer, parse_result);
}

static CompiledGrammar CompileGrammarExtensionTestSyntax() {
	auto grammar = ParsedGrammar::CreateDefault();
	grammar.AddRule("GrammarExtensionTestValue <- 'WRONG'", StartGrammarExtensionTestValueTransform);
	grammar.AddChoice("UnreservedKeyword", "'ANSWER'");
	grammar.AddTerminalRuleOverride("GrammarExtensionTestValue", [](const PEGKeywordHelper &keyword_helper) {
		if (DefaultKeywordMaps::GetKeywordCategory(keyword_helper.LookupKeyword("ANSWER")) !=
		    KeywordCategory::KEYWORD_UNRESERVED) {
			throw InternalException("Added keyword is missing from the compiled keyword helper");
		}
		return make_uniq<KeywordMatcher>("ANSWER", KeywordInfo(), keyword_helper);
	});
	grammar.AddRule("GrammarExtensionTestAtom <- GrammarExtensionTestValue", StartGrammarExtensionTestTransform);
	grammar.AddChoice("SelectAtom", "GrammarExtensionTestAtom");
	return CompiledGrammar::Compile(grammar);
}

static bool MatchLiteralTestToken(const Matcher &matcher, const string &text) {
	vector<MatcherToken> tokens {MatcherToken(text, 0, TokenType::IDENTIFIER)};
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator allocator;
	idx_t max_token_index = 0;
	ArenaAllocator process_allocator(Allocator::DefaultAllocator());
	MatchContext context(suggestions, allocator, process_allocator, max_token_index);
	MatchState state(iterator, context);
	return matcher.MatchParseResult(state).IsSuccess();
}

TEST_CASE("Literal caches follow the grammar they are matched against", "[api]") {
	auto &base_table = CompiledGrammar::Base().GetKeywordHelper().GetLiteralTable();
	vector<MatcherToken> tokens {MatcherToken("answer", 0, TokenType::IDENTIFIER)};
	TokenIterator iterator(tokens);
	REQUIRE(iterator.CurrentLiteralInfo(base_table).LiteralId() == 0);
	auto extended = CompileGrammarExtensionTestSyntax();
	auto &extended_table = extended.GetKeywordHelper().GetLiteralTable();
	REQUIRE(extended_table.CacheId() != base_table.CacheId());
	REQUIRE(iterator.CurrentLiteralInfo(extended_table)
	            .HasAnyFlags(DefaultKeywordMaps::GetIdentifierMask(SuggestionState::SUGGEST_COLUMN_NAME)));
	REQUIRE(iterator.CurrentLiteralInfo(base_table).LiteralId() == 0);
	KeywordMatcher keyword("ANSWER", KeywordInfo(), extended.GetKeywordHelper());
	REQUIRE(MatchLiteralTestToken(keyword, "answer"));
	REQUIRE_FALSE(MatchLiteralTestToken(keyword, "missing"));
}

class ConstantSevenTransformProcess final : public TransformProcess {
public:
	explicit ConstantSevenTransformProcess(PEGTransformer &transformer_p) : transformer(transformer_p) {
	}

	TransformStep Resume(arena_ptr<TransformResultValue> child_result) override {
		D_ASSERT(!child_result);
		return TransformStep::Complete(
		    transformer.MakeResult<unique_ptr<ParsedExpression>>(ConstantExpression::Integer(7)));
	}

private:
	PEGTransformer &transformer;
};

static arena_ptr<TransformProcess> StartConstantSevenTransform(PEGTransformer &transformer, ParseResult &) {
	return transformer.MakeProcess<ConstantSevenTransformProcess>(transformer);
}

TEST_CASE("Generated transform rule references belong to the active compiled grammar", "[api]") {
	auto &original = CompiledGrammar::Base();
	auto grammar = ParsedGrammar::CreateDefault();
	grammar.SetTransformProcess("AdditiveExpression", StartConstantSevenTransform);
	auto modified = CompiledGrammar::Compile(grammar);
	for (idx_t i = 1; i < static_cast<idx_t>(PEGRuleId::BUILTIN_COUNT); i++) {
		auto id = static_cast<PEGRuleId>(i);
		auto name = PEGRuleIdToString(id);
		REQUIRE(original.GetRule(id).get() == original.GetRule(name).get());
		REQUIRE(modified.GetRule(id).get() == modified.GetRule(name).get());
	}
	auto id = PEGRuleId::AdditiveExpression;
	REQUIRE(original.GetRule(id));
	REQUIRE(modified.GetRule(id));
	REQUIRE(original.GetRule(id).get() != modified.GetRule(id).get());
	REQUIRE_FALSE(modified.GetRule(id)->collapsible);
	auto options = ParserOptions::Builtin();
	vector<MatcherToken> tokens;
	TokenIterator iterator(tokens);
	ArenaAllocator arena(Allocator::DefaultAllocator());
	ArenaAllocator processes(Allocator::DefaultAllocator());
	PEGTransformer first(arena, processes, iterator, options, original);
	PEGTransformer second(arena, processes, iterator, options, modified);
	REQUIRE(&first.GetRule(id) == original.GetRule(id).get());
	REQUIRE(&second.GetRule(id) == modified.GetRule(id).get());
}

TEST_CASE("Small grammars resolve missing generated references only when used", "[api]") {
	auto parsed = ParsedGrammar::Parse("Program <- TopLevelStatement\nTopLevelStatement <- 'SELECT'");
	compiled_rules_map_t rules;
	for (auto name : {"Program", "TopLevelStatement"}) {
		auto rule = parsed.GetRule(name);
		REQUIRE(rule);
		rules.emplace(name, make_uniq<CompiledGrammarRule>(name, rule->transform_process));
	}
	auto keyword_grammar = ParsedGrammar::CreateDefault();
	auto keywords = make_uniq<ParsedGrammarKeywordHelper>(keyword_grammar);
	auto tokenizer = make_uniq<Tokenizer>(*keywords);
	MatcherAllocator allocator;
	MatcherFactory factory(allocator, parsed, rules, *keywords, {});
	auto &program = factory.CreateRootMatcher("Program");
	auto &top_level = factory.GetMatcher("TopLevelStatement");
	CompiledGrammar grammar(std::move(allocator), std::move(keywords), std::move(tokenizer), std::move(rules), program,
	                        top_level);
	auto id = PEGRuleId::AdditiveExpression;
	REQUIRE_FALSE(grammar.GetRule(id));
	REQUIRE_FALSE(grammar.GetRule("AdditiveExpression"));
	auto options = ParserOptions::Builtin();
	vector<MatcherToken> tokens;
	TokenIterator iterator(tokens);
	ArenaAllocator arena(Allocator::DefaultAllocator());
	ArenaAllocator processes(Allocator::DefaultAllocator());
	PEGTransformer transformer(arena, processes, iterator, options, grammar);
#ifndef DUCKDB_CRASH_ON_ASSERT
	// InternalException aborts instead of throwing in crash-on-assert builds.
	REQUIRE_THROWS_WITH(transformer.GetRule(id), Catch::Contains("No registered data exists for rule"));
	REQUIRE_THROWS_WITH(transformer.GetRule("AdditiveExpression"),
	                    Catch::Contains("No registered data exists for rule"));
#endif
}

static string TransformFirstSelectExpression(ParsedGrammar &grammar, const string &query) {
	auto compiled = CompiledGrammar::Compile(grammar);
	auto options = ParserOptions::Builtin();
	options.grammar = compiled;
	Parser parser(options);
	parser.ParseQuery(query);
	REQUIRE(parser.statements.size() == 1);
	auto &node = parser.statements[0]->Cast<SelectStatement>().node->Cast<SelectNode>();
	return node.select_list[0]->ToString();
}

TEST_CASE("Overriding a transform opts its rule out of collapsing", "[api]") {
	auto grammar = ParsedGrammar::CreateDefault();
	grammar.SetTransformProcess("AdditiveExpression", StartConstantSevenTransform);
	REQUIRE(TransformFirstSelectExpression(grammar, "SELECT 1") == "7");

	// the caller promised the collapse is safe, so an operand without a tail skips its transform
	grammar.SetTransformProcess("AdditiveExpression", StartConstantSevenTransform, true);
	REQUIRE(TransformFirstSelectExpression(grammar, "SELECT 1") == "1");
	REQUIRE(TransformFirstSelectExpression(grammar, "SELECT 1 + 1") == "7");
}

TEST_CASE("Grammar choices are added behind the ones of their rule", "[api]") {
	auto grammar = ParsedGrammar::Parse("ChoiceRule <- 'first' / 'second'\nSingleRule <- 'only'");
	grammar.AddChoice("ChoiceRule", "'third'");

	vector<string> choices;
	auto rule = grammar.GetRule("ChoiceRule");
	REQUIRE(rule);
	for (auto &expression : rule->recipe.expression.children) {
		if (expression.type == PEGExpression::Type::LITERAL) {
			choices.push_back(expression.text.GetString());
		}
	}
	REQUIRE(choices == vector<string> {"first", "second", "third"});

	REQUIRE_THROWS(grammar.AddChoice("SingleRule", "'second'"));
	REQUIRE_THROWS(grammar.AddChoice("MissingRule", "'second'"));
}

TEST_CASE("Default terminal rule overrides are registered before additions", "[api]") {
	auto grammar = ParsedGrammar::CreateDefault();
	grammar.AddTerminalRuleOverride("identifier", [](const PEGKeywordHelper &) {
		return make_uniq<KeywordMatcher>("replacement", KeywordInfo(0, ' '));
	});
	REQUIRE_THROWS(CompiledGrammar::Compile(grammar));
}

TEST_CASE("Sessions parse with the base grammar", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection other(db);
	REQUIRE(&CompiledGrammar::Get(*con.context) == &CompiledGrammar::Base());
	REQUIRE(&CompiledGrammar::Get(*other.context) == &CompiledGrammar::Base());
	REQUIRE(&CompiledGrammar::Passthrough() != &CompiledGrammar::Base());

	auto parser = Parser::GetBuiltinParser();
	REQUIRE_NOTHROW(parser.ParseQuery("SELECT 42"));
	REQUIRE(parser.statements.size() == 1);
}

TEST_CASE("A connection parses with the grammar of its config", "[api]") {
	auto grammar = CompileGrammarExtensionTestSyntax();
	DuckDB db(nullptr);
	Connection enabled(db);
	Connection disabled(db);
	ClientConfig::GetConfig(*enabled.context).grammar = grammar;
	REQUIRE(&CompiledGrammar::Get(*enabled.context) == &grammar);
	REQUIRE(&CompiledGrammar::Get(*disabled.context) == &CompiledGrammar::Base());

	auto result = enabled.Query("ANSWER");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().GetValue(0, 0) == Value::INTEGER(42));
	REQUIRE_FAIL(disabled.Query("ANSWER"));

	// one iterator across the change: the second statement must parse with the new grammar
	ParseIterator iterator(*disabled.context, "SELECT 1; ANSWER", false);
	REQUIRE(iterator.Peek());
	REQUIRE(iterator.GetStatement());
	ClientConfig::GetConfig(*disabled.context).grammar = grammar;
	REQUIRE(iterator.Peek());
	REQUIRE(iterator.GetStatement());
	REQUIRE_FALSE(iterator.Peek());
}

TEST_CASE("Parser options retain their compiled grammar", "[api]") {
	auto grammar = CompileGrammarExtensionTestSyntax();
	auto options = ParserOptions::Builtin();
	options.grammar = grammar;
	Parser parser(options);
	REQUIRE_NOTHROW(parser.ParseQuery("ANSWER"));
	REQUIRE(parser.statements.size() == 1);
	auto &select = parser.statements[0]->Cast<SelectStatement>().node->Cast<SelectNode>();
	REQUIRE(select.select_list[0]->GetExpressionClass() == ExpressionClass::CONSTANT);

	// Without the added rules, a bare ANSWER is not a statement.
	auto base_parser = Parser::GetBuiltinParser();
	REQUIRE_THROWS(base_parser.ParseQuery("ANSWER"));
}

TEST_CASE("Runtime grammar rules get IDs past the built-in range", "[api]") {
	auto grammar = CompileGrammarExtensionTestSyntax();

	// a built-in rule keeps its generated ID, also when it is modified at runtime
	auto select_atom = grammar.GetRule("SelectAtom");
	REQUIRE(select_atom);
	REQUIRE(select_atom->rule_id == PEGRuleId::SelectAtom);
	REQUIRE(grammar.GetRule(PEGRuleId::SelectAtom).get() == select_atom.get());
	REQUIRE(string(PEGRuleIdToString(PEGRuleId::SelectAtom)) == "SelectAtom");
	REQUIRE(PEGRuleIdFromString("selectatom") == PEGRuleId::SelectAtom);

	// rules added at runtime get distinct dynamic IDs that resolve back to the rule
	auto value_rule = grammar.GetRule("GrammarExtensionTestValue");
	auto atom_rule = grammar.GetRule("GrammarExtensionTestAtom");
	REQUIRE(value_rule);
	REQUIRE(atom_rule);
	REQUIRE(value_rule->rule_id >= PEGRuleId::BUILTIN_COUNT);
	REQUIRE(atom_rule->rule_id >= PEGRuleId::BUILTIN_COUNT);
	REQUIRE(value_rule->rule_id != atom_rule->rule_id);
	// runtime IDs follow the rule names, independent of the rule map's iteration order
	REQUIRE(value_rule->rule_id > atom_rule->rule_id);
	auto recompiled = CompileGrammarExtensionTestSyntax();
	REQUIRE(recompiled.GetRule("GrammarExtensionTestValue")->rule_id == value_rule->rule_id);
	REQUIRE(recompiled.GetRule("GrammarExtensionTestAtom")->rule_id == atom_rule->rule_id);
	// parameterized rules are compiled like any other rule
	REQUIRE(grammar.GetRule(PEGRuleId::List));
	REQUIRE(grammar.GetRule(value_rule->rule_id).get() == value_rule.get());
	REQUIRE(grammar.GetRule(atom_rule->rule_id).get() == atom_rule.get());
	REQUIRE(PEGRuleIdToString(value_rule->rule_id) == nullptr);
	REQUIRE(PEGRuleIdFromString("GrammarExtensionTestValue") == PEGRuleId::INVALID);

	// dynamic IDs are only meaningful within the grammar that assigned them
	auto &base_grammar = CompiledGrammar::Base();
	REQUIRE(!base_grammar.GetRule("GrammarExtensionTestValue"));
	auto base_rule = base_grammar.GetRule(value_rule->rule_id);
	REQUIRE((!base_rule || base_rule->name != value_rule->name));
	REQUIRE(!base_grammar.GetRule(PEGRuleId::INVALID));
	REQUIRE(!base_grammar.GetRule(static_cast<PEGRuleId>(1u << 30)));
	REQUIRE(base_grammar.GetRule(PEGRuleId::SelectAtom));
}

TEST_CASE("Grammars with missing rule references fail compilation", "[api]") {
	auto grammar = ParsedGrammar::CreateDefault();
	grammar.AddRule("GrammarExtensionInvalid <- GrammarExtensionMissingRule");
	REQUIRE_THROWS(CompiledGrammar::Compile(grammar));
}

static vector<string> GetStatementSuggestions(bool suppress_suggestions) {
	auto parsed_grammar = ParsedGrammar::CreateDefault();
	parsed_grammar.AddRule("GrammarExtensionTestStatement <- 'GRAMMAREXTENSIONTESTKEYWORD'", nullptr,
	                       suppress_suggestions);
	parsed_grammar.AddChoice("Statement", "GrammarExtensionTestStatement");
	auto compiled_grammar = CompiledGrammar::Compile(parsed_grammar);
	vector<MatcherToken> tokens {MatcherToken("", 0, TokenType::END_OF_INPUT_AUTOCOMPLETE)};
	TokenIterator token_iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator parse_allocator;
	idx_t max_token_index = 0;
	ArenaAllocator process_allocator(Allocator::DefaultAllocator());
	MatchContext match_context(suggestions, parse_allocator, process_allocator, max_token_index,
	                           MatchMode::RECOGNIZE_ONLY, IdentifierCaseMode::PRESERVE_CASE);
	MatchState state(token_iterator, match_context);
	compiled_grammar.ProgramMatcher().MatchParseResult(state);
	vector<string> result;
	for (auto &suggestion : suggestions) {
		result.push_back(StringUtil::Upper(suggestion.keyword.candidate));
	}
	return result;
}

static bool HasSuggestion(const vector<string> &suggestions, const string &keyword) {
	return std::find(suggestions.begin(), suggestions.end(), keyword) != suggestions.end();
}

TEST_CASE("Grammar rules can suppress autocomplete suggestions", "[api]") {
	auto suggested = GetStatementSuggestions(false);
	REQUIRE(HasSuggestion(suggested, "SELECT"));
	REQUIRE(HasSuggestion(suggested, "GRAMMAREXTENSIONTESTKEYWORD"));

	auto suppressed = GetStatementSuggestions(true);
	REQUIRE(HasSuggestion(suppressed, "SELECT"));
	REQUIRE_FALSE(HasSuggestion(suppressed, "GRAMMAREXTENSIONTESTKEYWORD"));
}
