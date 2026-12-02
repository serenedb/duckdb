//===----------------------------------------------------------------------===//
//                         DuckDB
//
// json_direct.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include <absl/base/optimization.h>

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/json_document.hpp"
#include "duckdb/common/json_parser_buffers.hpp"
#include "duckdb/formats/value_parsers.hpp"
#include "json_transform.hpp"
#include "simdjson.h"

#include <cmath>

namespace duckdb {

enum class JsonDirectKind : uint8_t { VALUE, STRING, TREE, STRUCT, LIST, MAP };

enum class JsonDirectFast : uint8_t { NONE, BIGINT, DOUBLE, STRING, INTEGER };

struct JsonKeyHint {
	string key;
	uint64_t words[2] = {};
	idx_t column = DConstants::INVALID_INDEX;
	uint8_t strength = 0;
};

enum class JsonKeyUse : uint8_t { TAKE, SKIP, UNKNOWN, DUPLICATE };

class JsonKeyMap {
public:
	void Add(const string &name, idx_t column);
	[[gnu::always_inline]] optional_ptr<const JsonKeyHint> Match(vector<JsonKeyHint> &hints, idx_t position,
	                                                             std::string_view key) const;
	static JsonKeyUse Use(const JsonKeyHint &hint, uint8_t *found) {
		if (hint.column == DConstants::INVALID_INDEX) {
			return JsonKeyUse::UNKNOWN;
		}
		auto &strength = found[hint.column];
		if (strength == hint.strength) {
			return JsonKeyUse::DUPLICATE;
		}
		if (strength > hint.strength) {
			return JsonKeyUse::SKIP;
		}
		strength = hint.strength;
		return JsonKeyUse::TAKE;
	}

private:
	optional_ptr<const JsonKeyHint> Learn(vector<JsonKeyHint> &hints, idx_t position, std::string_view key) const;

	unordered_map<string, idx_t> keys;
	case_insensitive_map_t<idx_t> folded_keys;
};

struct JsonDirectNode {
	JsonDirectKind kind = JsonDirectKind::TREE;
	JsonDirectFast fast = JsonDirectFast::NONE;
	optional_ptr<const ColumnIndex> column_index;
	vector<idx_t> children;
	vector<idx_t> slots;
	vector<idx_t> unprojected;
	JsonKeyMap keys;
	bool unknown_key_error = false;
	idx_t child = DConstants::INVALID_INDEX;
};

class JsonFlags {
public:
	void Resize(idx_t count) {
		storage.assign(count + 2 * ABSL_CACHELINE_SIZE, 0);
		size = count;
	}
	uint8_t *Data() {
		return storage.data() + ABSL_CACHELINE_SIZE;
	}
	idx_t Size() const {
		return size;
	}

private:
	vector<uint8_t> storage;
	idx_t size = 0;
};

struct JsonDirectNodeState {
	Vector *target = nullptr;
	data_ptr_t data = nullptr;
	ValidityMask *validity = nullptr;
	string_t *keys = nullptr;
	unique_ptr<Vector> strings;
	vector<std::string_view> raw;
	idx_t list_size = 0;
	idx_t list_capacity = 0;
	JsonFlags found;
	vector<JsonKeyHint> hints;
};

JsonDirectKind DirectKind(const LogicalType &type);
JsonDirectKind DirectKind(const LogicalType &type, const ColumnIndex &index);
JsonDirectFast DirectFast(JsonDirectKind kind, LogicalTypeId id);
bool PlainString(std::string_view content);
[[gnu::always_inline]] inline void KeyWords(std::string_view key, uint64_t words[2]) {
	memcpy(words, key.data(), 2 * sizeof(uint64_t));
	const idx_t size = key.size();
	words[0] &= size >= 8 ? ~uint64_t(0) : (uint64_t(1) << (8 * size)) - 1;
	words[1] &= size >= 16 ? ~uint64_t(0) : size <= 8 ? 0 : (uint64_t(1) << (8 * (size - 8))) - 1;
}

[[gnu::always_inline]] inline bool SameKey(const JsonKeyHint &hint, std::string_view key) {
	if (hint.key.size() != key.size()) {
		return false;
	}
	if (key.size() > 16) {
		return memcmp(hint.key.data(), key.data(), key.size()) == 0;
	}
	uint64_t words[2];
	KeyWords(key, words);
	return words[0] == hint.words[0] && words[1] == hint.words[1];
}

[[gnu::always_inline]] inline optional_ptr<const JsonKeyHint>
JsonKeyMap::Match(vector<JsonKeyHint> &hints, idx_t position, std::string_view key) const {
	if (position < hints.size()) {
		auto &hint = hints[position];
		if (hint.strength != 0 && SameKey(hint, key)) {
			return hint;
		}
	}
	return Learn(hints, position, key);
}
idx_t PlanJsonNode(vector<JsonDirectNode> &nodes, const LogicalType &type, optional_ptr<const ColumnIndex> index);

[[gnu::always_inline]] inline bool DecodeFastJson(JsonDirectFast fast, simdjson::ondemand::value &value,
                                                  data_ptr_t data, idx_t row, const char *readable_end) {
	switch (fast) {
	case JsonDirectFast::BIGINT:
		return !value.get_int64().get(reinterpret_cast<int64_t *>(data)[row]);
	case JsonDirectFast::INTEGER: {
		int64_t integer;
		if (!value.get_int64().get(integer) && integer >= NumericLimits<int32_t>::Minimum() &&
		    integer <= NumericLimits<int32_t>::Maximum()) {
			reinterpret_cast<int32_t *>(data)[row] = static_cast<int32_t>(integer);
			return true;
		}
		return false;
	}
	case JsonDirectFast::DOUBLE: {
		const auto token = value.raw_json_token();
		auto &result = reinterpret_cast<double *>(data)[row];
		if (value.get_double().get(result)) {
			return false;
		}
		if (result == 0 && std::signbit(result) &&
		    TrimJSONToken(token).find_first_of(".eE") == std::string_view::npos) {
			result = 0;
		}
		return true;
	}
	case JsonDirectFast::STRING: {
		const auto token = TrimJSONToken(value.raw_json_token());
		if (token.size() < 2 || token.front() != '"') {
			return false;
		}
		const auto content = token.substr(1, token.size() - 2);
		if (!PlainString(content)) {
			return false;
		}
		MakeString(content.data(), content.size(), readable_end, reinterpret_cast<string_t *>(data)[row]);
		return true;
	}
	default:
		return false;
	}
}

class JsonDirectDecoder {
public:
	JsonDirectDecoder(const vector<JsonDirectNode> &nodes, JSONTransformOptions &options, JSONTreeParser &parser,
	                  JSONStringWriter &writer);

	void Bind(idx_t id, Vector &vector, idx_t capacity);
	[[gnu::always_inline]] bool Decode(idx_t id, simdjson::ondemand::value &value, idx_t row) {
		switch (nodes[id].kind) {
		case JsonDirectKind::STRUCT:
			return Struct(id, value, row);
		case JsonDirectKind::LIST:
			return List(id, value, row);
		case JsonDirectKind::MAP:
			return Map(id, value, row);
		default:
			return Leaf(id, value, row);
		}
	}
	void Null(idx_t id, idx_t row);
	bool Finish(idx_t id, idx_t count, JSONTransformScratch &scratch, const char *readable_end);
	bool Value(JsonDirectKind kind, data_ptr_t data, ValidityMask &validity, Vector &strings, Vector &vector,
	           simdjson::ondemand::value &value, idx_t row);
	bool WriteJsonValues(const std::string_view *raws, idx_t count, Vector &target);
	Vector &Target(idx_t id) {
		return *states[id].target;
	}
	void Raw(idx_t id, idx_t row, std::string_view raw) {
		states[id].raw[row] = raw;
	}

public:
	bool skipped = false;
	const char *readable_end = nullptr;

private:
	void Refresh(idx_t id, idx_t from, idx_t capacity);
	bool Struct(idx_t id, simdjson::ondemand::value &value, idx_t row);
	bool List(idx_t id, simdjson::ondemand::value &value, idx_t row);
	bool Map(idx_t id, simdjson::ondemand::value &value, idx_t row);
	[[gnu::always_inline]] bool Leaf(idx_t id, simdjson::ondemand::value &value, idx_t row) {
		auto &node = nodes[id];
		auto &state = states[id];
		if (node.kind == JsonDirectKind::TREE) {
			std::string_view raw;
			if (value.raw_json().get(raw)) {
				return false;
			}
			state.raw[row] = raw;
			return true;
		}
		state.validity->SetValid(row);
		if (DecodeFastJson(node.fast, value, state.data, row, readable_end)) {
			return true;
		}
		auto &strings = state.strings ? *state.strings : *state.target;
		return Value(node.kind, state.data, *state.validity, strings, *state.target, value, row);
	}
	void Grow(idx_t id);

private:
	const vector<JsonDirectNode> &nodes;
	JSONTransformOptions &options;
	JSONTreeParser &parser;
	JSONStringWriter &writer;
	vector<JsonDirectNodeState> states;
	vector<idx_t> roots;
	vector<const JSONNode *> values;
};

} // namespace duckdb
