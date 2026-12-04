//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/json_raw_reader.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/json_document.hpp"
#include "duckdb/common/json_parser_buffers.hpp"
#include "duckdb/common/read_within_page.hpp"
#include "duckdb/common/string_util.hpp"
#include "simdjson.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace duckdb {

//! [json] padded for simdjson: in place where the padding stays in its memory page, otherwise copied into [buffer]
//! with zeroed padding
inline simdjson::padded_string_view PadJSON(std::string_view json, std::string &buffer) {
	if (JSONPaddingReadable(json.data(), json.size())) {
		return simdjson::padded_string_view(json.data(), json.size(), json.size() + JSONTreeParser::PADDING);
	}
	buffer.resize_and_overwrite(json.size() + JSONTreeParser::PADDING, [&](char *out, size_t size) {
		CopyPaddedJSON(out, json.data(), json.size());
		return size;
	});
	return simdjson::padded_string_view(buffer.data(), json.size(), buffer.size());
}

enum class JSONNumberKind : uint8_t { SIGNED, UNSIGNED, DOUBLE, RAW };

enum class JSONNumberRaw : uint8_t { NEVER, UNCHECKED, CHECKED };

struct JSONNumber {
	JSONNumberKind kind;
	union {
		int64_t signed_integer;
		uint64_t unsigned_integer;
		double real;
	};
};

simdjson::error_code ReadJSONNumber(simdjson::ondemand::value &value, std::string_view token, JSONReadFlags flags,
                                    JSONNumberRaw raw, JSONNumber &result);

simdjson::error_code WriteJSONValue(simdjson::ondemand::value &value, JSONStringWriter &writer, const char *input,
                                    const char *input_end, bool past);

//! The first member of [object] whose name, unescaped, is [key]; [escaped] tells that [key] holds a backslash, which a
//! member name only matches through its escapes
simdjson::error_code FindJSONMember(simdjson::ondemand::object &object, std::string_view key, bool escaped,
                                    simdjson::ondemand::value &value, bool &found);

class JSONMemberKey {
public:
	explicit JSONMemberKey(simdjson::ondemand::field &field_p) : field(field_p), raw(field_p.escaped_key()) {
	}

	std::string_view Raw() const {
		return raw;
	}

	[[gnu::always_inline]] simdjson::error_code Equals(std::string_view key, bool escaped, bool &equal) {
		if (raw.size() == key.size()) {
			equal = !escaped && (key.empty() || raw[0] == key[0]) && raw == key;
			return simdjson::SUCCESS;
		}
		equal = false;
		if (raw.size() < key.size()) {
			return simdjson::SUCCESS;
		}
		return EqualsEscaped(key, equal);
	}

	[[gnu::noinline]] simdjson::error_code EqualsEscaped(std::string_view key, bool &equal) {
		if (state == State::UNKNOWN) {
			state = memchr(raw.data(), '\\', raw.size()) ? State::ESCAPED : State::PLAIN;
			if (state == State::ESCAPED) {
				if (auto error = field.unescaped_key().get(unescaped)) {
					return error;
				}
			}
		}
		equal = state == State::ESCAPED && unescaped == key;
		return simdjson::SUCCESS;
	}

private:
	enum class State : uint8_t { UNKNOWN, PLAIN, ESCAPED };

	simdjson::ondemand::field &field;
	std::string_view raw;
	std::string_view unescaped;
	State state = State::UNKNOWN;
};

inline bool JSONPlainString(simdjson::ondemand::value &value, std::string_view &content) {
	const auto token = TrimJSONToken(value.raw_json_token());
	if (token.size() < 2 || token.front() != '"') {
		return false;
	}
	content = token.substr(1, token.size() - 2);
	return !JSON_ESCAPED_BYTES.In(content);
}

inline bool JSONCanonicalInteger(std::string_view token) {
	constexpr idx_t MAX_DIGITS = 18;
	const idx_t sign = !token.empty() && token[0] == '-';
	const idx_t digits = token.size() - sign;
	if (digits == 0 || digits > MAX_DIGITS || (token[sign] == '0' && token.size() != 1)) {
		return false;
	}
	for (idx_t i = sign; i < token.size(); i++) {
		if (!StringUtil::CharacterIsDigit(token[i])) {
			return false;
		}
	}
	return true;
}

enum class JSONPathResolution : uint8_t { MISSING, UNKNOWN };

struct JSONPathTrieNode {
	JSONPathStep step {};
	bool fold = false;
	bool reverse = false;
	vector<idx_t> children;
	vector<idx_t> key_children;
	vector<uint32_t> key_table;
	idx_t min_key_size = 0;
	uint64_t key_word = 0;
	vector<idx_t> index_children;
	vector<idx_t> paths;
	vector<idx_t> below;
	idx_t max_index = 0;
};

struct JSONPathTrieState {
	void Prepare(idx_t nodes) {
		if (taken.size() < nodes) {
			taken.resize(nodes);
			matched.resize(nodes);
			exact.resize(nodes);
			folded.resize(nodes);
		}
	}

	vector<idx_t> taken;
	vector<idx_t> matched;
	vector<uint32_t> exact;
	vector<uint32_t> folded;
	idx_t generation = 0;
	idx_t row = 0;
	idx_t pass = 0;
	idx_t captured = 0;
	bool rewalk = false;
};

class JSONPathTrie {
public:
	JSONPathTrie() {
		Clear();
	}

	void Clear();
	bool Add(const vector<JSONPathStep> &steps, bool fold, idx_t path);
	void Finish();
	idx_t Size() const {
		return size;
	}
	idx_t PathCount() const {
		return count;
	}
	const JSONPathTrieNode &Root() const {
		return nodes[0];
	}

	template <class POLICY>
	simdjson::error_code Walk(simdjson::ondemand::document &document, POLICY &policy, JSONPathTrieState &state) const;

	static constexpr idx_t SHORT_KEY = sizeof(uint64_t);
	static constexpr idx_t LINEAR_KEYS = 4;

	[[gnu::always_inline]] static uint64_t KeyMask(idx_t size) {
		return size >= SHORT_KEY ? ~uint64_t(0) : (uint64_t(1) << (size * 8)) - 1;
	}
	[[gnu::always_inline]] static uint64_t KeyHash(idx_t size, uint64_t word) {
		return (word ^ (static_cast<uint64_t>(size) << 56)) * 0x9E3779B97F4A7C15ULL;
	}
	[[gnu::always_inline]] static bool KeyEquals(std::string_view raw, uint64_t word, const JSONPathTrieNode &child) {
		const auto &key = child.step.key;
		return raw.size() == key.size() && word == child.key_word && !child.step.escaped &&
		       (key.size() <= SHORT_KEY ||
		        memcmp(raw.data() + SHORT_KEY, key.data() + SHORT_KEY, key.size() - SHORT_KEY) == 0);
	}

private:
	idx_t NewNode(const JSONPathStep &step, bool fold);

	template <class POLICY>
	simdjson::error_code Value(simdjson::ondemand::value &value, idx_t id, POLICY &policy,
	                           JSONPathTrieState &state) const;
	template <class POLICY, class VALUE>
	simdjson::error_code Descend(VALUE &value, idx_t id, simdjson::ondemand::json_type type, POLICY &policy,
	                             JSONPathTrieState &state) const;
	template <class POLICY, class VALUE>
	simdjson::error_code Members(VALUE &value, idx_t id, POLICY &policy, JSONPathTrieState &state) const;
	template <class POLICY, class VALUE>
	simdjson::error_code Elements(VALUE &value, idx_t id, POLICY &policy, JSONPathTrieState &state) const;

	vector<JSONPathTrieNode> nodes;
	idx_t size = 0;
	idx_t count = 0;
};

template <class POLICY>
simdjson::error_code JSONPathTrie::Walk(simdjson::ondemand::document &document, POLICY &policy,
                                        JSONPathTrieState &state) const {
	state.Prepare(size);
	state.row = ++state.generation;
	state.captured = 0;
	const auto &root = nodes[0];
	if constexpr (!POLICY::EXHAUSTIVE) {
		if (!root.paths.empty()) {
			if (auto error = policy.Capture(document, root)) {
				return error;
			}
			state.captured += root.paths.size();
			if (root.children.empty()) {
				return policy.Finish(document);
			}
			document.rewind();
		}
	}
	do {
		state.rewalk = false;
		state.pass = ++state.generation;
		simdjson::ondemand::json_type type;
		if (auto error = document.type().get(type)) {
			return error;
		}
		if (auto error = Descend(document, 0, type, policy, state)) {
			return error;
		}
		if (state.rewalk) {
			document.rewind();
		}
	} while (state.rewalk && (POLICY::VALIDATE || state.captured < count));
	if constexpr (POLICY::VALIDATE) {
		return policy.Finish(document);
	}
	return simdjson::SUCCESS;
}

template <class POLICY>
simdjson::error_code JSONPathTrie::Value(simdjson::ondemand::value &value, idx_t id, POLICY &policy,
                                         JSONPathTrieState &state) const {
	const auto &node = nodes[id];
	simdjson::ondemand::json_type type;
	if (auto error = value.type().get(type)) {
		return error;
	}
	bool consumed = false;
	if (!node.paths.empty() && (POLICY::EXHAUSTIVE || state.taken[id] != state.row)) {
		if (auto error = policy.Capture(value, type, node, consumed)) {
			return error;
		}
		if constexpr (!POLICY::EXHAUSTIVE) {
			state.taken[id] = state.row;
			state.captured += node.paths.size();
		}
	}
	if (node.children.empty()) {
		return simdjson::SUCCESS;
	}
	if constexpr (!POLICY::EXHAUSTIVE) {
		if (!POLICY::VALIDATE && state.captured == count) {
			return simdjson::SUCCESS;
		}
		if (consumed) {
			state.rewalk = true;
			return simdjson::SUCCESS;
		}
	}
	return Descend(value, id, type, policy, state);
}

template <class POLICY, class VALUE>
simdjson::error_code JSONPathTrie::Descend(VALUE &value, idx_t id, simdjson::ondemand::json_type type, POLICY &policy,
                                           JSONPathTrieState &state) const {
	const auto &node = nodes[id];
	if (type == simdjson::ondemand::json_type::object && !node.key_children.empty()) {
		return Members(value, id, policy, state);
	}
	if (type == simdjson::ondemand::json_type::array && !node.index_children.empty()) {
		return Elements(value, id, policy, state);
	}
	if constexpr (POLICY::VALIDATE) {
		return policy.Skip(value);
	}
	if constexpr (POLICY::EXHAUSTIVE) {
		for (const auto child : node.children) {
			const bool unknown = type != simdjson::ondemand::json_type::null &&
			                     (nodes[child].fold || type == simdjson::ondemand::json_type::unknown);
			policy.Resolve(nodes[child], unknown ? JSONPathResolution::UNKNOWN : JSONPathResolution::MISSING);
		}
	}
	return simdjson::SUCCESS;
}

template <class POLICY, class VALUE>
simdjson::error_code JSONPathTrie::Members(VALUE &value, idx_t id, POLICY &policy, JSONPathTrieState &state) const {
	const auto &node = nodes[id];
	simdjson::ondemand::object object;
	if (auto error = value.get_object().get(object)) {
		return error;
	}
	if constexpr (POLICY::EXHAUSTIVE) {
		for (const auto child : node.children) {
			state.exact[child] = 0;
			state.folded[child] = 0;
		}
	}
	[[maybe_unused]] idx_t open = node.key_children.size();
	for (auto member : object) {
		simdjson::ondemand::field field;
		if (auto error = std::move(member).get(field)) {
			return error;
		}
		JSONMemberKey name(field);
		const auto raw = name.Raw();
		if constexpr (POLICY::EXHAUSTIVE) {
			if (memchr(raw.data(), '\\', raw.size())) {
				for (const auto child : node.children) {
					policy.Resolve(nodes[child], JSONPathResolution::UNKNOWN);
				}
				return simdjson::SUCCESS;
			}
			for (const auto child : node.key_children) {
				const auto &key = nodes[child].step.key;
				const bool is_exact = raw == key;
				const bool is_folded = !is_exact && nodes[child].fold && StringUtil::CIEquals(raw, key);
				const bool read = is_exact ? state.exact[child]++ == 0
				                           : is_folded && state.folded[child]++ == 0 && state.exact[child] == 0;
				if (read) {
					if (auto error = Value(field.value(), child, policy, state)) {
						return error;
					}
				}
			}
		} else {
			[[maybe_unused]] bool read = false;
			if constexpr (POLICY::VALIDATE) {
				if (std::find(raw.begin(), raw.end(), '\\') != raw.end()) {
					bool unused;
					if (auto error = name.EqualsEscaped(std::string_view(), unused)) {
						return error;
					}
				}
			}
			idx_t found = DConstants::INVALID_INDEX;
			uint64_t word;
			memcpy(&word, raw.data(), sizeof(word));
			word &= KeyMask(raw.size());
			if (node.key_table.empty()) {
				for (const auto child : node.key_children) {
					if (state.matched[child] != state.pass && KeyEquals(raw, word, nodes[child])) {
						found = child;
						break;
					}
				}
			} else {
				const idx_t mask = node.key_table.size() - 1;
				for (idx_t slot = KeyHash(raw.size(), word) >> 32 & mask; node.key_table[slot];
				     slot = (slot + 1) & mask) {
					const auto child = node.key_children[node.key_table[slot] - 1];
					if (state.matched[child] != state.pass && KeyEquals(raw, word, nodes[child])) {
						found = child;
						break;
					}
				}
			}
			if (found == DConstants::INVALID_INDEX && raw.size() > node.min_key_size) {
				for (const auto child : node.key_children) {
					const auto &step = nodes[child].step;
					if (state.matched[child] == state.pass || raw.size() <= step.key.size()) {
						continue;
					}
					bool equal;
					if (auto error = name.EqualsEscaped(step.key, equal)) {
						return error;
					}
					if (equal) {
						found = child;
						break;
					}
				}
			}
			if (found != DConstants::INVALID_INDEX) {
				state.matched[found] = state.pass;
				read = true;
				if (auto error = Value(field.value(), found, policy, state)) {
					return error;
				}
				if (!POLICY::VALIDATE && state.captured == count) {
					return simdjson::SUCCESS;
				}
				open--;
			}
			if constexpr (POLICY::VALIDATE) {
				if (!read) {
					if (auto error = policy.Skip(field.value())) {
						return error;
					}
				}
			} else if (open == 0) {
				break;
			}
		}
	}
	if constexpr (POLICY::EXHAUSTIVE) {
		for (const auto child : node.children) {
			if (state.exact[child] > 1 || (state.exact[child] == 0 && state.folded[child] > 1)) {
				policy.Resolve(nodes[child], JSONPathResolution::UNKNOWN);
			} else if (state.exact[child] == 0 && state.folded[child] == 0) {
				policy.Resolve(nodes[child], JSONPathResolution::MISSING);
			}
		}
	}
	return simdjson::SUCCESS;
}

template <class POLICY, class VALUE>
simdjson::error_code JSONPathTrie::Elements(VALUE &value, idx_t id, POLICY &policy, JSONPathTrieState &state) const {
	const auto &node = nodes[id];
	simdjson::ondemand::array array;
	if (auto error = value.get_array().get(array)) {
		return error;
	}
	idx_t length = 0;
	if (node.reverse) {
		size_t elements;
		if (auto error = array.count_elements().get(elements)) {
			return error;
		}
		length = elements;
	}
	const idx_t last = node.reverse ? length : node.max_index;
	idx_t index = 0;
	idx_t open = node.index_children.size();
	for (auto element : array) {
		if (!POLICY::VALIDATE && index > last) {
			break;
		}
		[[maybe_unused]] bool read = false;
		for (const auto child : node.index_children) {
			const auto &step = nodes[child].step;
			const idx_t target = !step.reverse || step.index == 0 ? step.index : length - step.index;
			if (target != index || (step.reverse && step.index > length) || state.matched[child] == state.pass) {
				continue;
			}
			state.matched[child] = state.pass;
			read = true;
			simdjson::ondemand::value child_value;
			if (auto error = std::move(element).get(child_value)) {
				return error;
			}
			if (auto error = Value(child_value, child, policy, state)) {
				return error;
			}
			if (!POLICY::VALIDATE && state.captured == count) {
				return simdjson::SUCCESS;
			}
			open--;
			break;
		}
		if constexpr (POLICY::VALIDATE) {
			if (!read) {
				simdjson::ondemand::value skipped;
				if (auto error = std::move(element).get(skipped)) {
					return error;
				}
				if (auto error = policy.Skip(skipped)) {
					return error;
				}
			}
		} else if (open == 0) {
			break;
		}
		index++;
	}
	return simdjson::SUCCESS;
}

//! A JSON text read for functions that return parts of it as they were written. A read that fails is retried once,
//! on a copy without trailing commas where the text has any, and the slices it returns map back to the original text
class JSONRawReader {
public:
	template <class READ>
	decltype(auto) Read(std::string_view json, READ &&read) {
		Open(json);
		try {
			return read();
		} catch (...) {
			Relax();
		}
		return read();
	}

	simdjson::simdjson_result<simdjson::ondemand::document> Iterate() {
		return parser.iterate(padded);
	}

	//! Whether the current read is the retry without trailing commas
	bool Retried() const {
		return retried;
	}

	//! The original text of a slice of the document
	std::string_view Original(std::string_view view) const {
		if (commas.empty()) {
			return view;
		}
		return input.substr(Offset(view), view.size());
	}

	//! The original text of a scalar token, which ends before a trailing comma the retry removed
	std::string_view Token(std::string_view token) const {
		if (commas.empty()) {
			return token;
		}
		const auto offset = Offset(token);
		auto end = offset + token.size();
		const auto comma = std::lower_bound(commas.begin(), commas.end(), offset);
		if (comma != commas.end() && *comma < end) {
			end = *comma;
		}
		return input.substr(offset, end - offset);
	}

private:
	void Open(std::string_view json) {
		input = json;
		commas.clear();
		retried = false;
		padded = PadJSON(json, buffer);
	}

	void Relax() {
		retried = true;
		if (PadWithoutJSONTrailingCommas(input, buffer, commas)) {
			padded = simdjson::padded_string_view(buffer.data(), input.size(), buffer.size());
		}
	}

	idx_t Offset(std::string_view view) const {
		return static_cast<idx_t>(view.data() - padded.data());
	}

	simdjson::ondemand::parser parser;
	std::string buffer;
	std::string_view input;
	simdjson::padded_string_view padded;
	vector<idx_t> commas;
	bool retried = false;
};

} // namespace duckdb
