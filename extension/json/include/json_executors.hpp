//===----------------------------------------------------------------------===//
//                         DuckDB
//
// json_executors.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/optional.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "json_functions.hpp"

namespace duckdb {

template <class T>
using json_function_t = optional<T> (*)(const JSONNode *, JSONFunctionLocalState &, Vector &);

template <JSONPathOutput OUTPUT>
struct JSONPathEmit {
	using T = string_t;
	static constexpr idx_t CHUNK_CAPACITY = 16384;

	JSONPathEmit() = default;
	JSONPathEmit(const JSONPathEmit &) = delete;
	JSONPathEmit &operator=(const JSONPathEmit &) = delete;
	~JSONPathEmit() {
		if (writer) {
			writer->Detach();
		}
	}

	void Bind(JSONFunctionLocalState &lstate, Vector &target, idx_t) {
		auto &arena = lstate.Results(target);
		writer = &lstate.writer;
		writer->Into(char_ptr_cast(arena.Allocate(CHUNK_CAPACITY)), CHUNK_CAPACITY, &arena);
	}
	[[gnu::always_inline]] optional<T> Emit(const JSONFunctionLocalState &lstate, idx_t path) {
		if (!lstate.matches.Found(path)) {
			return nullopt;
		}
		const auto &match = lstate.matches.items[path];
		return string_t(writer->View().data() + match.offset, UnsafeNumericCast<uint32_t>(match.size));
	}

		const auto &inputs = args.data[0];
		if (info.constant) { // Constant path
			const char *ptr = info.ptr;
			const idx_t &len = info.len;
			if (info.use_steps) {
				UnaryExecutor::Execute<string_t, T>(inputs, result, [&](string_t input) -> optional<T> {
					auto val = JSONCommon::ReadPath(lstate.parser, input, info.steps);
					if (SET_NULL_IF_NOT_FOUND && !val) {
						return nullopt;
					} else {
						return fun(val, lstate, result);
					}
				});
			} else if (info.path_type == JSONCommon::JSONPathType::REGULAR) {
				UnaryExecutor::Execute<string_t, T>(inputs, result, [&](string_t input) -> optional<T> {
					auto &root = JSONCommon::ReadDocument(lstate.parser, input);
					// Use the path elements parsed at bind time when available
					auto val = info.use_elements ? JSONCommon::GetPathElements(&root, info.elements)
					                             : JSONCommon::GetUnsafe(&root, ptr, len);
					if (SET_NULL_IF_NOT_FOUND && !val) {
						return nullopt;
					} else {
						return fun(val, lstate, result);
					}
				});
			} else {
				D_ASSERT(info.path_type == JSONCommon::JSONPathType::WILDCARD);
				vector<const JSONNode *> vals;
				UnaryExecutor::Execute<string_t, list_entry_t>(inputs, result, [&](string_t input) {
					vals.clear();

					if (info.use_wildcard_steps) {
						auto val = JSONCommon::ReadPath(lstate.parser, input, info.steps);
						if (val) {
							JSONCommon::GetWildcardPath(val, info.wildcard_rest.c_str(), info.wildcard_rest.size(),
							                            vals);
						}
					} else {
						auto &root = JSONCommon::ReadDocument(lstate.parser, input);
						JSONCommon::GetWildcardPath(&root, ptr, len, vals);
					}

template <>
struct JSONPathEmit<JSONPathOutput::EXISTS> {
	using T = bool;

	void Bind(JSONFunctionLocalState &, Vector &, idx_t) {
	}
	[[gnu::always_inline]] optional<T> Emit(const JSONFunctionLocalState &lstate, idx_t path) {
		return lstate.matches.Found(path);
	}
};

template <>
struct JSONPathEmit<JSONPathOutput::LENGTH> {
	using T = uint64_t;

	void Bind(JSONFunctionLocalState &, Vector &, idx_t) {
	}
	[[gnu::always_inline]] optional<T> Emit(const JSONFunctionLocalState &lstate, idx_t path) {
		if (!lstate.matches.Found(path)) {
			return nullopt;
		}
		return static_cast<T>(lstate.matches.items[path].size);
	}
};

template <>
struct JSONPathEmit<JSONPathOutput::KEYS> {
	using T = list_entry_t;

	void Bind(JSONFunctionLocalState &lstate, Vector &target, idx_t count) {
		auto &matches = lstate.matches;
		matches.key_list = &target;
		matches.key_arena = &lstate.Results(ListVector::GetChildMutable(target));
		matches.key_rows = 0;
		matches.key_expected = count;
	}
	[[gnu::always_inline]] optional<T> Emit(const JSONFunctionLocalState &lstate, idx_t path) {
		if (!lstate.matches.Found(path)) {
			return nullopt;
		}
		const auto &match = lstate.matches.items[path];
		return list_entry_t {match.offset, match.size};
	}
};

struct JSONExecutors {
public:
	//! A path function: a constant path's trie is built at bind time, a path from a column is read per row
	template <JSONPathOutput OUTPUT>
	static void ExecutePath(DataChunk &args, ExpressionState &state, Vector &result,
	                        const json_function_t<typename JSONPathEmit<OUTPUT>::T> wildcard) {
		using T = typename JSONPathEmit<OUTPUT>::T;
		const auto &info = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<JSONReadFunctionData>();
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
		if (info.constant && info.path_type == JSONCommon::JSONPathType::WILDCARD) {
			ExecuteWildcard<T>(args, lstate, info, result, wildcard);
			return;
		}
		JSONPathEmit<OUTPUT> emit;
		emit.Bind(lstate, result, args.size());
		if (info.constant) {
			Strict(lstate, [&](auto validate) {
				UnaryExecutor::Execute<string_t, T>(args.data[0], result, args.size(), [&](string_t input) {
					return Match<OUTPUT, decltype(validate)::value>(lstate, emit, input, info.trie);
				});
			});
			return;
		}
		unique_ptr<Vector> paths;
		if (args.data[1].GetType().id() == LogicalTypeId::VARCHAR) {
			paths = make_uniq<Vector>(Vector::Ref(args.data[1]));
		} else {
			paths = make_uniq<Vector>(LogicalTypeId::VARCHAR);
			VectorOperations::DefaultCast(args.data[1], *paths, args.size(), true);
		}
		const bool integral = args.data[1].GetType().IsIntegral();
		Strict(lstate, [&](auto validate) {
			BinaryExecutor::Execute<string_t, string_t, T>(args.data[0], *paths, result, args.size(),
			                                               [&](string_t input, string_t path) {
				                                               return Match<OUTPUT, decltype(validate)::value>(
				                                                   lstate, emit, input, lstate.RowTrie(path, integral));
			                                               });
		});
	}

	//! A path function applied at the document root
	template <JSONPathOutput OUTPUT>
	static void ExecuteRoot(DataChunk &args, ExpressionState &state, Vector &result) {
		using T = typename JSONPathEmit<OUTPUT>::T;
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
		const auto &trie = lstate.RootTrie();
		JSONPathEmit<OUTPUT> emit;
		emit.Bind(lstate, result, args.size());
		static_assert(OUTPUT == JSONPathOutput::KEYS, "every document has keys, so no root row is NULL");
		Strict(lstate, [&](auto validate) {
			UnaryExecutor::Execute<string_t, T>(args.data[0], result, args.size(), [&](string_t input) {
				return Match<OUTPUT, decltype(validate)::value>(lstate, emit, input, trie).value();
			});
		});
	}

	//! A path function with a list of constant paths, i.e. json_type('[1, 2, 3]', ['$[0]', '$[1]'])
	template <JSONPathOutput OUTPUT>
	static void ExecutePaths(DataChunk &args, ExpressionState &state, Vector &result) {
		using T = typename JSONPathEmit<OUTPUT>::T;
		const auto &info = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<JSONReadManyFunctionData>();
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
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

		JSONPathEmit<OUTPUT> emit;
		emit.Bind(lstate, child, count);
		idx_t offset = 0;
		const JSONNode *val;
		vector<const JSONNode *> vals(info.use_steps ? num_paths : 0);
		JSONParseError error;
		for (idx_t i = 0; i < count; i++) {
			auto idx = input_data.sel->get_index(i);
			if (!input_data.validity.RowIsValid(idx)) {
				list_validity.SetInvalid(i);
				continue;
			}

			const JSONNode *root = nullptr;
			if (info.use_steps) {
				const auto &input = inputs[idx];
				if (!lstate.parser.ParsePaths(input.GetData(), input.GetSize(), info.steps.data(), num_paths,
				                              vals.data(), error)) {
					JSONCommon::ThrowParseError(input.GetData(), input.GetSize(), error);
				}
			} else {
				root = &JSONCommon::ReadDocument(lstate.parser, inputs[idx]);
			}
			for (idx_t path_i = 0; path_i < num_paths; path_i++) {
				auto child_idx = offset + path_i;
				if (info.use_steps) {
					val = vals[path_i];
				} else {
					val = info.use_elements[path_i] ? JSONCommon::GetPathElements(root, info.elements[path_i])
					                                : JSONCommon::GetUnsafe(root, info.ptrs[path_i], info.lens[path_i]);
				}
				Walk<OUTPUT, decltype(validate)::value>(lstate, inputs[idx], info.trie);
				for (idx_t path = 0; path < num_paths; path++) {
					const auto value = emit.Emit(lstate, path);
					if (value.has_value()) {
						child_data[offset + path] = value.value();
					} else {
						child_validity.SetInvalid(offset + path);
					}
				}
				list_entries[i] = list_entry_t {offset, num_paths};
				offset += num_paths;
			}
		});
		ListVector::SetListSize(result, offset);
	}

	//! Single-argument JSON read function over the whole document, i.e. json_structure('[1, 2, 3]')
	template <class T>
	static void UnaryExecute(DataChunk &args, ExpressionState &state, Vector &result, const json_function_t<T> fun) {
		auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
		UnaryExecutor::Execute<string_t, T>(args.data[0], result, [&](string_t input) -> optional<T> {
			auto &root = JSONCommon::ReadBorrowedDocument(lstate.parser, input);
			return fun(&root, lstate, result);
		});
	}

private:
	template <class RUN>
	static void Strict(const JSONFunctionLocalState &lstate, RUN &&run) {
		if (HasFlag(lstate.parser.Flags(), JSONReadFlags::VALIDATE_PATHS)) {
			run(std::true_type());
		} else {
			run(std::false_type());
		}
	}

	template <JSONPathOutput OUTPUT, bool VALIDATE>
	static void Walk(JSONFunctionLocalState &lstate, const string_t &input, const JSONPathTrie &trie) {
		JSONParseError error;
		if (!lstate.parser.MatchPaths<OUTPUT, VALIDATE>(input.GetData(), input.GetSize(), trie, lstate.walk,
		                                                lstate.writer, lstate.matches, error)) {
			JSONCommon::ThrowParseError(input.GetData(), input.GetSize(), error);
		}
	}

	template <JSONPathOutput OUTPUT, bool VALIDATE>
	static optional<typename JSONPathEmit<OUTPUT>::T> Match(JSONFunctionLocalState &lstate, JSONPathEmit<OUTPUT> &emit,
	                                                        const string_t &input, const JSONPathTrie &trie) {
		Walk<OUTPUT, VALIDATE>(lstate, input, trie);
		return emit.Emit(lstate, 0);
	}

	template <class T>
	static void ExecuteWildcard(DataChunk &args, JSONFunctionLocalState &lstate, const JSONReadFunctionData &info,
	                            Vector &result, const json_function_t<T> fun) {
		vector<const JSONNode *> vals;
		UnaryExecutor::Execute<string_t, list_entry_t>(args.data[0], result, args.size(), [&](string_t input) {
			vals.clear();
			auto &root = JSONCommon::ReadBorrowedDocument(lstate.parser, input);
			JSONCommon::GetWildcardPath(&root, info.parsed.elements, 0, vals);
			const auto current_size = ListVector::GetListSize(result);
			const auto new_size = current_size + vals.size();
			if (ListVector::GetListCapacity(result) < new_size) {
				ListVector::Reserve(result, new_size);
			}
			auto &child = ListVector::GetChildMutable(result);
			auto child_data = FlatVector::GetDataMutable<T>(child);
			auto &child_validity = FlatVector::ValidityMutable(child);
			for (idx_t i = 0; i < vals.size(); i++) {
				auto value = fun(vals[i], lstate, child);
				if (value.has_value()) {
					child_data[current_size + i] = value.value();
				} else {
					child_validity.SetInvalid(current_size + i);
				}
			}
			ListVector::SetListSize(result, new_size);
			return list_entry_t {current_size, vals.size()};
		});
	}
};

} // namespace duckdb
