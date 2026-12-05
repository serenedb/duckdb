#include "json_common.hpp"
#include "json_functions.hpp"

#include <absl/container/flat_hash_map.h>

namespace duckdb {

namespace {

class StructureTree {
public:
	void Extract(const JSONNode &document);
	void Write(JSONStringWriter &writer) const;

private:
	static constexpr idx_t NONE = DConstants::INVALID_INDEX;
	static constexpr idx_t MAX_COMPARED_FIELDS = 16;

	struct Node {
		std::string_view key;
		idx_t parent = NONE;
		LogicalTypeId type = LogicalTypeId::INVALID;
		bool incompatible = false;
		idx_t children = 0;
		idx_t first_child = NONE;
		idx_t last_child = NONE;
		idx_t next = NONE;
	};

	struct Frame {
		const JSONNode *item;
		uint32_t remaining;
		idx_t node;
		idx_t child;
	};

	void Merge(idx_t id, const JSONNode &value);
	idx_t GetOrAddField(idx_t parent, std::string_view key, idx_t expected);
	idx_t AddChild(idx_t parent, std::string_view key);
	static const char *TypeName(const Node &node);

	vector<Node> nodes;
	vector<Frame> frames;
	absl::flat_hash_map<std::pair<idx_t, std::string_view>, idx_t> wide_fields;
};

void StructureTree::Extract(const JSONNode &document) {
	nodes.clear();
	wide_fields.clear();
	nodes.emplace_back();
	Merge(0, document);
	while (!frames.empty()) {
		auto &frame = frames.back();
		const bool object = nodes[frame.node].type == LogicalTypeId::STRUCT;
		if (frame.remaining == 0 || (!object && nodes[frame.child].incompatible)) {
			frames.pop_back();
			continue;
		}
		frame.remaining--;
		auto value = frame.item;
		if (object) {
			const auto expected = frame.child == NONE ? nodes[frame.node].first_child : nodes[frame.child].next;
			frame.child = GetOrAddField(frame.node, value->GetString(), expected);
			value++;
		}
		frame.item = value->Next();
		Merge(frame.child, *value);
	}
}

void StructureTree::Merge(idx_t id, const JSONNode &value) {
	auto &node = nodes[id];
	if (node.incompatible) {
		return;
	}
	const auto type = JSONCommon::ValTypeToLogicalTypeId(value);
	if (node.type == LogicalTypeId::INVALID || node.type == LogicalTypeId::SQLNULL) {
		node.type = type;
	} else if (type != LogicalTypeId::SQLNULL && type != node.type) {
		if (!JSONCommon::IsNumeric(type) || !JSONCommon::IsNumeric(node.type)) {
			node.incompatible = true;
			return;
		}
		node.type = JSONCommon::MaxNumericType(type, node.type);
	}
	if (!value.IsContainer()) {
		return;
	}
	const bool array = type == LogicalTypeId::LIST;
	const auto element = !array ? NONE : node.first_child == NONE ? AddChild(id, std::string_view()) : node.first_child;
	if (value.size != 0) {
		frames.push_back(Frame {value.First(), value.size, id, element});
	}
}

idx_t StructureTree::GetOrAddField(idx_t parent, std::string_view key, idx_t expected) {
	if (expected != NONE && nodes[expected].key == key) {
		return expected;
	}
	if (nodes[parent].children > MAX_COMPARED_FIELDS) {
		const auto entry = wide_fields.find(std::make_pair(parent, key));
		return entry == wide_fields.end() ? AddChild(parent, key) : entry->second;
	}
	for (auto child = nodes[parent].first_child; child != NONE; child = nodes[child].next) {
		if (nodes[child].key == key) {
			return child;
		}
	}
	return AddChild(parent, key);
}

idx_t StructureTree::AddChild(idx_t parent, std::string_view key) {
	const idx_t id = nodes.size();
	nodes.emplace_back();
	nodes[id].key = key;
	nodes[id].parent = parent;
	auto &node = nodes[parent];
	if (node.first_child == NONE) {
		node.first_child = id;
	} else {
		nodes[node.last_child].next = id;
	}
	node.last_child = id;
	node.children++;
	if (node.children > MAX_COMPARED_FIELDS) {
		const bool all = node.children == MAX_COMPARED_FIELDS + 1;
		for (auto child = all ? node.first_child : id; child != NONE; child = nodes[child].next) {
			wide_fields.emplace(std::make_pair(parent, nodes[child].key), child);
		}
	}
	return id;
}

const char *StructureTree::TypeName(const Node &node) {
	if (node.incompatible) {
		return LogicalType::JSON_TYPE_NAME;
	}
	switch (node.type) {
	case LogicalTypeId::INVALID:
	case LogicalTypeId::SQLNULL:
		return JSONCommon::TYPE_STRING_NULL;
	case LogicalTypeId::STRUCT:
		return LogicalType::JSON_TYPE_NAME;
	case LogicalTypeId::BOOLEAN:
		return JSONCommon::TYPE_STRING_BOOLEAN;
	case LogicalTypeId::BIGINT:
		return JSONCommon::TYPE_STRING_BIGINT;
	case LogicalTypeId::UBIGINT:
		return JSONCommon::TYPE_STRING_UBIGINT;
	case LogicalTypeId::HUGEINT:
		return JSONCommon::TYPE_STRING_HUGEINT;
	case LogicalTypeId::DOUBLE:
		return JSONCommon::TYPE_STRING_DOUBLE;
	case LogicalTypeId::VARCHAR:
		return JSONCommon::TYPE_STRING_VARCHAR;
	default:
		throw InternalException("Unexpected type in json_structure");
	}
}

void StructureTree::Write(JSONStringWriter &writer) const {
	idx_t id = 0;
	while (true) {
		const auto &node = nodes[id];
		if (!node.incompatible && node.first_child != NONE) {
			id = node.first_child;
			if (node.type == LogicalTypeId::LIST) {
				writer.StartArray();
			} else {
				writer.StartObject();
				writer.Key(nodes[id].key);
			}
			continue;
		}
		writer.String(TypeName(node));
		while (nodes[id].next == NONE) {
			id = nodes[id].parent;
			if (id == NONE) {
				return;
			}
			if (nodes[id].type == LogicalTypeId::LIST) {
				writer.EndArray();
			} else {
				writer.EndObject();
			}
		}
		id = nodes[id].next;
		writer.Key(nodes[id].key);
	}
}

void StructureFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &lstate = JSONFunctionLocalState::ResetAndGet(state);
	StructureTree tree;
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t input) {
		tree.Extract(JSONCommon::ReadBorrowedDocument(lstate.parser, input));
		return JSONCommon::WriteTo(result, 0, lstate.writer, [&]() { tree.Write(lstate.writer); });
	});
}

ScalarFunction GetStructureFunctionInternal(const LogicalType &input_type) {
	ScalarFunction fun({}, LogicalType::JSON(), StructureFunction, nullptr, nullptr, JSONFunctionLocalState::Init);
	fun.GetSignature().AddParameter("json", input_type);
	return fun;
}

} // namespace

ScalarFunctionSet JSONFunctions::GetStructureFunction() {
	ScalarFunctionSet fun_set("json_structure");

	fun_set.AddFunction(GetStructureFunctionInternal(LogicalType::VARCHAR));
	fun_set.AddFunction(GetStructureFunctionInternal(LogicalType::JSON()));
	fun_set.SetFallible();

	return fun_set;
}

} // namespace duckdb
