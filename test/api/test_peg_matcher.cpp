#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/common/limits.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/matcher/list.hpp"
#include "duckdb/parser/peg/matcher_factory.hpp"
#include "duckdb/parser/peg/matcher_stack.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/parser_packrat.hpp"
#include "duckdb/parser/peg/tokenizer/parser_tokenizer.hpp"

using namespace duckdb;

static compiled_rules_map_t CompileTestProgramRule(const ParsedGrammar &grammar) {
	compiled_rules_map_t rules;
	auto rule = grammar.GetRule("Program");
	if (!rule) {
		throw InternalException("Test grammar is missing the Program rule");
	}
	rules.emplace(rule->name, make_uniq<CompiledGrammarRule>(rule->name, rule->transform_process, rule->collapsible));
	return rules;
}

enum class ListChainTestVariant {
	OPTIONAL_TAILS,
	INNER_REQUIRED,
	OUTER_REQUIRED,
	EMPTY_INNER,
	UNNAMED_ATOM,
	NONCOLLAPSIBLE_INNER,
	NONCOLLAPSIBLE_MIDDLE,
	NONCOLLAPSIBLE_OUTER,
	SUPPRESSED_MIDDLE,
	MEMOIZED_MIDDLE
};

static vector<string> MatchListChainTest(bool prepared, ListChainTestVariant variant, MatchMode mode,
                                         const string &text, bool cursor) {
	CompiledGrammarRule atom_rule("Atom", nullptr), inner_rule("Inner", nullptr), middle_rule("Middle", nullptr),
	    outer_rule("Outer", nullptr);
	KeywordMatcher a("A", KeywordInfo()), b("B", KeywordInfo()), c("C", KeywordInfo()), d("D", KeywordInfo());
	if (variant != ListChainTestVariant::UNNAMED_ATOM) {
		a.SetRule(atom_rule);
	}
	OptionalMatcher optional_b(b), optional_c(c), optional_d(d);
	MatcherAllocator matchers;
	auto &inner = matchers.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	auto &middle = matchers.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	auto &outer = matchers.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	inner.SetRule(inner_rule);
	middle.SetRule(middle_rule);
	outer.SetRule(outer_rule);
	auto set_collapsible = [&](ListMatcher &matcher, ListChainTestVariant noncollapsible) {
		if (variant != noncollapsible) {
			matcher.SetCollapsible();
		}
	};
	set_collapsible(inner, ListChainTestVariant::NONCOLLAPSIBLE_INNER);
	set_collapsible(middle, ListChainTestVariant::NONCOLLAPSIBLE_MIDDLE);
	set_collapsible(outer, ListChainTestVariant::NONCOLLAPSIBLE_OUTER);
	if (variant != ListChainTestVariant::EMPTY_INNER) {
		inner.matchers.push_back(a);
		inner.matchers.push_back(variant == ListChainTestVariant::INNER_REQUIRED ? reference<Matcher>(b)
		                                                                         : reference<Matcher>(optional_b));
	}
	middle.matchers = {inner, optional_c};
	outer.matchers = {middle, variant == ListChainTestVariant::OUTER_REQUIRED ? reference<Matcher>(d)
	                                                                          : reference<Matcher>(optional_d)};
	middle.suppress_suggestions = variant == ListChainTestVariant::SUPPRESSED_MIDDLE;
	if (variant == ListChainTestVariant::MEMOIZED_MIDDLE) {
		middle.SetPackratMemoized();
	}
	auto &grammar = CompiledGrammar::Base();
	ComputeFirstSets(outer, grammar.GetKeywordHelper().GetLiteralTable());
	matchers.AssignPackratSlots();
	if (prepared) {
		matchers.InitializeListChains();
	}
	vector<MatcherToken> tokens;
	auto words = StringUtil::Split(text, ' ');
	idx_t offset = 0;
	for (auto &word : words) {
		if (!word.empty()) {
			tokens.emplace_back(word, offset, TokenType::KEYWORD);
		}
		offset += word.size() + 1;
	}
	tokens.emplace_back("", text.size(), cursor ? TokenType::END_OF_INPUT_AUTOCOMPLETE : TokenType::END_OF_INPUT);
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator allocator;
	ArenaAllocator processes(Allocator::DefaultAllocator()), cache_allocator(Allocator::DefaultAllocator());
	ParserPackratCache cache(cache_allocator, 0, matchers.PackratSlotCount());
	idx_t max_position = 0;
	MatchContext context(suggestions, allocator, processes, max_position, mode, IdentifierCaseMode::PRESERVE_CASE,
	                     &cache);
	vector<string> snapshot;
	for (idx_t attempt = 0; attempt < 2; attempt++) {
		suggestions.clear();
		MatchState state(iterator, context);
		auto result = outer.MatchParseResult(state);
		REQUIRE(processes.SizeInBytes() == 0);
		snapshot.push_back(
		    StringUtil::Format("%d:%llu:%llu", result.IsSuccess(), state.token_iterator.Position(), max_position));
		for (auto &suggestion : suggestions) {
			snapshot.push_back(suggestion.keyword.candidate);
		}
		vector<reference<ParseResult>> pending;
		if (result.HasParseResult()) {
			pending.push_back(*result.GetParseResult());
		}
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			auto location = node.GetLocation();
			snapshot.push_back(StringUtil::Format("%s:%s:%s:%d:%llu:%llu", ParseResultToString(node.type), node.Name(),
			                                      node.GetRule() ? node.GetRule()->name : string(), node.collapsed,
			                                      location.offset, location.length));
			if (node.type == ParseResultType::LIST) {
				for (auto &child : node.Cast<ListParseResult>().GetChildren()) {
					pending.push_back(child);
				}
			} else if (node.type == ParseResultType::OPTIONAL) {
				auto &optional = node.Cast<OptionalParseResult>();
				if (optional.HasResult()) {
					pending.push_back(optional.GetResult());
				}
			}
		}
	}
	return snapshot;
}

TEST_CASE("Leading list chains preserve results, failure state and suggestions", "[api]") {
	auto variant = ListChainTestVariant::OPTIONAL_TAILS;
	SECTION("Optional tails") {
	}
	SECTION("A required inner tail can fail") {
		variant = ListChainTestVariant::INNER_REQUIRED;
	}
	SECTION("A required outer tail can fail") {
		variant = ListChainTestVariant::OUTER_REQUIRED;
	}
	SECTION("An empty inner list retains its own result") {
		variant = ListChainTestVariant::EMPTY_INNER;
	}
	SECTION("An atom without a rule cannot replace its list") {
		variant = ListChainTestVariant::UNNAMED_ATOM;
	}
	SECTION("A noncollapsible inner list retains its result") {
		variant = ListChainTestVariant::NONCOLLAPSIBLE_INNER;
	}
	SECTION("A noncollapsible middle list retains its result") {
		variant = ListChainTestVariant::NONCOLLAPSIBLE_MIDDLE;
	}
	SECTION("A noncollapsible outer list retains its result") {
		variant = ListChainTestVariant::NONCOLLAPSIBLE_OUTER;
	}
	SECTION("Suggestion suppression remains a boundary") {
		variant = ListChainTestVariant::SUPPRESSED_MIDDLE;
	}
	SECTION("Memoized children retain their cache boundary") {
		variant = ListChainTestVariant::MEMOIZED_MIDDLE;
	}
	for (auto mode : {MatchMode::BUILD_PARSE_RESULT, MatchMode::RECOGNIZE_ONLY}) {
		for (auto cursor : {false, true}) {
			for (auto &text : vector<string> {"", "A", "A B", "A C", "A D", "A B C D", "A X", "X"}) {
				CAPTURE(text);
				CAPTURE(cursor);
				auto expected = MatchListChainTest(false, variant, mode, text, cursor);
				auto actual = MatchListChainTest(true, variant, mode, text, cursor);
				REQUIRE(actual == expected);
			}
		}
	}
}

TEST_CASE("List chain preparation follows the finalized graph", "[api]") {
	ListMatcher parent, child;
	parent.matchers.push_back(child);
	REQUIRE_FALSE(parent.GetChainChild());
	parent.InitializeListChain();
	REQUIRE(parent.GetChainChild().get() == &child);

	SECTION("Changing a link replaces the prepared edge") {
		ListMatcher replacement;
		parent.matchers[0] = replacement;
		parent.InitializeListChain();
		REQUIRE(parent.GetChainChild().get() == &replacement);
	}
	SECTION("Removing the child clears the prepared edge") {
		parent.matchers.clear();
		parent.InitializeListChain();
		REQUIRE_FALSE(parent.GetChainChild());
	}
	SECTION("Parent suppression clears the prepared edge") {
		parent.suppress_suggestions = true;
		parent.InitializeListChain();
		REQUIRE_FALSE(parent.GetChainChild());
	}
	SECTION("Child suppression clears the prepared edge") {
		child.suppress_suggestions = true;
		parent.InitializeListChain();
		REQUIRE_FALSE(parent.GetChainChild());
	}
	SECTION("Child memoization clears the prepared edge") {
		child.SetPackratMemoized();
		parent.InitializeListChain();
		REQUIRE_FALSE(parent.GetChainChild());
	}
}

static vector<MatcherToken> TokenizeTestInput(const CompiledGrammar &grammar, std::string_view sql) {
	ParserTokenizerBehavior behavior(sql);
	grammar.GetTokenizer().TokenizeInput(behavior);
	return std::move(behavior.tokens);
}

TEST_CASE("Tokenizer assigns FIRST set token classes", "[api]") {
	auto &grammar = CompiledGrammar::Base();
	auto token_class = [&](const string &sql) {
		auto tokens = TokenizeTestInput(grammar, sql);
		REQUIRE(tokens.size() == 2);
		return tokens[0].token_class;
	};
	const uint8_t generic_operator = MatcherTokenClass::OPERATOR | MatcherTokenClass::GENERIC_OPERATOR;
	const uint8_t string_literal = MatcherTokenClass::STRING | MatcherTokenClass::WORD;

	const uint8_t identifier = MatcherTokenClass::WORD | MatcherTokenClass::IDENTIFIER;
	REQUIRE(token_class("select") == MatcherTokenClass::WORD);
	REQUIRE(token_class("some_column") == identifier);
	REQUIRE(token_class("\"quoted name\"") == identifier);
	// string literals are accepted in identifier positions
	REQUIRE(token_class("'str'") == string_literal);
	REQUIRE(token_class("E'str'") == string_literal);
	REQUIRE(token_class("$$str$$") == string_literal);
	REQUIRE(token_class("42") == MatcherTokenClass::NUMBER);
	REQUIRE(token_class(".5") == MatcherTokenClass::NUMBER);
	REQUIRE(token_class("1e10") == MatcherTokenClass::NUMBER);
	REQUIRE(token_class("0x1F") == MatcherTokenClass::NUMBER);
	REQUIRE(token_class("0b101") == MatcherTokenClass::NUMBER);
	// malformed numbers are matched by nothing
	REQUIRE(token_class("1.2.3") == 0);
	REQUIRE(token_class("1e5e5") == 0);
	REQUIRE(token_class("+") == generic_operator);
	REQUIRE(token_class("||") == generic_operator);
	REQUIRE(token_class("#") == generic_operator);
	REQUIRE(token_class("#>>") == generic_operator);
	for (auto punctuation : {"(", ")", "[", "]", "{", "}", ",", ":", "::", ":=", "?", "$"}) {
		INFO(punctuation);
		REQUIRE((token_class(punctuation) & generic_operator) == 0);
	}
	// operators with their own precedence level are not generic operators
	REQUIRE(token_class("<=") == MatcherTokenClass::OPERATOR);
	REQUIRE(token_class("=") == MatcherTokenClass::OPERATOR);
	// terminators and the end of input are only matched as literals
	auto tokens = TokenizeTestInput(grammar, ";");
	REQUIRE(tokens.size() == 2);
	REQUIRE(tokens[0].type == TokenType::TERMINATOR);
	REQUIRE(tokens[0].token_class == 0);
	REQUIRE(tokens[1].type == TokenType::END_OF_INPUT);
	REQUIRE(tokens[1].token_class == 0);
	// re-typing a matched token does not change its class
	tokens = TokenizeTestInput(grammar, "'path'");
	TokenIterator iterator(tokens);
	iterator.Advance();
	iterator.SetPreviousTokenType(TokenType::TABLE_NAME);
	REQUIRE(tokens[0].token_class == string_literal);
}

//! Checks MightMatch against the expectation, and that a rejected matcher indeed fails to match
static void CheckFirstSet(const CompiledGrammar &grammar, const Matcher &matcher, const string &sql, bool expected) {
	INFO("Matcher " << matcher.ToString() << " on input \"" << sql << "\"");
	auto tokens = TokenizeTestInput(grammar, sql);
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator allocator;
	idx_t max_token_index = 0;
	ArenaAllocator process_allocator(Allocator::DefaultAllocator());
	MatchContext context(suggestions, allocator, process_allocator, max_token_index);
	MatchState state(iterator, context);
	auto might_match = matcher.first_set.MightMatch(state);
	REQUIRE(might_match == expected);
	if (!might_match) {
		REQUIRE_FALSE(matcher.MatchParseResult(state).IsSuccess());
	}
}

//! A matcher that describes its FIRST set but not how many tokens it consumes
class FirstOnlyKeywordTestMatcher final : public KeywordMatcher {
public:
	FirstOnlyKeywordTestMatcher(const string &word, const GrammarLiteralTable &table)
	    : KeywordMatcher(word, KeywordInfo()), literal(table.Lookup(word).LiteralId()) {
	}
	void InitializeFirstSet(MatcherFirstSet &first, const GrammarLiteralTable &table) const override {
		first.AddLiteral(literal);
	}

private:
	idx_t literal;
};

TEST_CASE("Lookahead sets reject matchers that cannot continue with the second token", "[api]") {
	auto &grammar = CompiledGrammar::Base();
	auto &helper = grammar.GetKeywordHelper();
	auto &table = helper.GetLiteralTable();

	// keyword matchers created by the factory are matched by literal id
	auto keyword_grammar = ParsedGrammar::Parse("Program <- '.' ','");
	auto keyword_rules = CompileTestProgramRule(keyword_grammar);
	MatcherAllocator matcher_allocator;
	MatcherFactory factory(matcher_allocator, keyword_grammar, keyword_rules, helper, {});
	auto &keywords = factory.CreateRootMatcher("Program").Cast<ListMatcher>().matchers;
	auto &dot = keywords[0].get();
	auto &comma = keywords[1].get();
	IdentifierMatcher identifier(SuggestionState::SUGGEST_COLUMN_NAME, helper);
	NumberLiteralMatcher number;
	StringLiteralMatcher string_literal;
	FirstOnlyKeywordTestMatcher first_only("SELECT", table);
	// IDENTIFIER '.'
	ListMatcher qualified({identifier, dot});
	// IDENTIFIER '.' / IDENTIFIER
	ChoiceMatcher name({qualified, identifier});
	// NUMBER? IDENTIFIER '.'
	OptionalMatcher optional_number(number);
	ListMatcher optional_prefix({optional_number, qualified});
	// IDENTIFIER ','*
	RepeatMatcher commas(comma);
	OptionalMatcher optional_commas(commas);
	ListMatcher trailing({identifier, optional_commas});
	// 'SELECT' NUMBER with a first-only leading matcher
	ListMatcher first_only_list({first_only, number});
	ChoiceMatcher root({name, optional_prefix, trailing, first_only_list, string_literal});
	ComputeFirstSets(root, table);

	SECTION("Sequences need their second token") {
		CheckFirstSet(grammar, qualified, "foo . bar", true);
		CheckFirstSet(grammar, qualified, "foo , bar", false);
		CheckFirstSet(grammar, qualified, "foo", false);
		CheckFirstSet(grammar, qualified, "42 . bar", false);
	}
	SECTION("One-token alternatives accept any second token") {
		CheckFirstSet(grammar, name, "foo , bar", true);
		CheckFirstSet(grammar, name, "foo", true);
		CheckFirstSet(grammar, trailing, "foo , ,", true);
		CheckFirstSet(grammar, trailing, "foo 42", true);
		CheckFirstSet(grammar, string_literal, "'a' 'b'", true);
		CheckFirstSet(grammar, string_literal, "'a' 42", true);
	}
	SECTION("Nullable prefixes shift the second token") {
		CheckFirstSet(grammar, optional_prefix, "42 foo . bar", true);
		CheckFirstSet(grammar, optional_prefix, "42 foo , bar", true);
		CheckFirstSet(grammar, optional_prefix, "foo . bar", true);
		CheckFirstSet(grammar, optional_prefix, "foo , bar", false);
		CheckFirstSet(grammar, optional_prefix, "42 , bar", false);
	}
	SECTION("Matchers that only describe FIRST may consume any number of tokens") {
		REQUIRE(first_only.first_set.one.any);
		REQUIRE(first_only.first_set.second.any);
		CheckFirstSet(grammar, first_only_list, "select", true);
		CheckFirstSet(grammar, first_only_list, "select foo", true);
		CheckFirstSet(grammar, first_only_list, "foo", false);
	}
	SECTION("The autocomplete cursor can stand for any second token") {
		vector<MatcherToken> tokens {MatcherToken("foo", 0, TokenType::IDENTIFIER),
		                             MatcherToken("", 3, TokenType::END_OF_INPUT_AUTOCOMPLETE)};
		TokenIterator iterator(tokens);
		vector<MatcherSuggestion> suggestions;
		ParseResultAllocator allocator;
		idx_t max_token_index = 0;
		ArenaAllocator process_allocator(Allocator::DefaultAllocator());
		MatchContext context(suggestions, allocator, process_allocator, max_token_index);
		MatchState state(iterator, context);
		REQUIRE(qualified.first_set.MightMatch(state));
	}
	SECTION("A rejected matcher still reports the token it would have consumed") {
		auto tokens = TokenizeTestInput(grammar, "foo , bar");
		TokenIterator iterator(tokens);
		vector<MatcherSuggestion> suggestions;
		ParseResultAllocator allocator;
		idx_t max_token_index = 0;
		ArenaAllocator process_allocator(Allocator::DefaultAllocator());
		MatchContext context(suggestions, allocator, process_allocator, max_token_index);
		MatchState state(iterator, context);
		REQUIRE_FALSE(qualified.first_set.MightMatch(state));
		REQUIRE(max_token_index == 1);
		REQUIRE(iterator.Position() == 0);
	}
}

TEST_CASE("FIRST sets only reject tokens a matcher cannot start with", "[api]") {
	auto &grammar = CompiledGrammar::Base();
	auto &helper = grammar.GetKeywordHelper();

	// keyword matchers created by the factory are matched by literal id
	auto keyword_grammar = ParsedGrammar::Parse("Program <- 'SELECT'");
	auto keyword_rules = CompileTestProgramRule(keyword_grammar);
	MatcherAllocator matcher_allocator;
	MatcherFactory factory(matcher_allocator, keyword_grammar, keyword_rules, helper, {});
	auto &select = factory.CreateRootMatcher("Program").Cast<ListMatcher>().matchers[0].get();
	REQUIRE(select.Type() == MatcherType::KEYWORD);
	// other keyword matchers can have their own semantics
	KeywordMatcher custom_keyword("SELECT", KeywordInfo(), helper);
	IdentifierMatcher identifier(SuggestionState::SUGGEST_COLUMN_NAME, helper);
	IdentifierMatcher table_name(SuggestionState::SUGGEST_TABLE_NAME, helper);
	NumberLiteralMatcher number;
	StringLiteralMatcher string_literal;
	OperatorMatcher generic_operator;
	OperatorMatcher any_operator(OperatorMatcherMode::ALL_OPERATORS);
	ArithmeticOperatorMatcher arithmetic_operator;

	// SELECT / NUMBER
	ChoiceMatcher choice({select, number});
	// NUMBER? IDENTIFIER
	OptionalMatcher optional_number(number);
	ListMatcher optional_prefix({optional_number, identifier});
	// NUMBER?
	ListMatcher nullable_list({optional_number});
	// STRING*
	RepeatMatcher repeat(string_literal);
	// (SELECT / NUMBER) IDENTIFIER: the identifier is not part of the FIRST set
	ListMatcher sequence({choice, identifier});
	ListMatcher uncomputed_list({number});

	ChoiceMatcher root({choice, optional_prefix, nullable_list, repeat, sequence, identifier, table_name,
	                    string_literal, generic_operator, any_operator, arithmetic_operator, custom_keyword});
	ComputeFirstSets(root, helper.GetLiteralTable());

	SECTION("Atomic matchers") {
		CheckFirstSet(grammar, identifier, "some_column", true);
		CheckFirstSet(grammar, identifier, "\"quoted name\"", true);
		// only names that can be given as paths accept string literals
		CheckFirstSet(grammar, identifier, "'path'", false);
		CheckFirstSet(grammar, table_name, "'path'", true);
		// keywords are accepted where their category allows it
		CheckFirstSet(grammar, identifier, "select", false);
		CheckFirstSet(grammar, identifier, "comment", true);
		CheckFirstSet(grammar, identifier, "42", false);
		CheckFirstSet(grammar, identifier, "+", false);
		CheckFirstSet(grammar, identifier, ";", false);
		CheckFirstSet(grammar, identifier, "", false);

		CheckFirstSet(grammar, string_literal, "'str'", true);
		CheckFirstSet(grammar, string_literal, "E'str'", true);
		CheckFirstSet(grammar, string_literal, "$$str$$", true);
		CheckFirstSet(grammar, string_literal, "some_column", false);
		CheckFirstSet(grammar, string_literal, "42", false);

		CheckFirstSet(grammar, generic_operator, "+", true);
		CheckFirstSet(grammar, generic_operator, "<=", false);
		CheckFirstSet(grammar, generic_operator, "some_column", false);
		CheckFirstSet(grammar, any_operator, "+", true);
		CheckFirstSet(grammar, any_operator, "<=", true);
		CheckFirstSet(grammar, any_operator, "42", false);
		for (auto hash_operator : {"#", "##", "#>", "#>>", "<#>"}) {
			CheckFirstSet(grammar, generic_operator, hash_operator, true);
			CheckFirstSet(grammar, any_operator, hash_operator, true);
		}
		for (auto punctuation : {"(", ")", "[", "]", "{", "}", ",", ":", "::", ":=", "?", "$"}) {
			CheckFirstSet(grammar, generic_operator, punctuation, false);
			CheckFirstSet(grammar, any_operator, punctuation, false);
		}
		CheckFirstSet(grammar, arithmetic_operator, "*", true);
		CheckFirstSet(grammar, arithmetic_operator, "'str'", false);
	}
	SECTION("Choices merge the FIRST sets of their alternatives") {
		CheckFirstSet(grammar, choice, "select", true);
		CheckFirstSet(grammar, choice, "SELECT", true);
		CheckFirstSet(grammar, choice, "42", true);
		CheckFirstSet(grammar, choice, "from", false);
		CheckFirstSet(grammar, choice, "some_column", false);
		CheckFirstSet(grammar, choice, "'str'", false);
		CheckFirstSet(grammar, choice, "+", false);
		CheckFirstSet(grammar, choice, "", false);
	}
	SECTION("Lists look past nullable elements only") {
		CheckFirstSet(grammar, optional_prefix, "42 some_column", true);
		CheckFirstSet(grammar, optional_prefix, "some_column", true);
		CheckFirstSet(grammar, optional_prefix, "+", false);
		CheckFirstSet(grammar, sequence, "select some_column", true);
		CheckFirstSet(grammar, sequence, "42 some_column", true);
		CheckFirstSet(grammar, sequence, "some_column", false);
	}
	SECTION("Nullable matchers are never rejected") {
		REQUIRE(optional_number.first_set.nullable);
		REQUIRE(nullable_list.first_set.nullable);
		REQUIRE_FALSE(optional_prefix.first_set.nullable);
		CheckFirstSet(grammar, optional_number, "+", true);
		CheckFirstSet(grammar, nullable_list, "+", true);
		CheckFirstSet(grammar, nullable_list, "", true);
	}
	SECTION("Repeats start like their element") {
		REQUIRE_FALSE(repeat.first_set.nullable);
		CheckFirstSet(grammar, repeat, "'a' 'b'", true);
		CheckFirstSet(grammar, repeat, "some_column", false);
	}
	SECTION("Matchers without FIRST set information are never rejected") {
		REQUIRE(custom_keyword.first_set.any);
		CheckFirstSet(grammar, custom_keyword, "+", true);
		REQUIRE(root.first_set.any);
		CheckFirstSet(grammar, root, ";", true);
		REQUIRE_FALSE(uncomputed_list.first_set.computed);
		CheckFirstSet(grammar, uncomputed_list, "+", true);
	}
	SECTION("Nothing can start past the last token") {
		vector<MatcherToken> tokens;
		TokenIterator iterator(tokens);
		vector<MatcherSuggestion> suggestions;
		ParseResultAllocator allocator;
		idx_t max_token_index = 0;
		ArenaAllocator process_allocator(Allocator::DefaultAllocator());
		MatchContext context(suggestions, allocator, process_allocator, max_token_index);
		MatchState state(iterator, context);
		REQUIRE_FALSE(choice.first_set.MightMatch(state));
		REQUIRE(nullable_list.first_set.MightMatch(state));
	}
}

class ObservedNumberLiteralMatcher : public NumberLiteralMatcher {
public:
	explicit ObservedNumberLiteralMatcher(idx_t &attempts) : attempts(attempts) {
	}

	MatcherResult MatchAtomic(MatchState &state) const override {
		attempts++;
		return NumberLiteralMatcher::MatchAtomic(state);
	}

private:
	idx_t &attempts;
};

TEST_CASE("Choice rejection preserves atomic callbacks and alternative indices", "[api]") {
	idx_t attempts = 0;
	ObservedNumberLiteralMatcher number(attempts);
	ListMatcher rejected({number});
	KeywordMatcher keyword("SELECT", KeywordInfo());
	ChoiceMatcher choice({number, rejected, keyword});
	auto &grammar = CompiledGrammar::Base();
	ComputeFirstSets(choice, grammar.GetKeywordHelper().GetLiteralTable());
	vector<MatcherToken> tokens {MatcherToken("select", 0, TokenType::KEYWORD)};
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator results;
	ArenaAllocator processes(Allocator::DefaultAllocator());
	idx_t max_position = 0;
	MatchMode mode = MatchMode::BUILD_PARSE_RESULT;
	SECTION("Build results") {
	}
	SECTION("Recognition retains all atomic attempts") {
		mode = MatchMode::RECOGNIZE_ONLY;
	}
	MatchContext context(suggestions, results, processes, max_position, mode);
	MatchState state(iterator, context);
	REQUIRE_FALSE(number.first_set.MightMatch(state));
	REQUIRE_FALSE(rejected.first_set.MightMatch(state));
	auto result = choice.MatchParseResult(state);
	REQUIRE(result.IsSuccess());
	REQUIRE(state.token_iterator.Position() == 1);
	REQUIRE(max_position == 1);
	auto build_results = mode == MatchMode::BUILD_PARSE_RESULT;
	REQUIRE(attempts == (build_results ? 1 : 2));
	REQUIRE(result.HasParseResult() == build_results);
	if (build_results) {
		auto &parsed = result.GetParseResult()->Cast<ChoiceParseResult>();
		REQUIRE(parsed.GetResult().type == ParseResultType::KEYWORD);
		REQUIRE(parsed.ToString().find("CHOICE (idx: 2)") != string::npos);
	}
}

TEST_CASE("Parse result source positions retain independent optional full-width values", "[api]") {
	vector<optional_idx> positions {optional_idx(),
	                                idx_t(0),
	                                idx_t(17),
	                                idx_t(QueryLocation::INVALID_OFFSET) - 1,
	                                idx_t(QueryLocation::INVALID_OFFSET),
	                                NumericLimits<idx_t>::Maximum()};
	for (auto offset : positions) {
		for (auto length : positions) {
			ParseResult result(ParseResultType::INVALID, offset, length);
			REQUIRE(result.GetOffset() == offset);
			REQUIRE(result.GetLength() == length);
		}
	}
}

TEST_CASE("Parse result source extents preserve unknown and out-of-range positions", "[api]") {
	ParseResult child(ParseResultType::INVALID, 20, 5);

	SECTION("Enclosing a child gives an unknown extent a known length") {
		ParseResult parent(ParseResultType::INVALID, 10);
		REQUIRE_FALSE(parent.GetLength().IsValid());
		REQUIRE(parent.GetLocation() == QueryLocation(10, 0));
		parent.EncloseChild(child);
		REQUIRE(parent.GetOffset() == optional_idx(10));
		REQUIRE(parent.GetLength() == optional_idx(15));
		REQUIRE(parent.GetLocation() == QueryLocation(10, 15));
	}
	SECTION("An unknown start is not inferred from a child") {
		ParseResult parent(ParseResultType::INVALID, optional_idx());
		parent.EncloseChild(child);
		REQUIRE_FALSE(parent.GetOffset().IsValid());
		REQUIRE_FALSE(parent.GetLength().IsValid());
		REQUIRE_FALSE(parent.GetLocation().IsValid());
	}
	SECTION("An unrepresentable start retains its full-width value") {
		auto offset = NumericLimits<idx_t>::Maximum();
		ParseResult parent(ParseResultType::INVALID, offset);
		parent.EncloseChild(child);
		REQUIRE(parent.GetOffset() == optional_idx(offset));
		REQUIRE(parent.GetLength() == optional_idx(5));
		REQUIRE_FALSE(parent.GetLocation().IsValid());
	}
	SECTION("An unrepresentable extent can be replaced by an enclosed child") {
		ParseResult parent(ParseResultType::INVALID, 10, NumericLimits<idx_t>::Maximum());
		REQUIRE_FALSE(parent.GetLocation().IsValid());
		parent.EncloseChild(child);
		REQUIRE(parent.GetOffset() == optional_idx(10));
		REQUIRE(parent.GetLength() == optional_idx(5));
		REQUIRE(parent.GetLocation() == QueryLocation(10, 5));
	}
}

TEST_CASE("Packrat cache keeps its entries in place while it grows", "[api]") {
	ArenaAllocator arena(Allocator::DefaultAllocator());
	ParserPackratCache cache(arena, 100, 2);
	IdentifierParseResult result("cached", optional_idx(123), optional_idx(6));
	ParserPackratEntry original;
	original.success = true;
	original.token_index_after = NumericLimits<idx_t>::Maximum();
	original.max_token_index_seen = NumericLimits<idx_t>::Maximum() - 1;
	original.result = &result;
	cache.Store(0, 100, original);
	auto pinned = cache.Lookup(0, 100);
	REQUIRE(pinned);

	ParserPackratEntry failure;
	failure.token_index_after = 101;
	failure.max_token_index_seen = 102;
	cache.Store(1, 100, failure);
	for (idx_t position = 0; position < 2200; position++) {
		cache.Store(0, position, failure);
	}
	auto retained = cache.Lookup(0, 100);
	REQUIRE(retained.get() == pinned.get());
	REQUIRE(retained->success);
	REQUIRE(retained->token_index_after == original.token_index_after);
	REQUIRE(retained->max_token_index_seen == original.max_token_index_seen);
	REQUIRE(retained->result.get() == &result);
	for (auto position : {idx_t(101), idx_t(131), idx_t(132), idx_t(1099), idx_t(2199)}) {
		auto entry = cache.Lookup(0, position);
		REQUIRE(entry);
		REQUIRE_FALSE(entry->success);
		REQUIRE(entry->token_index_after == failure.token_index_after);
		REQUIRE(entry->max_token_index_seen == failure.max_token_index_seen);
		REQUIRE_FALSE(entry->result);
	}
	REQUIRE_FALSE(cache.Lookup(0, 99));
	REQUIRE_FALSE(cache.Lookup(0, 2200));
	auto other_slot = cache.Lookup(1, 100);
	REQUIRE(other_slot);
	REQUIRE_FALSE(other_slot->success);
	REQUIRE_FALSE(cache.Lookup(1, 101));
}

TEST_CASE("Packrat cache holds only tokens from its first one and its own slots", "[api]") {
	for (auto shape : {pair<idx_t, idx_t> {0, 0}, pair<idx_t, idx_t> {0, 1}, pair<idx_t, idx_t> {100, 1},
	                   pair<idx_t, idx_t> {200, 3}}) {
		ArenaAllocator arena(Allocator::DefaultAllocator());
		ParserPackratCache cache(arena, shape.first, shape.second);
		ParserPackratEntry value;
		value.success = true;
		value.token_index_after = NumericLimits<idx_t>::Maximum();
		for (idx_t slot = 0; slot < 4; slot++) {
			for (auto position : {idx_t(0), idx_t(99), idx_t(100), idx_t(200), idx_t(1000)}) {
				REQUIRE_FALSE(cache.Lookup(slot, position));
				cache.Store(slot, position, value);
				auto entry = cache.Lookup(slot, position);
				const bool cached = slot < shape.second && position >= shape.first;
				REQUIRE(bool(entry) == cached);
				if (cached) {
					REQUIRE(entry->success);
					REQUIRE(entry->token_index_after == value.token_index_after);
				}
			}
		}
	}
}

class GroupKeywordTestMatcher final : public KeywordMatcher {
public:
	explicit GroupKeywordTestMatcher(const string &word_p) : KeywordMatcher(word_p, KeywordInfo()), word(word_p) {
	}
	void InitializeFirstSet(MatcherFirstSet &first, const GrammarLiteralTable &table) const override {
		auto literal = table.Lookup(word).LiteralId();
		REQUIRE(literal != 0);
		first.AddLiteral(literal);
	}
	MatcherResult MatchAtomic(MatchState &state) const override {
		if (should_throw) {
			throw InvalidInputException("group leaf failure");
		}
		return KeywordMatcher::MatchAtomic(state);
	}

	bool should_throw = false;

private:
	string word;
};

static vector<string> MatchGroupTest(const Matcher &matcher, MatchMode mode, const string &text, bool cursor) {
	vector<MatcherToken> tokens;
	auto words = StringUtil::Split(text, ' ');
	idx_t offset = 0;
	for (auto &word : words) {
		if (!word.empty()) {
			tokens.emplace_back(word, offset, TokenType::KEYWORD);
		}
		offset += word.size() + 1;
	}
	tokens.emplace_back("", text.size(), cursor ? TokenType::END_OF_INPUT_AUTOCOMPLETE : TokenType::END_OF_INPUT);
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator allocator;
	ArenaAllocator processes(Allocator::DefaultAllocator());
	idx_t max_position = 0;
	MatchContext context(suggestions, allocator, processes, max_position, mode);
	MatchState state(iterator, context);
	auto result = matcher.MatchParseResult(state);
	REQUIRE(processes.SizeInBytes() == 0);
	vector<string> snapshot {
	    StringUtil::Format("%d:%llu:%llu", result.IsSuccess(), state.token_iterator.Position(), max_position),
	    result.HasParseResult() ? result.GetParseResult()->ToString() : string()};
	for (auto &token : tokens) {
		snapshot.push_back(StringUtil::Format("%d", static_cast<uint8_t>(token.type)));
	}
	for (auto &suggestion : suggestions) {
		snapshot.push_back(StringUtil::Format("%s:%d:%d:%llu", suggestion.keyword.candidate,
		                                      static_cast<uint8_t>(suggestion.type), suggestion.keyword.score_bonus,
		                                      suggestion.keyword.suggestion_pos));
	}
	return snapshot;
}

TEST_CASE("Prepared list groups preserve entry boundaries, fallbacks and allocator moves", "[api]") {
	CompiledGrammarRule atom_rule("Atom", nullptr), inner_rule("Inner", nullptr), middle_rule("Middle", nullptr),
	    outer_rule("Outer", nullptr);
	GroupKeywordTestMatcher atom("SELECT"), b("FROM"), c("WHERE"), d("LIMIT");
	atom.SetRule(atom_rule);
	OptionalMatcher optional_b(b), optional_c(c), optional_d(d);
	MatcherAllocator allocator;
	auto &inner = allocator.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	auto &middle = allocator.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	auto &outer = allocator.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	inner.SetRule(inner_rule);
	middle.SetRule(middle_rule);
	outer.SetRule(outer_rule);
	vector<reference<ListMatcher>> lists {inner, middle, outer};
	for (auto &list : lists) {
		list.get().SetCollapsible();
	}
	inner.matchers = {atom, optional_b};
	middle.matchers = {inner, optional_c};
	outer.matchers = {middle, optional_d};
	auto &grammar = CompiledGrammar::Base();
	auto &table = grammar.GetKeywordHelper().GetLiteralTable();
	ComputeFirstSets(outer, table);
	auto snapshots = [&]() {
		vector<vector<string>> result;
		for (auto &entry : lists) {
			for (auto mode : {MatchMode::BUILD_PARSE_RESULT, MatchMode::RECOGNIZE_ONLY}) {
				for (auto cursor : {false, true}) {
					for (auto &text : vector<string> {"", "SELECT", "SELECT FROM", "SELECT WHERE", "SELECT LIMIT",
					                                  "SELECT FROM WHERE LIMIT", "SELECT X", "X"}) {
						result.push_back(MatchGroupTest(entry, mode, text, cursor));
					}
				}
			}
		}
		return result;
	};
	auto expected = snapshots();
	allocator.InitializeListChains();
	REQUIRE(outer.GetPreparedChain());
	REQUIRE(outer.GetPreparedChain() == inner.GetPreparedChain());
	REQUIRE(middle.GetPreparedChain() == inner.GetPreparedChain());
	REQUIRE(outer.GetPreparedChain()->lists.size() == 3);
	REQUIRE(snapshots() == expected);

	auto moved = std::move(allocator);
	REQUIRE(snapshots() == expected);
	moved.InitializeListChains();
	REQUIRE(outer.GetPreparedChain()->lists.size() == 3);
	REQUIRE(snapshots() == expected);

	SECTION("A second parent ends the group before the shared child") {
		auto &other = moved.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
		other.SetCollapsible();
		other.matchers = {inner, optional_d};
		ComputeFirstSets(other, table);
		moved.InitializeListChains();
		REQUIRE(outer.GetPreparedChain());
		REQUIRE(outer.GetPreparedChain()->lists.size() == 2);
		REQUIRE_FALSE(inner.GetPreparedChain());
		REQUIRE(snapshots() == expected);
	}
	SECTION("Changing a tail invalidates the old group before rebuilding") {
		middle.matchers[1] = c;
		for (auto &list : lists) {
			list.get().InitializeListChain();
		}
		ComputeFirstSets(outer, table);
		expected = snapshots();
		moved.InitializeListChains();
		for (auto &list : lists) {
			REQUIRE_FALSE(list.get().GetPreparedChain());
		}
		REQUIRE(snapshots() == expected);
	}
}

TEST_CASE("Prepared list groups do not collapse to a present named prefix", "[api]") {
	// Program <- Middle 'WHERE'?   Middle <- 'NOT'? Inner   Inner <- Atom 'FROM'?   Atom <- 'SELECT'
	CompiledGrammarRule atom_rule("Atom", nullptr), prefix_rule("Prefix", nullptr), inner_rule("Inner", nullptr),
	    middle_rule("Middle", nullptr), outer_rule("Program", nullptr);
	GroupKeywordTestMatcher atom("SELECT"), not_keyword("NOT"), from_keyword("FROM"), where_keyword("WHERE");
	atom.SetRule(atom_rule);
	OptionalMatcher optional_not(not_keyword), optional_from(from_keyword), optional_where(where_keyword);
	// the prefix carries a rule, so its result passes the named-result guard of the collapse
	optional_not.SetRule(prefix_rule);
	MatcherAllocator allocator;
	auto &inner = allocator.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	auto &middle = allocator.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	auto &outer = allocator.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
	inner.SetRule(inner_rule);
	middle.SetRule(middle_rule);
	outer.SetRule(outer_rule);
	vector<reference<ListMatcher>> lists {inner, middle, outer};
	for (auto &list : lists) {
		list.get().SetCollapsible();
	}
	inner.matchers = {atom, optional_from};
	middle.matchers = {optional_not, inner};
	outer.matchers = {middle, optional_where};
	auto &grammar = CompiledGrammar::Base();
	auto &table = grammar.GetKeywordHelper().GetLiteralTable();
	ComputeFirstSets(outer, table);
	auto snapshots = [&]() {
		vector<vector<string>> result;
		for (auto &entry : lists) {
			for (auto mode : {MatchMode::BUILD_PARSE_RESULT, MatchMode::RECOGNIZE_ONLY}) {
				for (auto cursor : {false, true}) {
					for (auto &text :
					     vector<string> {"", "SELECT", "NOT SELECT", "NOT SELECT FROM", "NOT SELECT WHERE",
					                     "NOT SELECT FROM WHERE", "NOT", "NOT X", "SELECT FROM WHERE", "X"}) {
						result.push_back(MatchGroupTest(entry, mode, text, cursor));
					}
				}
			}
		}
		return result;
	};
	auto expected = snapshots();
	allocator.InitializeListChains();
	REQUIRE(outer.GetPreparedChain());
	REQUIRE(outer.GetPreparedChain()->lists.size() == 3);
	REQUIRE(middle.GetChainChildIndex() == 1);
	// the present prefix must not stand in for the group: both tokens are consumed
	auto prepared = MatchGroupTest(outer, MatchMode::BUILD_PARSE_RESULT, "NOT SELECT", false);
	REQUIRE(prepared[0] == "1:2:2");
	REQUIRE(snapshots() == expected);
}

TEST_CASE("Deep prepared list groups keep success and exception state on the heap", "[api]") {
	CompiledGrammarRule rule("GroupLeaf", nullptr);
	GroupKeywordTestMatcher atom("SELECT");
	atom.SetRule(rule);
	auto &grammar = CompiledGrammar::Base();
	auto &table = grammar.GetKeywordHelper().GetLiteralTable();
	ComputeFirstSets(atom, table);
	MatcherAllocator allocator;
	optional_ptr<ListMatcher> root;
	for (idx_t i = 0; i < 4096; i++) {
		auto &list = allocator.Allocate(make_uniq<ListMatcher>()).Cast<ListMatcher>();
		list.SetCollapsible();
		list.SetRule(rule);
		list.matchers.push_back(root ? reference<Matcher>(*root) : reference<Matcher>(atom));
		// A one-child list has exactly its child's FIRST set; avoid quadratic test setup.
		list.first_set = atom.first_set;
		root = list;
	}
	allocator.InitializeListChains();
	REQUIRE(root->GetPreparedChain());
	REQUIRE(root->GetPreparedChain()->lists.size() == 4096);
	vector<MatcherToken> tokens {MatcherToken("SELECT", 0, TokenType::KEYWORD)};
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator results;
	ArenaAllocator processes(Allocator::DefaultAllocator());
	auto &guard = *processes.Make<uint64_t>(0x123456789abcdef0);
	auto parent_bytes = processes.SizeInBytes();
	idx_t max_position = 0;
	MatchContext context(suggestions, results, processes, max_position);
	MatchStack stack;
	for (auto fail : {true, false}) {
		atom.should_throw = fail;
		MatchState state(iterator, context);
		if (fail) {
			REQUIRE_THROWS_WITH(stack.Execute({*root, state}), Catch::Contains("group leaf failure"));
		} else {
			auto result = stack.Execute({*root, state});
			REQUIRE(result.IsSuccess());
			REQUIRE(result.HasParseResult());
			REQUIRE(result.GetParseResult()->GetRule().get() == &rule);
			REQUIRE(result.GetParseResult()->collapsed);
			REQUIRE(state.token_iterator.Position() == 1);
		}
		REQUIRE(processes.SizeInBytes() == parent_bytes);
		REQUIRE(guard == 0x123456789abcdef0);
	}
}
