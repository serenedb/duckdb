#include "catch.hpp"
#include <algorithm>
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"

#include "duckdb/main/client_config.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/storage/buffer_manager.hpp"

using namespace duckdb;

struct RegisteredTransformResult {
	idx_t value;
};

namespace duckdb {
DUCKDB_REGISTER_TRANSFORM_RESULT_TYPE("duckdb.test.RegisteredTransformResult", ::RegisteredTransformResult);
} // namespace duckdb

TEST_CASE("Transform result types use stable registered names", "[api]") {
	TypedTransformResult<RegisteredTransformResult> result({42});
	auto copied_type_name = string(TransformResultTypeName<RegisteredTransformResult>());
	auto copied_type_hash = TransformResultTypeNameHash(copied_type_name.c_str());

	// a copied name (different address, as across an extension boundary) still matches
	REQUIRE(result.GetValuePointer(copied_type_name.c_str(), copied_type_hash) == &result.value);
	REQUIRE(result.type_hash == copied_type_hash);
	REQUIRE(result.type_hash != TransformResultTypeHash<bool>());
	REQUIRE(TryGetTransformResult<RegisteredTransformResult>(result) == &result.value);
	REQUIRE(TryGetTransformResult<bool>(result) == nullptr);
}

struct TransformLifetimeState {
	idx_t active = 0;
	idx_t started = 0;
	idx_t depth = 257;
	bool throw_at_leaf = false;
	bool throw_in_factory = false;
	vector<idx_t> destroyed;
};

class NestedTestTransformProcess final : public TransformProcess {
public:
	NestedTestTransformProcess(PEGTransformer &transformer, ParseResult &input, TransformLifetimeState &lifetime)
	    : transformer(transformer), input(input.Cast<OptionalParseResult>()), lifetime(lifetime),
	      depth(++lifetime.active) {
		lifetime.started++;
	}

	~NestedTestTransformProcess() override {
		lifetime.destroyed.push_back(depth);
		lifetime.active--;
	}

	TransformStep Resume(arena_ptr<TransformResultValue> child_result) override {
		if (child_result) {
			if (depth == 1 && ++completed_children < 2) {
				return TransformStep::Child({input.GetResult()});
			}
			return TransformStep::Complete(std::move(child_result));
		}
		if (input.HasResult()) {
			return TransformStep::Child({input.GetResult()});
		}
		if (lifetime.throw_at_leaf) {
			throw InvalidInputException("Nested transform test failure");
		}
		return TransformStep::Complete(transformer.MakeResult<bool>(true));
	}

private:
	PEGTransformer &transformer;
	OptionalParseResult &input;
	TransformLifetimeState &lifetime;
	idx_t depth;
	idx_t completed_children = 0;
};

TEST_CASE("Transform stack growth preserves processes and unwinds the height", "[api]") {
	TransformLifetimeState lifetime;
	CompiledGrammarRule rule("NestedTransformTest", [&lifetime](PEGTransformer &transformer, ParseResult &input) {
		if (lifetime.throw_in_factory && lifetime.active + 1 == lifetime.depth) {
			throw InvalidInputException("Nested transform factory failure");
		}
		return transformer.MakeProcess<NestedTestTransformProcess>(transformer, input, lifetime);
	});
	vector<unique_ptr<OptionalParseResult>> nodes;
	for (idx_t i = 0; i < lifetime.depth; i++) {
		auto node = nodes.empty() ? make_uniq<OptionalParseResult>()
		                          : make_uniq<OptionalParseResult>(nodes.back().get(), optional_idx());
		node->SetRule(rule);
		nodes.push_back(std::move(node));
	}
	auto &grammar = CompiledGrammar::Base();
	auto options = ParserOptions::Builtin();
	vector<MatcherToken> tokens;
	TokenIterator iterator(tokens);
	ArenaAllocator arena(Allocator::DefaultAllocator());
	ArenaAllocator processes(Allocator::DefaultAllocator());
	PEGTransformer transformer(arena, processes, iterator, options, grammar);
	SECTION("Parents resume after two deep children") {
	}
	SECTION("A child throws while its parents wait") {
		lifetime.throw_at_leaf = true;
	}
	SECTION("A new frame's process factory throws") {
		lifetime.throw_in_factory = true;
	}
	{
		TransformStack stack(transformer);
		if (lifetime.throw_at_leaf || lifetime.throw_in_factory) {
			REQUIRE_THROWS_WITH(stack.Execute<bool>({*nodes.back()}), Catch::Contains("Nested transform"));
		} else {
			REQUIRE(stack.Execute<bool>({*nodes.back()}));
			REQUIRE(lifetime.started == 1 + 2 * (lifetime.depth - 1));
		}
	}
	REQUIRE(lifetime.active == 0);
	REQUIRE(lifetime.destroyed.size() == lifetime.started);
	REQUIRE(lifetime.destroyed.back() == 1);
	for (idx_t i = 1; i < lifetime.destroyed.size(); i++) {
		REQUIRE((lifetime.destroyed[i] == lifetime.depth || lifetime.destroyed[i] + 1 == lifetime.destroyed[i - 1]));
	}
	// Reusing the transformer also checks that an exception leaves no height behind.
	lifetime.throw_at_leaf = false;
	lifetime.throw_in_factory = false;
	TransformStack stack(transformer);
	REQUIRE(stack.Execute<bool>({*nodes.back()}));
	REQUIRE(transformer.StatementHeight() == lifetime.depth);
	REQUIRE(lifetime.active == 0);
}

struct TransformAllocationData : PrivateAllocatorData {
	idx_t current = 0;
	idx_t peak = 0;
};

static data_ptr_t TrackedAllocate(PrivateAllocatorData *data, idx_t size) {
	auto result = Allocator::DefaultAllocate(nullptr, size);
	auto &stats = data->Cast<TransformAllocationData>();
	stats.current += size;
	stats.peak = MaxValue(stats.peak, stats.current);
	return result;
}

static void TrackedFree(PrivateAllocatorData *data, data_ptr_t pointer, idx_t size) {
	data->Cast<TransformAllocationData>().current -= size;
	Allocator::DefaultFree(nullptr, pointer, size);
}

static data_ptr_t TrackedReallocate(PrivateAllocatorData *data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	auto result = Allocator::DefaultReallocate(nullptr, pointer, old_size, size);
	auto &stats = data->Cast<TransformAllocationData>();
	stats.current = stats.current - old_size + size;
	stats.peak = MaxValue(stats.peak, stats.current);
	return result;
}

struct TransformMemoryState {
	idx_t active = 0;
	idx_t started = 0;
	idx_t destroyed = 0;
	idx_t leaves = 0;
	idx_t throw_after = 0;
	bool intact = true;
	bool reentrant = false;
};

class ScratchTransformProcess final : public TransformProcess {
public:
	ScratchTransformProcess(PEGTransformer &transformer, ParseResult &input, TransformMemoryState &state)
	    : transformer(transformer), input(input.Cast<OptionalParseResult>()), state(state) {
		state.active++;
		state.started++;
		std::fill_n(scratch, sizeof(scratch), this->input.HasResult() ? 0x35 : 0x77);
	}

	~ScratchTransformProcess() override {
		auto expected = input.HasResult() ? 0x35 : 0x77;
		for (auto value : scratch) {
			state.intact = state.intact && value == expected;
		}
		state.active--;
		state.destroyed++;
	}

	TransformStep Resume(arena_ptr<TransformResultValue> child_result) override {
		if (state.reentrant && input.HasResult()) {
			for (idx_t i = 0; i < 4096; i++) {
				TransformStack nested(transformer);
				if (!nested.Execute<bool>({input.GetResult()})) {
					throw InternalException("Reentrant scratch transform returned false");
				}
			}
			return TransformStep::Complete(transformer.MakeResult<bool>(true));
		}
		if (child_result) {
			auto value = TryGetTransformResult<bool>(*child_result);
			if (!value || !*value) {
				throw InternalException("Scratch transform child result did not survive");
			}
			if (++completed_children == 4096) {
				return TransformStep::Complete(std::move(child_result));
			}
		}
		if (input.HasResult()) {
			return TransformStep::Child({input.GetResult()});
		}
		state.leaves++;
		if (state.throw_after && state.leaves == state.throw_after) {
			throw InvalidInputException("Scratch transform test failure");
		}
		return TransformStep::Complete(transformer.MakeResult<bool>(true));
	}

private:
	PEGTransformer &transformer;
	OptionalParseResult &input;
	TransformMemoryState &state;
	idx_t completed_children = 0;
	uint8_t scratch[4096];
};

static idx_t MeasureTransformScratchMemory(bool throws, bool reentrant) {
	TransformMemoryState state;
	state.reentrant = reentrant;
	CompiledGrammarRule rule("ScratchTransformTest", [&state](PEGTransformer &transformer, ParseResult &input) {
		return transformer.MakeProcess<ScratchTransformProcess>(transformer, input, state);
	});
	OptionalParseResult leaf;
	leaf.SetRule(rule);
	OptionalParseResult root(&leaf, optional_idx());
	root.SetRule(rule);
	auto &grammar = CompiledGrammar::Base();
	auto options = ParserOptions::Builtin();
	vector<MatcherToken> tokens;
	TokenIterator iterator(tokens);
	auto data = make_uniq<TransformAllocationData>();
	auto &stats = *data;
	Allocator underlying(TrackedAllocate, TrackedFree, TrackedReallocate, std::move(data));
	{
		ArenaAllocator results(underlying);
		ArenaAllocator processes(underlying);
		PEGTransformer transformer(results, processes, iterator, options, grammar);
		for (idx_t attempt = 0; attempt < 2; attempt++) {
			state.leaves = 0;
			state.throw_after = throws && attempt == 0 ? 2048 : 0;
			bool caught = false;
			try {
				TransformStack stack(transformer);
				if (!stack.Execute<bool>({root})) {
					throw InternalException("Scratch transform returned false");
				}
			} catch (std::exception &ex) {
				const ErrorData error(ex);
				if (error.Type() != ExceptionType::INVALID_INPUT ||
				    error.RawMessage() != "Scratch transform test failure") {
					throw;
				}
				caught = true;
			}
			if (caught != bool(state.throw_after) || state.active || !state.intact ||
			    state.started != state.destroyed) {
				throw InternalException("Scratch transform lifetime contract failed");
			}
		}
	}
	if (stats.current) {
		throw InternalException("Scratch transform leaked tracked arena storage");
	}
	return stats.peak;
}

TEST_CASE("Transform process storage follows live frames across siblings and reentry", "[api]") {
	bool throws = false;
	bool reentrant = false;
	SECTION("Success and reuse") {
	}
	SECTION("Exception and reuse") {
		throws = true;
	}
	SECTION("Reentrant success and reuse") {
		reentrant = true;
	}
	SECTION("Reentrant exception and reuse") {
		throws = true;
		reentrant = true;
	}
	REQUIRE(MeasureTransformScratchMemory(throws, reentrant) < 4 * 1024 * 1024);
}

TEST_CASE("Failed generated process initialization releases child buffers", "[api]") {
	static const TransformFrameOps ops {
	    "ThrowInInitializer",
	    [](PEGTransformer &, GeneratedTransformProcess &process) {
		    process.ReserveChildSlots(4096);
		    throw InvalidInputException("Generated initializer test failure");
	    },
	    [](PEGTransformer &, GeneratedTransformProcess &) -> arena_ptr<TransformResultValue> {
		    throw InternalException("Failed initializer must not reach finalization");
	    }};
	CompiledGrammarRule rule("ThrowInInitializer", [](PEGTransformer &transformer, ParseResult &input) {
		return transformer.MakeProcess<GeneratedTransformProcess>(transformer, TransformInput {input}, ops);
	});
	OptionalParseResult input;
	input.SetRule(rule);
	auto &grammar = CompiledGrammar::Base();
	auto options = ParserOptions::Builtin();
	vector<MatcherToken> tokens;
	TokenIterator iterator(tokens);
	auto data = make_uniq<TransformAllocationData>();
	auto &stats = *data;
	Allocator underlying(TrackedAllocate, TrackedFree, TrackedReallocate, std::move(data));
	{
		ArenaAllocator results(underlying);
		ArenaAllocator processes(underlying);
		PEGTransformer transformer(results, processes, iterator, options, grammar);
		for (idx_t i = 0; i < 512; i++) {
			REQUIRE_THROWS_WITH(transformer.Transform<bool>(input),
			                    Catch::Contains("Generated initializer test failure"));
		}
		REQUIRE(stats.peak < 4 * 1024 * 1024);
	}
	REQUIRE(stats.current == 0);
}

TEST_CASE("Generated list finalization validates its tree before consuming child results", "[api]") {
	static const TransformFrameOps ops {"NameListValidation", [](PEGTransformer &, GeneratedTransformProcess &) {},
	                                    PEGTransformerFactory::FinalizeNameListTrampoline};
	auto &grammar = CompiledGrammar::Base();
	auto options = ParserOptions::Builtin();
	vector<MatcherToken> tokens;
	TokenIterator iterator(tokens);
	ArenaAllocator transform_results(Allocator::DefaultAllocator());
	ArenaAllocator processes(Allocator::DefaultAllocator());
	PEGTransformer transformer(transform_results, processes, iterator, options, grammar);
#ifdef DUCKDB_CRASH_ON_ASSERT
	// Malformed trees intentionally raise InternalException, which aborts in this mode.
	constexpr idx_t shape_count = 2;
#else
	constexpr idx_t shape_count = 6;
#endif
	for (idx_t shape = 0; shape < shape_count; shape++) {
		INFO("List shape: " << shape);
		ParseResultAllocator results;
		ArenaAllocator temporary(Allocator::DefaultAllocator());
		auto children = [&](std::initializer_list<reference<ParseResult>> input) {
			arena_vector<reference<ParseResult>> collected(temporary);
			for (auto &child : input) {
				collected.push_back(child);
			}
			return results.MakeChildren(collected);
		};
		auto list = [&](std::initializer_list<reference<ParseResult>> input) -> ParseResult & {
			return *results.Make<ListParseResult>(children(input), nullptr, optional_idx());
		};
		IdentifierParseResult first("alpha", optional_idx()), second("beta", optional_idx());
		KeywordParseResult punctuation(",", optional_idx());
		OptionalParseResult absent;
		auto &pair = shape == 3 ? list({punctuation}) : list({punctuation, second});
		auto repeated_child = shape == 2 ? reference<ParseResult>(second) : reference<ParseResult>(pair);
		auto repeat = results.Make<RepeatParseResult>(children({repeated_child}), optional_idx());
		OptionalParseResult tail(repeat, optional_idx());
		auto &body = shape == 4   ? list({first})
		             : shape == 5 ? list({first, second})
		             : shape == 0 ? list({first, absent})
		                          : list({first, tail});
		auto &parens = list({punctuation, body, punctuation});
		auto &root = list({parens});
		GeneratedTransformProcess process(transformer, {root}, ops);
		process.ReserveChildSlots(2);
		process.SetChildResult(0, transformer.MakeResult<Identifier>("alpha"));
		process.SetChildResult(1, transformer.MakeResult<Identifier>("beta"));
		if (shape >= 2) {
			REQUIRE_THROWS_WITH(PEGTransformerFactory::FinalizeNameListTrampoline(transformer, process),
			                    Catch::Contains("Failed to cast parse result") ||
			                        Catch::Contains("Child index out of bounds"));
			REQUIRE(process.GetResult<Identifier>(0) == Identifier("alpha"));
			REQUIRE(process.GetResult<Identifier>(1) == Identifier("beta"));
		} else {
			auto finalized = PEGTransformerFactory::FinalizeNameListTrampoline(transformer, process);
			auto values = TryGetTransformResult<vector<string>>(*finalized);
			REQUIRE(values);
			vector<string> expected {"alpha"};
			if (shape == 1) {
				expected.push_back("beta");
			}
			REQUIRE(*values == expected);
		}
	}
}

TEST_CASE("Top-level transform arenas honor the database memory limit", "[api]") {
	idx_t transform_calls = 0;
	auto grammar = ParsedGrammar::CreateDefault();
	grammar.AddRule("ArenaMemoryStatement <- 'ARENA_MEMORY'",
	                [&transform_calls](PEGTransformer &transformer, ParseResult &) -> arena_ptr<TransformProcess> {
		                transform_calls++;
		                auto &buffer_manager = transformer.options.context->GetBufferManager();
		                transformer.GetAllocator().Allocate(buffer_manager.GetMaxMemory());
		                throw InternalException("Transform arena allocation unexpectedly exceeded the memory limit");
	                });
	grammar.AddChoice("Statement", "ArenaMemoryStatement");
	auto compiled = CompiledGrammar::Compile(grammar);

	DuckDB db(nullptr);
	Connection con(db);
	ClientConfig::GetConfig(*con.context).grammar = compiled;
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='16MB'"));
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
	const auto memory_before = buffer_manager.GetUsedMemory();
	for (idx_t attempt = 0; attempt < 2; attempt++) {
		auto result = con.Query("ARENA_MEMORY");
		REQUIRE(result->HasError());
		REQUIRE(result->GetErrorType() == ExceptionType::OUT_OF_MEMORY);
		REQUIRE(transform_calls == attempt + 1);
		REQUIRE(buffer_manager.GetUsedMemory() == memory_before);
		REQUIRE_NO_FAIL(con.Query("SELECT 42"));
	}
	Parser parser(*con.context);
	REQUIRE_THROWS_MATCHES(
	    parser.ParseQuery("ARENA_MEMORY"), std::exception,
	    ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("While parsing SQL: failed to allocate data")));
}
