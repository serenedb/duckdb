#include "catch.hpp"
#include <type_traits>
#include "test_helpers.hpp"

#include "duckdb/common/limits.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/keyword_helper/default_keyword_maps.hpp"
#include "duckdb/parser/peg/keyword_helper/parsed_grammar_keyword_helper.hpp"
#include "duckdb/parser/peg/matcher/list.hpp"
#include "duckdb/parser/peg/matcher_factory.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/parser_packrat.hpp"
#include "duckdb/parser/peg/tokenizer/parser_tokenizer.hpp"

using namespace duckdb;

struct LiteralChoiceTestResult {
	bool success;
	idx_t position;
	idx_t max_position;
	string tree;
};

static compiled_rules_map_t CompileTestProgramRule(const ParsedGrammar &grammar) {
	compiled_rules_map_t rules;
	auto rule = grammar.GetRule("Program");
	if (!rule) {
		throw InternalException("Test grammar is missing the Program rule");
	}
	rules.emplace(rule->name, make_uniq<CompiledGrammarRule>(rule->name, rule->transform_process, rule->collapsible));
	return rules;
}

static vector<MatcherSuggestion> GetLiteralChoiceSuggestions(const Matcher &matcher) {
	vector<MatcherToken> tokens;
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator allocator;
	idx_t max_position = 0;
	ArenaAllocator process_allocator(Allocator::DefaultAllocator());
	MatchContext context(suggestions, allocator, process_allocator, max_position);
	MatchState state(iterator, context);
	matcher.AddSuggestion(state);
	return suggestions;
}

TEST_CASE("Literal choice dispatch retains autocomplete metadata", "[api]") {
	auto compiled = CompiledGrammar::Create();
	auto grammar = ParsedGrammar::Parse("Program <- 'TABLE' / '(' / '.' / 'table'");
	auto rules = CompileTestProgramRule(grammar);
	MatcherAllocator allocator;
	MatcherFactory factory(allocator, grammar, rules, compiled.GetKeywordHelper(), {});
	auto &root = factory.CreateRootMatcher("Program").Cast<ListMatcher>();
	auto &choice = root.matchers[0].get().Cast<ChoiceMatcher>();
	vector<reference<Matcher>> children = choice.matchers;
	ChoiceMatcher sequential(std::move(children));
	auto actual = GetLiteralChoiceSuggestions(choice);
	auto expected = GetLiteralChoiceSuggestions(sequential);
	REQUIRE(actual.size() == 3);
	REQUIRE(actual.size() == expected.size());
	for (idx_t i = 0; i < actual.size(); i++) {
		REQUIRE(actual[i].type == expected[i].type);
		REQUIRE(actual[i].keyword.candidate == expected[i].keyword.candidate);
		REQUIRE(actual[i].keyword.score_bonus == expected[i].keyword.score_bonus);
		REQUIRE(actual[i].keyword.extra_char == expected[i].keyword.extra_char);
		REQUIRE(actual[i].keyword.candidate_type == expected[i].keyword.candidate_type);
	}
}

static LiteralChoiceTestResult MatchLiteralChoiceTest(const Matcher &matcher, const string &text, MatchMode mode) {
	vector<MatcherToken> tokens;
	if (!text.empty()) {
		tokens.emplace_back(text, 0, TokenType::KEYWORD);
	}
	TokenIterator iterator(tokens);
	vector<MatcherSuggestion> suggestions;
	ParseResultAllocator allocator;
	ArenaAllocator packrat_allocator(Allocator::DefaultAllocator());
	ParserPackratCache packrat(packrat_allocator, 0, 0);
	idx_t max_position = 0;
	ArenaAllocator process_allocator(Allocator::DefaultAllocator());
	MatchContext context(suggestions, allocator, process_allocator, max_position, mode,
	                     IdentifierCaseMode::PRESERVE_CASE, &packrat);
	MatchState state(iterator, context);
	auto result = matcher.MatchParseResult(state);
	return {result.IsSuccess(), state.token_iterator.Position(), max_position,
	        result.HasParseResult() ? result.GetParseResult()->ToString() : string()};
}

TEST_CASE("Literal choice dispatch preserves ordered choice results", "[api]") {
	auto compiled = CompiledGrammar::Create();
	auto grammar = ParsedGrammar::Parse("Program <- 'SELECT' / 'FROM' / 'select' / 'WHERE' / '('");
	auto rules = CompileTestProgramRule(grammar);
	MatcherAllocator allocator;
	MatcherFactory factory(allocator, grammar, rules, compiled.GetKeywordHelper(), {});
	auto &root = factory.CreateRootMatcher("Program").Cast<ListMatcher>();
	auto &choice = root.matchers[0].get().Cast<ChoiceMatcher>();
	vector<reference<Matcher>> children = choice.matchers;
	ChoiceMatcher sequential(std::move(children));
	auto &table = compiled.GetKeywordHelper().GetLiteralTable();
	REQUIRE(choice.matchers[0].get().Cast<KeywordMatcher>().GetDispatchLiteral(table).IsValid());
	for (auto mode : {MatchMode::BUILD_PARSE_RESULT, MatchMode::RECOGNIZE_ONLY}) {
		for (auto &text : vector<string> {"select", "FROM", "where", "(", "unknown_literal", ""}) {
			auto actual = MatchLiteralChoiceTest(choice, text, mode);
			auto expected = MatchLiteralChoiceTest(sequential, text, mode);
			REQUIRE(actual.success == expected.success);
			REQUIRE(actual.position == expected.position);
			REQUIRE(actual.max_position == expected.max_position);
			REQUIRE(actual.tree == expected.tree);
		}
	}
}

class DispatchOverrideKeywordMatcher final : public KeywordMatcher {
public:
	DispatchOverrideKeywordMatcher(const string &keyword, const KeywordInfo &info, const PEGKeywordHelper &helper,
	                               idx_t &calls_p)
	    : KeywordMatcher(keyword, info, helper), calls(calls_p), accepts_from(keyword == "SELECT") {
	}

	MatcherResult MatchAtomic(MatchState &state) const override {
		calls++;
		auto token = state.token_iterator.Current();
		if (accepts_from && token && StringUtil::CIEquals(token->text, "FROM")) {
			state.token_iterator.Advance();
			return MatcherResult::Success();
		}
		return KeywordMatcher::MatchAtomic(state);
	}

private:
	idx_t &calls;
	bool accepts_from;
};

class DispatchOverrideMatcherFactory final : public MatcherFactory {
public:
	DispatchOverrideMatcherFactory(MatcherAllocator &allocator, const ParsedGrammar &grammar,
	                               const compiled_rules_map_t &rules, const PEGKeywordHelper &helper_p, idx_t &calls_p)
	    : MatcherFactory(allocator, grammar, rules, helper_p, {}), helper(helper_p), calls(calls_p) {
	}

private:
	unique_ptr<KeywordMatcher> CreateKeyword(const string &keyword, const KeywordInfo &info) const override {
		return make_uniq<DispatchOverrideKeywordMatcher>(keyword, info, helper, calls);
	}

	const PEGKeywordHelper &helper;
	idx_t &calls;
};

TEST_CASE("Literal dispatch does not assume custom keyword matcher semantics", "[api]") {
	auto compiled = CompiledGrammar::Create();
	auto grammar = ParsedGrammar::Parse("Program <- 'SELECT' / 'FROM'");
	auto rules = CompileTestProgramRule(grammar);
	MatcherAllocator allocator;
	idx_t calls = 0;
	DispatchOverrideMatcherFactory factory(allocator, grammar, rules, compiled.GetKeywordHelper(), calls);
	auto &root = factory.CreateRootMatcher("Program");
	auto result = MatchLiteralChoiceTest(root, "FROM", MatchMode::RECOGNIZE_ONLY);
	REQUIRE(result.success);
	REQUIRE(result.position == 1);
	REQUIRE(calls == 1);
}

TEST_CASE("Literal dispatch leaves mixed and unregistered alternatives unchanged", "[api]") {
	auto compiled = CompiledGrammar::Create();
	for (auto &definition : vector<string> {"Program <- 'SELECT' / ('FROM' 'WHERE')",
	                                        "Program <- 'SELECT' / 'unregistered_dispatch_word'"}) {
		auto grammar = ParsedGrammar::Parse(definition);
		auto rules = CompileTestProgramRule(grammar);
		MatcherAllocator allocator;
		MatcherFactory factory(allocator, grammar, rules, compiled.GetKeywordHelper(), {});
		auto &root = factory.CreateRootMatcher("Program").Cast<ListMatcher>();
		auto &choice = root.matchers[0].get().Cast<ChoiceMatcher>();
		vector<reference<Matcher>> children = choice.matchers;
		ChoiceMatcher sequential(std::move(children));
		for (auto &text : vector<string> {"SELECT", "FROM", "unregistered_dispatch_word", "missing"}) {
			auto actual = MatchLiteralChoiceTest(choice, text, MatchMode::BUILD_PARSE_RESULT);
			auto expected = MatchLiteralChoiceTest(sequential, text, MatchMode::BUILD_PARSE_RESULT);
			REQUIRE(actual.success == expected.success);
			REQUIRE(actual.position == expected.position);
			REQUIRE(actual.max_position == expected.max_position);
			REQUIRE(actual.tree == expected.tree);
		}
	}
}

TEST_CASE("Keyword category masks require explicit conversions and valid IDs", "[api]") {
	static_assert(!std::is_convertible<uint8_t, keyword_categories_t>::value, "Category masks must be explicit");
	static_assert(!std::is_convertible<keyword_categories_t, uint8_t>::value, "Category masks must stay opaque");
	static_assert(!std::is_assignable<keyword_categories_t &, uint8_t>::value, "Raw masks must be explicit");
	constexpr auto first = keyword_categories_t::CreateCategory(0);
	constexpr auto last = keyword_categories_t::CreateCategory(keyword_categories_t::MAX_CATEGORY_ID - 1);
	static_assert(sizeof(keyword_categories_t) == sizeof(uint8_t), "Category masks must remain compact");
	REQUIRE(static_cast<uint8_t>(first) == 1);
	REQUIRE(static_cast<uint8_t>(last) == 128);
	REQUIRE(keyword_categories_t(static_cast<uint8_t>(first)) == first);
	REQUIRE((first & last) == keyword_categories_t());
	REQUIRE(((first | last) & first) == first);
	REQUIRE(first != keyword_categories_t());
	REQUIRE_THROWS_WITH(keyword_categories_t::CreateCategory(keyword_categories_t::MAX_CATEGORY_ID),
	                    Catch::Contains("Keyword category ID must be between"));
	REQUIRE_THROWS_WITH(keyword_categories_t::CreateCategory(256),
	                    Catch::Contains("Keyword category ID must be between"));
}

TEST_CASE("Literal IDs and opaque flags are independent", "[api]") {
	REQUIRE(sizeof(LiteralInfo) == sizeof(uint32_t));
	REQUIRE(sizeof(LiteralInfo().LiteralId()) == sizeof(uint16_t));
	LiteralInfo missing;
	REQUIRE(missing.LiteralId() == 0);
	REQUIRE_FALSE(missing.IsKeyword());
	REQUIRE_FALSE(missing.HasAnyFlags(~keyword_categories_t()));
	LiteralInfo original(LiteralInfo::MAX_LITERAL_ID);
	REQUIRE(original.LiteralId() == 65535);
	REQUIRE_FALSE(original.IsKeyword());
	LiteralInfo accumulated(LiteralInfo::MAX_LITERAL_ID);
	keyword_categories_t expected_flags;
	for (idx_t id = 0; id < keyword_categories_t::MAX_CATEGORY_ID; id++) {
		auto flag = keyword_categories_t::CreateCategory(id);
		LiteralInfo literal(LiteralInfo::MAX_LITERAL_ID, flag);
		REQUIRE(literal.HasAnyFlags(flag));
		REQUIRE_FALSE(literal.HasAnyFlags(~flag));
		REQUIRE_FALSE(literal.HasAnyFlags(keyword_categories_t()));
		REQUIRE(literal.IsKeyword());
		REQUIRE(literal.LiteralId() == original.LiteralId());
		REQUIRE_FALSE(literal == original);
		LiteralInfo copy(literal);
		REQUIRE(copy == literal);
		LiteralInfo unassigned;
		unassigned.AddCategories(flag);
		REQUIRE(unassigned.LiteralId() == 0);
		REQUIRE(unassigned.IsKeyword());
		REQUIRE(unassigned.CategoryFlags() == flag);
		accumulated.AddCategories(flag);
		expected_flags |= flag;
		REQUIRE(accumulated.LiteralId() == LiteralInfo::MAX_LITERAL_ID);
		REQUIRE(accumulated.CategoryFlags() == expected_flags);
		LiteralInfo before(accumulated);
		accumulated.AddCategories(flag);
		accumulated.AddCategories(keyword_categories_t());
		REQUIRE(accumulated == before);
	}
}

TEST_CASE("Default keyword categories decode independently of literal IDs", "[api]") {
	DefaultKeywordMaps maps;
	vector<KeywordCategory> expected;
	REQUIRE(DefaultKeywordMaps::GetKeywordCategories(LiteralInfo()).empty());
	REQUIRE(DefaultKeywordMaps::GetKeywordCategories(LiteralInfo(LiteralInfo::MAX_LITERAL_ID)).empty());
	vector<pair<KeywordCategory, reference<case_insensitive_set_t>>> categories {
	    {KeywordCategory::KEYWORD_RESERVED, maps.reserved_keyword_map},
	    {KeywordCategory::KEYWORD_UNRESERVED, maps.unreserved_keyword_map},
	    {KeywordCategory::KEYWORD_TYPE_FUNC, maps.typefunc_keyword_map},
	    {KeywordCategory::KEYWORD_COL_NAME, maps.colname_keyword_map},
	    {KeywordCategory::KEYWORD_TYPE_NAME, maps.typename_keyword_map}};
	for (auto &category : categories) {
		category.second.get().insert("overlapping");
		expected.push_back(category.first);
		auto single_word = "category_" + to_string(expected.size());
		category.second.get().insert(single_word);
		REQUIRE(DefaultKeywordMaps::GetKeywordCategories(maps.LookupKeyword(single_word)) ==
		        vector<KeywordCategory> {category.first});
		for (auto id : {uint16_t(0), uint16_t(1), LiteralInfo::MAX_LITERAL_ID}) {
			auto info = maps.LookupKeyword("OVERLAPPING", id);
			REQUIRE(info.LiteralId() == id);
			REQUIRE(DefaultKeywordMaps::GetKeywordCategories(info) == expected);
		}
	}
}

TEST_CASE("Grammar literal IDs reject overflow", "[api]") {
	auto grammar = ParsedGrammar::Parse("LiteralTest <- '('");
	case_insensitive_map_t<LiteralInfo> keywords;
	const auto flags = keyword_categories_t::CreateCategory(6) | keyword_categories_t::CreateCategory(7);
	for (idx_t i = 1; i < LiteralInfo::MAX_LITERAL_ID; i++) {
		keywords.emplace("literal_limit_" + to_string(i), LiteralInfo(0, flags));
	}
	GrammarLiteralTable table(grammar, keywords);
	idx_t max_id = table.Lookup("(").LiteralId();
	for (auto &entry : keywords) {
		auto info = table.Lookup(entry.first);
		REQUIRE(info.LiteralId() != 0);
		REQUIRE(info.HasAnyFlags(keyword_categories_t::CreateCategory(6)));
		REQUIRE(info.HasAnyFlags(keyword_categories_t::CreateCategory(7)));
		max_id = MaxValue<idx_t>(max_id, info.LiteralId());
	}
	REQUIRE(max_id == LiteralInfo::MAX_LITERAL_ID);
	keywords.emplace("one_literal_too_many", LiteralInfo());
	REQUIRE_THROWS_WITH(GrammarLiteralTable(grammar, keywords),
	                    Catch::Matchers::Contains("Grammar has too many distinct literals"));
}

TEST_CASE("Grammar literal IDs include category-only words and overlapping categories", "[api]") {
	auto grammar = ParsedGrammar::Parse("LiteralTest <- 'SELECT' / 'select' / '('");
	DefaultKeywordMaps categories;
	categories.reserved_keyword_map.insert("SELECT");
	categories.typefunc_keyword_map.insert("category_only");
	categories.typename_keyword_map.insert("CATEGORY_ONLY");
	GrammarLiteralTable table(grammar, categories.ToLiteralMap());
	REQUIRE(sizeof(LiteralInfo) == sizeof(uint32_t));
	REQUIRE(table.Lookup("select") == table.Lookup("SELECT"));
	REQUIRE(table.Lookup("SELECT").LiteralId() != 0);
	REQUIRE(table.Lookup("SELECT").IsKeyword());
	REQUIRE(table.Lookup("(").LiteralId() != 0);
	REQUIRE_FALSE(table.Lookup("(").IsKeyword());
	REQUIRE(table.Lookup("category_only").LiteralId() != 0);
	vector<KeywordCategory> expected {KeywordCategory::KEYWORD_TYPE_FUNC, KeywordCategory::KEYWORD_TYPE_NAME};
	REQUIRE(DefaultKeywordMaps::GetKeywordCategories(table.Lookup("category_only")) == expected);
	REQUIRE(DefaultKeywordMaps::GetKeywordCategories(table.Lookup("SELECT")) ==
	        vector<KeywordCategory> {KeywordCategory::KEYWORD_RESERVED});
	REQUIRE(DefaultKeywordMaps::GetKeywordCategories(table.Lookup("(")).empty());
	REQUIRE(DefaultKeywordMaps::GetKeywordCategories(table.Lookup("missing")).empty());
	REQUIRE(table.Lookup("missing").LiteralId() == 0);
	REQUIRE_FALSE(table.Lookup("missing").IsKeyword());
}

TEST_CASE("Literal lookup preserves long grammar literals and category-only words", "[api]") {
	auto literal = string(256, 'a');
	auto keyword = string(512, 'b');
	auto grammar = ParsedGrammar::Parse("LiteralTest <- '" + literal + "'");
	const auto flag = keyword_categories_t::CreateCategory(6);
	case_insensitive_map_t<LiteralInfo> keywords;
	keywords.emplace(keyword, LiteralInfo(0, flag));
	GrammarLiteralTable table(grammar, keywords);
	REQUIRE(table.Lookup(literal).LiteralId() != 0);
	REQUIRE(table.Lookup(StringUtil::Upper(literal)) == table.Lookup(literal));
	REQUIRE(table.Lookup(keyword).HasAnyFlags(flag));
	REQUIRE(table.Lookup(StringUtil::Upper(keyword)) == table.Lookup(keyword));
	REQUIRE(table.Lookup(keyword + "b") == LiteralInfo());
	REQUIRE(table.Lookup(string(512, 'c')) == LiteralInfo());
	REQUIRE(table.Lookup(string(65536, 'a')) == LiteralInfo());
}

TEST_CASE("Grammar literal tables preserve dialect-defined flags", "[api]") {
	auto grammar = ParsedGrammar::Parse("LiteralTest <- 'SHARED' / 'shared' / 'plain'");
	const keyword_categories_t first_flag = keyword_categories_t::CreateCategory(6);
	const keyword_categories_t second_flag = keyword_categories_t::CreateCategory(7);
	case_insensitive_map_t<LiteralInfo> keywords;
	keywords.emplace("shared", LiteralInfo(0, first_flag | second_flag));
	keywords.emplace("category_only", LiteralInfo(0, second_flag));
	GrammarLiteralTable table(grammar, keywords);

	auto shared = table.Lookup("SHARED");
	auto category_only = table.Lookup("CATEGORY_ONLY");
	auto plain = table.Lookup("plain");
	REQUIRE(shared == table.Lookup("shared"));
	REQUIRE(shared.LiteralId() != 0);
	REQUIRE(category_only.LiteralId() != 0);
	REQUIRE(plain.LiteralId() != 0);
	REQUIRE(shared.LiteralId() != category_only.LiteralId());
	REQUIRE(shared.LiteralId() != plain.LiteralId());
	REQUIRE(category_only.LiteralId() != plain.LiteralId());
	REQUIRE(shared.HasAnyFlags(first_flag));
	REQUIRE(shared.HasAnyFlags(second_flag));
	REQUIRE(category_only.HasAnyFlags(second_flag));
	REQUIRE_FALSE(category_only.HasAnyFlags(first_flag));
	REQUIRE_FALSE(plain.IsKeyword());
	REQUIRE_FALSE(plain.HasAnyFlags(first_flag | second_flag));
	REQUIRE(table.Lookup("missing") == LiteralInfo());
}

TEST_CASE("Token literal caches follow grammar identity and token edits", "[api]") {
	auto grammar = ParsedGrammar::Parse("LiteralTest <- 'SELECT'");
	DefaultKeywordMaps first_categories;
	first_categories.reserved_keyword_map.insert("SELECT");
	DefaultKeywordMaps second_categories;
	second_categories.unreserved_keyword_map.insert("SELECT");
	second_categories.typename_keyword_map.insert("extension_word");
	GrammarLiteralTable first(grammar, first_categories.ToLiteralMap());
	optional<GrammarLiteralTable> second;
	second.emplace(grammar, second_categories.ToLiteralMap());
	vector<MatcherToken> tokens {MatcherToken("select", 0, TokenType::KEYWORD),
	                             MatcherToken("extension_word", 7, TokenType::IDENTIFIER)};
	TokenIterator iterator(tokens);
	REQUIRE(iterator.CurrentLiteralInfo(first) == first.Lookup("SELECT"));
	TokenIterator branch(iterator);
	branch.Advance();
	branch.SetPreviousTokenType(TokenType::COLUMN_NAME);
	REQUIRE(iterator.CurrentLiteralInfo(first) == first.Lookup("SELECT"));
	REQUIRE(iterator.CurrentLiteralInfo(*second) == second->Lookup("SELECT"));
	REQUIRE_FALSE(iterator.CurrentLiteralInfo(*second) == first.Lookup("SELECT"));
	REQUIRE(branch.CurrentLiteralInfo(first).LiteralId() == 0);
	REQUIRE(branch.CurrentLiteralInfo(*second) == second->Lookup("extension_word"));
	REQUIRE(branch.CurrentLiteralInfo(first).LiteralId() == 0);
	iterator.CurrentLiteralInfo(*second);
	auto old_cache_id = second->CacheId();
	second.reset();
	second.emplace(grammar, first_categories.ToLiteralMap());
	REQUIRE(second->CacheId() != old_cache_id);
	REQUIRE(iterator.CurrentLiteralInfo(*second) == first.Lookup("SELECT"));
	tokens[0] = MatcherToken("extension_word", 0, TokenType::IDENTIFIER);
	TokenIterator edited(tokens);
	REQUIRE(edited.CurrentLiteralInfo(*second).LiteralId() == 0);
	branch.Advance();
	REQUIRE(branch.CurrentLiteralInfo(first).LiteralId() == 0);
}

class LiteralTestKeywordHelper final : public PEGKeywordHelper {
public:
	explicit LiteralTestKeywordHelper(bool allow_identifier = false)
	    : literal_table(ParsedGrammar::Parse("LiteralTest <- 'custom_word'"), BuildKeywords(allow_identifier)) {
	}
	const GrammarLiteralTable &GetLiteralTable() const override {
		return literal_table;
	}
	keyword_categories_t GetIdentifierMask(SuggestionState type) const override {
		return DefaultKeywordMaps::GetIdentifierMask(type);
	}
	vector<ParserKeyword> KeywordList() const override {
		return {};
	}

private:
	static case_insensitive_map_t<LiteralInfo> BuildKeywords(bool allow_identifier) {
		DefaultKeywordMaps maps;
		if (allow_identifier) {
			maps.unreserved_keyword_map.insert("custom_word");
		} else {
			maps.reserved_keyword_map.insert("custom_word");
		}
		return maps.ToLiteralMap();
	}

	GrammarLiteralTable literal_table;
};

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

TEST_CASE("Custom keyword helpers and standalone literal matchers keep their semantics", "[api]") {
	LiteralTestKeywordHelper helper;
	REQUIRE(helper.GetLiteralTable().Lookup("custom_word").LiteralId() != 0);
	IdentifierMatcher identifier(SuggestionState::SUGGEST_COLUMN_NAME, helper);
	REQUIRE_FALSE(MatchLiteralTestToken(identifier, "CUSTOM_WORD"));
	LiteralTestKeywordHelper permissive_helper(true);
	IdentifierMatcher permissive_identifier(SuggestionState::SUGGEST_COLUMN_NAME, permissive_helper);
	REQUIRE(MatchLiteralTestToken(permissive_identifier, "CUSTOM_WORD"));
	KeywordMatcher standalone("custom_word", KeywordInfo());
	KeywordMatcher custom_helper("custom_word", KeywordInfo(), helper);
	REQUIRE(MatchLiteralTestToken(standalone, "CUSTOM_WORD"));
	REQUIRE(MatchLiteralTestToken(custom_helper, "CUSTOM_WORD"));
	REQUIRE_FALSE(MatchLiteralTestToken(custom_helper, "another_word"));
	KeywordMatcher unregistered("unregistered_literal_test_word", KeywordInfo(),
	                            CompiledGrammar::Base().GetKeywordHelper());
	REQUIRE(MatchLiteralTestToken(unregistered, "UNREGISTERED_LITERAL_TEST_WORD"));
	REQUIRE_FALSE(MatchLiteralTestToken(unregistered, "another_word"));
}

TEST_CASE("The parser's tokens keep the literal info the tokenizer cached", "[api]") {
	auto &grammar = CompiledGrammar::Base();
	auto &table = grammar.GetKeywordHelper().GetLiteralTable();
	const string sql = "SELECT a.b, 42, 'text', \"quoted\" FROM tbl WHERE x <= 1.5e3 AND y::INT IN (1, 2);";
	// the iterator Parser::ParseQuery matches on: a word the tokenizer looked up is not looked up again
	ParserTokenizerBehavior behavior(sql);
	grammar.GetTokenizer().TokenizeInput(behavior);
	TokenIterator iterator(behavior);
	REQUIRE(iterator.Size() > 20);
	idx_t words = 0;
	for (idx_t i = 0; i < iterator.Size(); i++) {
		auto &token = iterator.GetToken(i);
		const bool quoted = !token.text.empty() && token.text[0] == '"';
		if (token.type != TokenType::KEYWORD && (token.type != TokenType::IDENTIFIER || quoted)) {
			continue;
		}
		INFO("token " << i << ": " << token.text);
		REQUIRE(token.HasLiteralInfo(table));
		words++;
	}
	REQUIRE(words == 11);
	// a borrowed token vector may have been edited by its owner, so its cache is dropped
	ParserTokenizerBehavior borrowed_behavior(sql);
	grammar.GetTokenizer().TokenizeInput(borrowed_behavior);
	auto borrowed = std::move(borrowed_behavior.tokens);
	TokenIterator borrowing_iterator(borrowed);
	REQUIRE_FALSE(borrowing_iterator.GetToken(0).HasLiteralInfo(table));
	REQUIRE(borrowed[0].GetLiteralInfo(table).LiteralId() == table.Lookup("SELECT").LiteralId());
}
