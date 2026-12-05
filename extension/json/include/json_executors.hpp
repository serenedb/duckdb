//===----------------------------------------------------------------------===//
//                         DuckDB
//
// json_executors.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "json_functions.hpp"

namespace duckdb {

template <JSONPathOutput OUTPUT>
struct JSONPathResult {
	using T = typename JSONPathValue<OUTPUT>::T;
	static T Convert(const T &value) {
		return value;
	}
};

template <>
struct JSONPathResult<JSONPathOutput::TYPE> {
	using T = string_t;
	static string_t Convert(JSONValueType type) {
		return string_t(JSONTypeName(type));
	}
};

struct JSONExecutors {
public:
	template <JSONPathOutput OUTPUT>
	static void ExecutePath(DataChunk &args, ExpressionState &state, Vector &result) {
		using T = typename JSONPathResult<OUTPUT>::T;
		const auto &info = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<JSONReadFunctionData>();
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
		auto &matches = lstate.Matches<OUTPUT>();
		if (info.constant && info.tree.Wildcard()) {
			ExecuteWildcard<OUTPUT>(args, lstate, info.tree, result);
			return;
		}
		Bind<OUTPUT>(lstate, matches, result, args.size());
		if (info.constant) {
			UnaryExecutor::Execute<string_t, T>(args.data[0], result, args.size(), [&](string_t input) {
				return Match<OUTPUT>(lstate, matches, input, info.tree);
			});
			return;
		}
		unique_ptr<Vector> paths;
		if (args.data[1].GetType().id() == LogicalTypeId::VARCHAR) {
			paths = make_uniq<Vector>(Vector::Ref(args.data[1]));
		} else {
			paths = make_uniq<Vector>(LogicalTypeId::VARCHAR);
			VectorOperations::Cast(state.GetContext(), args.data[1], *paths, args.size(), true);
		}
		const bool integral = args.data[1].GetType().IsIntegral();
		LastDocument last;
		BinaryExecutor::Execute<string_t, string_t, T>(
		    args.data[0], *paths, result, args.size(), [&](string_t input, string_t path) {
			    const auto &tree = lstate.RowTree(path, integral);
			    return Match<OUTPUT>(lstate, matches, input, tree, last.Repeats(input));
		    });
	}

	static void ExecuteSubscript(DataChunk &args, ExpressionState &state, Vector &result) {
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
		auto &matches = lstate.Matches<JSONPathOutput::JSON>();
		const auto &keys = args.data[1];
		Bind<JSONPathOutput::JSON>(lstate, matches, result, args.size());
		if (keys.GetVectorType() == VectorType::CONSTANT_VECTOR && !ConstantVector::IsNull(keys)) {
			const auto &tree = lstate.MemberTree(ConstantVector::GetData<string_t>(keys)[0]);
			UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t input) {
				return Match<JSONPathOutput::JSON>(lstate, matches, input, tree);
			});
			return;
		}
		LastDocument last;
		BinaryExecutor::Execute<string_t, string_t, string_t>(
		    args.data[0], keys, result, args.size(), [&](string_t input, string_t key) {
			    const auto &tree = lstate.MemberTree(key);
			    return Match<JSONPathOutput::JSON>(lstate, matches, input, tree, last.Repeats(input));
		    });
	}

	//! A path function applied at the document root
	template <JSONPathOutput OUTPUT>
	static void ExecuteRoot(DataChunk &args, ExpressionState &state, Vector &result) {
		using T = typename JSONPathResult<OUTPUT>::T;
		static_assert(OUTPUT == JSONPathOutput::KEYS, "every document has keys, so no root row is NULL");
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
		auto &matches = lstate.Matches<OUTPUT>();
		const auto &tree = lstate.RootTree();
		Bind<OUTPUT>(lstate, matches, result, args.size());
		UnaryExecutor::Execute<string_t, T>(args.data[0], result, args.size(), [&](string_t input) {
			return Match<OUTPUT>(lstate, matches, input, tree).value();
		});
	}

	//! A path function with a list of constant paths, i.e. json_type('[1, 2, 3]', ['$[0]', '$[1]'])
	template <JSONPathOutput OUTPUT>
	static void ExecutePaths(DataChunk &args, ExpressionState &state, Vector &result) {
		using T = typename JSONPathResult<OUTPUT>::T;
		const auto &info = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<JSONReadManyFunctionData>();
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
		auto &matches = lstate.Matches<OUTPUT>();
		const idx_t num_paths = info.paths.size();
		const auto count = args.size();

		UnifiedVectorFormat input_data;
		args.data[0].ToUnifiedFormat(input_data);
		auto inputs = UnifiedVectorFormat::GetData<string_t>(input_data);

		ListVector::Reserve(result, count * num_paths);
		auto list_entries = FlatVector::GetDataMutable<list_entry_t>(result);
		auto &list_validity = FlatVector::ValidityMutable(result);
		auto &child = ListVector::GetChildMutable(result);
		auto child_data = FlatVector::GetDataMutable<T>(child);
		auto &child_validity = FlatVector::ValidityMutable(child);

		Bind<OUTPUT>(lstate, matches, child, count);
		idx_t offset = 0;
		for (idx_t i = 0; i < count; i++) {
			const auto idx = input_data.sel->get_index(i);
			if (!input_data.validity.RowIsValid(idx)) {
				list_validity.SetInvalid(i);
				continue;
			}
			Walk<OUTPUT>(lstate, matches, inputs[idx], info.tree);
			for (idx_t path = 0; path < num_paths; path++) {
				const auto value = Emit<OUTPUT>(matches, path);
				if (value.has_value()) {
					child_data[offset + path] = value.value();
				} else {
					child_validity.SetInvalid(offset + path);
				}
			}
			list_entries[i] = list_entry_t {offset, num_paths};
			offset += num_paths;
		}
		ListVector::SetListSize(result, offset);
	}

private:
	class LastDocument {
	public:
		bool Repeats(const string_t &input) {
			const char *current = input.IsInlined() ? nullptr : input.GetPointer();
			const bool repeats = current && current == data && input.GetSize() == size;
			data = current;
			size = input.GetSize();
			return repeats;
		}

	private:
		const char *data = nullptr;
		idx_t size = 0;
	};

	template <JSONPathOutput OUTPUT>
	static void Bind(JSONFunctionLocalState &lstate, JSONPathMatches<typename JSONPathValue<OUTPUT>::T> &matches,
	                 Vector &target, idx_t count) {
		if constexpr (OUTPUT == JSONPathOutput::KEYS) {
			matches.keys = &target;
			matches.key_rows = 0;
			matches.key_expected = count;
			matches.arena = lstate.results.Next(ListVector::GetChildMutable(target));
		} else if constexpr (std::is_same<typename JSONPathValue<OUTPUT>::T, string_t>::value) {
			matches.arena = lstate.results.Next(target);
		} else {
			matches.arena = lstate.arena;
		}
	}

	template <JSONPathOutput OUTPUT>
	static void Walk(JSONFunctionLocalState &lstate, JSONPathMatches<typename JSONPathValue<OUTPUT>::T> &matches,
	                 const string_t &input, const JSONPathTree &tree, bool same_document = false) {
		JSONParseError error;
		if (!lstate.parser.MatchPaths<OUTPUT>(input.GetData(), input.GetSize(), tree, matches, error, same_document)) {
			JSONCommon::ThrowParseError(input.GetData(), input.GetSize(), error);
		}
	}

	template <JSONPathOutput OUTPUT>
	static optional<typename JSONPathResult<OUTPUT>::T>
	Emit(const JSONPathMatches<typename JSONPathValue<OUTPUT>::T> &matches, idx_t path) {
		if constexpr (OUTPUT == JSONPathOutput::EXISTS) {
			return static_cast<bool>(matches.found[path]);
		} else {
			if (!matches.found[path]) {
				return nullopt;
			}
			return JSONPathResult<OUTPUT>::Convert(matches.values[path]);
		}
	}

	template <JSONPathOutput OUTPUT>
	static optional<typename JSONPathResult<OUTPUT>::T>
	Match(JSONFunctionLocalState &lstate, JSONPathMatches<typename JSONPathValue<OUTPUT>::T> &matches,
	      const string_t &input, const JSONPathTree &tree, bool same_document = false) {
		Walk<OUTPUT>(lstate, matches, input, tree, same_document);
		return Emit<OUTPUT>(matches, 0);
	}

	template <JSONPathOutput OUTPUT>
	static void ExecuteWildcard(DataChunk &args, JSONFunctionLocalState &lstate, const JSONPathTree &tree,
	                            Vector &result) {
		using T = typename JSONPathResult<OUTPUT>::T;
		auto &matches = lstate.Matches<OUTPUT>();
		Bind<OUTPUT>(lstate, matches, ListVector::GetChildMutable(result), args.size());
		UnaryExecutor::Execute<string_t, list_entry_t>(args.data[0], result, args.size(), [&](string_t input) {
			Walk<OUTPUT>(lstate, matches, input, tree);
			const auto offset = ListVector::GetListSize(result);
			const auto size = matches.item_count;
			ListVector::Reserve(result, offset + size);
			auto &child = ListVector::GetChildMutable(result);
			auto child_data = FlatVector::GetDataMutable<T>(child);
			auto &child_validity = FlatVector::ValidityMutable(child);
			for (idx_t i = 0; i < size; i++) {
				if (OUTPUT == JSONPathOutput::EXISTS || matches.valid[i]) {
					child_data[offset + i] = JSONPathResult<OUTPUT>::Convert(matches.items[i]);
				} else {
					child_validity.SetInvalid(offset + i);
				}
			}
			ListVector::SetListSize(result, offset + size);
			return list_entry_t {offset, size};
		});
	}
};

} // namespace duckdb
