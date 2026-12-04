#include "json_direct.hpp"
#include "json_common.hpp"
#include "json_geojson.hpp"
#include "json_scalar.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/operator/decimal_cast_operators.hpp"
#include "duckdb/common/operator/string_cast.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/swar.hpp"
#include "duckdb/common/text_parse.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/common/vector/array_vector.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/map_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/union_vector.hpp"
#include "duckdb/formats/json_ranges.hpp"
#include "duckdb/formats/value_parsers.hpp"

#include <cmath>

namespace duckdb {

namespace ondemand = simdjson::ondemand;

namespace {

void InvalidateRows(ValidityMask &validity, idx_t from, idx_t capacity) {
	const idx_t aligned = MinValue(AlignValue<idx_t, ValidityMask::BITS_PER_VALUE>(from), capacity);
	for (idx_t row = from; row < aligned; row++) {
		validity.SetInvalid(row);
	}
	if (aligned < capacity) {
		validity.SetRangeInvalid(capacity, aligned / ValidityMask::BITS_PER_VALUE, ValidityMask::EntryCount(capacity));
	}
}

JsonDirectFast DirectFast(JsonDirectKind kind, LogicalTypeId id) {
	if (kind == JsonDirectKind::STRING || (kind == JsonDirectKind::VALUE && id == LogicalTypeId::VARCHAR)) {
		return JsonDirectFast::STRING;
	}
	if (kind == JsonDirectKind::VALUE && id == LogicalTypeId::BIGINT) {
		return JsonDirectFast::BIGINT;
	}
	if (kind == JsonDirectKind::VALUE && id == LogicalTypeId::INTEGER) {
		return JsonDirectFast::INTEGER;
	}
	if (kind == JsonDirectKind::VALUE && id == LogicalTypeId::DOUBLE) {
		return JsonDirectFast::DOUBLE;
	}
	return JsonDirectFast::NONE;
}

void DropReferences(vector<JsonDirectNode> &nodes, idx_t id) {
	if (nodes[id].fast == JsonDirectFast::STRING) {
		nodes[id].fast = JsonDirectFast::NONE;
	}
	const auto children = nodes[id].children;
	for (auto child : children) {
		DropReferences(nodes, child);
	}
	if (nodes[id].child != DConstants::INVALID_INDEX) {
		DropReferences(nodes, nodes[id].child);
	}
	if (nodes[id].key != DConstants::INVALID_INDEX) {
		DropReferences(nodes, nodes[id].key);
	}
}

idx_t RowOfElement(const list_entry_t *entries, const ValidityMask &validity, idx_t count, idx_t element) {
	for (idx_t row = 0; row < count; row++) {
		if (validity.RowIsValid(row) && element < entries[row].offset + entries[row].length) {
			return row;
		}
	}
	return 0;
}

string JsonStringText(const string_t &text) {
	JSONStringWriter writer(JSONCommon::WRITE_FLAG);
	writer.String(std::string_view(text.GetData(), text.GetSize()));
	const auto view = writer.View();
	if (view.size() > 50) {
		return string(view.substr(0, 50)) + "...";
	}
	return string(view);
}

} // namespace

string JsonObjectErrorMessage(JsonObjectError error, const string &object, std::string_view key) {
	switch (error) {
	case JsonObjectError::UNKNOWN:
		return StringUtil::Format("Object %s has unknown key \"%s\"", object, string(key));
	case JsonObjectError::DUPLICATE:
		return StringUtil::Format("Object %s has duplicate key \"%s\"", object, string(key));
	default:
		return StringUtil::Format("Object %s does not have key \"%s\"", object, string(key));
	}
}

bool PlainString(std::string_view content) {
	const char *bytes = content.data();
	idx_t remaining = content.size();
	while (true) {
		uint64_t word;
		memcpy(&word, bytes, sizeof(word));
		const uint64_t found =
		    SwarWord::MaybeZeroBytes(word ^ SwarWord::Repeat('\\')) | SwarWord::MaybeBelow(word, 0x20);
		if (remaining <= sizeof(word)) {
			return (found & (remaining == sizeof(word) ? ~uint64_t(0) : (uint64_t(1) << (8 * remaining)) - 1)) == 0;
		}
		if (found) {
			return false;
		}
		bytes += sizeof(word);
		remaining -= sizeof(word);
	}
}

void JsonKeyMap::Add(const string &name, idx_t column) {
	keys.emplace(name, column);
	folded_keys.emplace(name, column);
}

void JsonKeyMap::Classify(std::string_view key, JsonKeyHint &hint) const {
	hint.column = DConstants::INVALID_INDEX;
	hint.strength = 3;
	auto exact = keys.find(key);
	if (exact != keys.end()) {
		hint.column = exact->second;
		hint.strength = 2;
		return;
	}
	auto folded = folded_keys.find(key);
	if (folded != folded_keys.end()) {
		hint.column = folded->second;
		hint.strength = 1;
	}
}

optional_ptr<const JsonKeyHint> JsonKeyMap::Learn(vector<JsonKeyHint> &hints, idx_t position,
                                                  std::string_view key) const {
	if (position == hints.size()) {
		hints.emplace_back();
	}
	auto &hint = hints[position];
	if (memchr(key.data(), '\\', key.size())) {
		return nullptr;
	}
	hint.key.assign(key.data(), key.size());
	hint.size = key.size();
	KeyWords(key, hint.words);
	Classify(key, hint);
	return hint;
}

const JsonKeyHint &JsonKeyMap::Find(std::string_view key, JsonKeyHint &hint) const {
	Classify(key, hint);
	return hint;
}

idx_t PlanJsonNode(vector<JsonDirectNode> &nodes, const LogicalType &type, optional_ptr<const ColumnIndex> index,
                   const JsonPlanOptions &plan) {
	if (index && index->ChildIndexCount() == 0) {
		index = nullptr;
	}
	JsonDirectNode node;
	const auto id = type.id();
	if (JSONTransform::UsesDateFormats(type, plan.date_format_map)) {
		node.kind = JsonDirectKind::STRING;
	} else if (type.IsJSONType()) {
		node.kind = JsonDirectKind::JSON;
	} else if (plan.rendering && id != LogicalTypeId::VARCHAR && !type.IsNested()) {
		node.kind = JsonDirectKind::TEXT;
	} else if (type.HasAlias()) {
		node.kind = JsonDirectKind::ALIAS;
		node.child = PlanJsonNode(nodes, type.WithAlias(""), nullptr, plan);
		DropReferences(nodes, node.child);
	} else if (JSONTransform::ParsesFromString(type)) {
		node.kind = JsonDirectKind::STRING;
	} else {
		switch (id) {
		case LogicalTypeId::SQLNULL:
			node.kind = JsonDirectKind::NULL_VALUE;
			break;
		case LogicalTypeId::BOOLEAN:
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::UTINYINT:
		case LogicalTypeId::USMALLINT:
		case LogicalTypeId::UINTEGER:
		case LogicalTypeId::UBIGINT:
		case LogicalTypeId::HUGEINT:
		case LogicalTypeId::UHUGEINT:
		case LogicalTypeId::FLOAT:
		case LogicalTypeId::DOUBLE:
		case LogicalTypeId::DECIMAL:
		case LogicalTypeId::VARCHAR:
		case LogicalTypeId::BLOB:
			node.kind = JsonDirectKind::VALUE;
			break;
		case LogicalTypeId::GEOMETRY:
			node.kind = JsonDirectKind::GEOMETRY;
			break;
		case LogicalTypeId::BIGNUM:
			node.kind = JsonDirectKind::TEXT;
			break;
		case LogicalTypeId::STRUCT: {
			node.kind = JsonDirectKind::STRUCT;
			const idx_t child_count = StructType::GetChildCount(type);
			const idx_t projected = index ? index->ChildIndexCount() : child_count;
			vector<bool> kept(child_count, false);
			for (idx_t i = 0; i < projected; i++) {
				const idx_t slot = index ? index->GetChildIndex(i).GetPrimaryIndex() : i;
				const auto &name = StructType::GetChildName(type, slot).GetIdentifierName();
				kept[slot] = true;
				node.slots.push_back(slot);
				node.names.push_back(name);
				node.keys.Add(name, i);
				node.children.push_back(PlanJsonNode(nodes, StructType::GetChildType(type, slot),
				                                     index ? &index->GetChildIndex(i) : nullptr, plan));
			}
			for (idx_t slot = 0; slot < child_count; slot++) {
				if (!kept[slot]) {
					node.unprojected.push_back(slot);
				}
			}
			node.unknown_key_error = projected == child_count;
			break;
		}
		case LogicalTypeId::TUPLE:
			node.kind = JsonDirectKind::TUPLE;
			for (auto &child : StructType::GetChildTypes(type)) {
				node.children.push_back(PlanJsonNode(nodes, child.second, nullptr, plan));
			}
			break;
		case LogicalTypeId::LIST:
			node.kind = JsonDirectKind::LIST;
			node.child = PlanJsonNode(nodes, ListType::GetChildType(type), nullptr, plan);
			break;
		case LogicalTypeId::ARRAY:
			node.kind = JsonDirectKind::ARRAY;
			node.size = ArrayType::GetSize(type);
			node.child = PlanJsonNode(nodes, ArrayType::GetChildType(type), nullptr, plan);
			break;
		case LogicalTypeId::MAP: {
			node.kind = JsonDirectKind::MAP;
			const auto &key_type = MapType::KeyType(type);
			if (key_type.id() != LogicalTypeId::VARCHAR || key_type.HasAlias()) {
				node.key = PlanJsonNode(nodes, key_type, nullptr, plan);
				DropReferences(nodes, node.key);
			}
			node.child = PlanJsonNode(nodes, MapType::ValueType(type), nullptr, plan);
			break;
		}
		case LogicalTypeId::UNION:
			node.kind = JsonDirectKind::UNION;
			for (idx_t i = 0; i < UnionType::GetMemberCount(type); i++) {
				node.names.push_back(UnionType::GetMemberName(type, i).GetIdentifierName());
				node.children.push_back(PlanJsonNode(nodes, UnionType::GetMemberType(type, i), nullptr, plan));
			}
			break;
		default:
			node.kind = JsonDirectKind::UNSUPPORTED;
			break;
		}
	}
	node.fast = DirectFast(node.kind, id);
	nodes.push_back(std::move(node));
	return nodes.size() - 1;
}

JsonDirectDecoder::JsonDirectDecoder(const vector<JsonDirectNode> &nodes_p, JSONTransformOptions &options_p,
                                     JSONTreeParser &parser_p, JSONStringWriter &writer_p)
    : nodes(nodes_p), options(options_p), parser(parser_p), writer(writer_p), states(nodes_p.size()) {
}

JsonDirectDecoder::~JsonDirectDecoder() {
}

void JsonDirectDecoder::Bind(idx_t id, Vector &vector, idx_t capacity) {
	auto &node = nodes[id];
	auto &state = states[id];
	state.target = &vector;
	state.list_size = 0;
	state.string_rows = 0;
	state.other_rows = 0;
	state.any_object = false;
	switch (node.kind) {
	case JsonDirectKind::STRING:
	case JsonDirectKind::TEXT:
	case JsonDirectKind::GEOMETRY:
	case JsonDirectKind::ALIAS:
		if (!state.strings) {
			state.strings = make_uniq<Vector>(LogicalType::VARCHAR, capacity);
		} else {
			state.strings->Initialize(VectorDataInitialization::UNINITIALIZED, capacity);
		}
		if (node.kind == JsonDirectKind::ALIAS) {
			state.storage = make_uniq<Vector>(vector.GetType().WithAlias(""), capacity);
			Bind(node.child, *state.storage, capacity);
		}
		break;
	case JsonDirectKind::STRUCT: {
		auto &entries = StructVector::GetEntries(vector);
		state.found.Resize(node.children.size());
		for (idx_t i = 0; i < node.children.size(); i++) {
			Bind(node.children[i], entries[node.slots[i]], capacity);
		}
		break;
	}
	case JsonDirectKind::TUPLE: {
		auto &entries = StructVector::GetEntries(vector);
		for (idx_t i = 0; i < node.children.size(); i++) {
			Bind(node.children[i], entries[i], capacity);
		}
		break;
	}
	case JsonDirectKind::UNION:
		for (idx_t i = 0; i < node.children.size(); i++) {
			Bind(node.children[i], UnionVector::GetMember(vector, i), capacity);
		}
		break;
	case JsonDirectKind::LIST:
		state.list_capacity = ListVector::GetListCapacity(vector);
		Bind(node.child, ListVector::GetChildMutable(vector), state.list_capacity);
		break;
	case JsonDirectKind::MAP:
		state.list_capacity = ListVector::GetListCapacity(vector);
		Bind(node.child, MapVector::GetValues(vector), state.list_capacity);
		if (node.key != DConstants::INVALID_INDEX) {
			Bind(node.key, MapVector::GetKeys(vector), state.list_capacity);
		}
		break;
	case JsonDirectKind::ARRAY:
		Bind(node.child, ArrayVector::GetChildMutable(vector), capacity * node.size);
		break;
	default:
		break;
	}
	Own(id, 0, capacity);
}

void JsonDirectDecoder::Own(idx_t id, idx_t from, idx_t capacity) {
	auto &node = nodes[id];
	auto &state = states[id];
	switch (node.kind) {
	case JsonDirectKind::STRING:
	case JsonDirectKind::TEXT:
	case JsonDirectKind::ALIAS:
		state.strings->Reserve(capacity);
		state.data = FlatVector::GetDataMutable(*state.strings);
		state.validity = &FlatVector::ValidityMutable(*state.strings);
		break;
	case JsonDirectKind::GEOMETRY:
		state.strings->Reserve(capacity);
		InvalidateRows(FlatVector::ValidityMutable(*state.strings), from, capacity);
		state.data = FlatVector::GetDataMutable(*state.target);
		state.validity = &FlatVector::ValidityMutable(*state.target);
		break;
	case JsonDirectKind::STRUCT:
	case JsonDirectKind::TUPLE:
	case JsonDirectKind::ARRAY:
	case JsonDirectKind::NULL_VALUE:
	case JsonDirectKind::UNSUPPORTED:
		state.validity = &FlatVector::ValidityMutable(*state.target);
		break;
	case JsonDirectKind::UNION: {
		auto &tags = UnionVector::GetTags(*state.target);
		state.data = FlatVector::GetDataMutable(tags);
		state.tags = &FlatVector::ValidityMutable(tags);
		state.validity = &FlatVector::ValidityMutable(*state.target);
		InvalidateRows(*state.tags, from, capacity);
		break;
	}
	case JsonDirectKind::MAP:
		state.data = FlatVector::GetDataMutable(*state.target);
		state.validity = &FlatVector::ValidityMutable(*state.target);
		if (node.key == DConstants::INVALID_INDEX) {
			state.keys = FlatVector::GetDataMutable<string_t>(MapVector::GetKeys(*state.target));
		}
		break;
	default:
		state.data = FlatVector::GetDataMutable(*state.target);
		state.validity = &FlatVector::ValidityMutable(*state.target);
		break;
	}
	InvalidateRows(*state.validity, from, capacity);
}

void JsonDirectDecoder::Refresh(idx_t id, idx_t from, idx_t capacity) {
	auto &node = nodes[id];
	Own(id, from, capacity);
	switch (node.kind) {
	case JsonDirectKind::STRUCT:
	case JsonDirectKind::TUPLE:
	case JsonDirectKind::UNION:
		for (auto child : node.children) {
			Refresh(child, from, capacity);
		}
		break;
	case JsonDirectKind::ALIAS:
		states[id].storage->Reserve(capacity);
		Refresh(node.child, from, capacity);
		break;
	case JsonDirectKind::ARRAY:
		Refresh(node.child, from * node.size, capacity * node.size);
		break;
	default:
		break;
	}
}

void JsonDirectDecoder::Grow(idx_t id) {
	auto &node = nodes[id];
	auto &state = states[id];
	ListVector::Reserve(*state.target, MaxValue<idx_t>(2 * state.list_capacity, STANDARD_VECTOR_SIZE));
	const idx_t from = state.list_capacity;
	state.list_capacity = ListVector::GetListCapacity(*state.target);
	Refresh(node.child, from, state.list_capacity);
	if (node.kind == JsonDirectKind::MAP) {
		if (node.key != DConstants::INVALID_INDEX) {
			Refresh(node.key, from, state.list_capacity);
		} else {
			state.keys = FlatVector::GetDataMutable<string_t>(MapVector::GetKeys(*state.target));
		}
	}
}

bool JsonDirectDecoder::Fail(string message) {
	if (keep_going) {
		if (!failed) {
			failed = true;
			first_error = std::move(message);
			first_error_row = current_row;
		}
		return true;
	}
	options.error_message = std::move(message);
	conversion = true;
	return false;
}

JsonDecodeStatus JsonDirectDecoder::Failure() {
	if (conversion) {
		conversion = false;
		return JsonDecodeStatus::CONVERSION;
	}
	return JsonDecodeStatus::SYNTAX;
}

const JSONNode *JsonDirectDecoder::ErrorNode(std::string_view text) {
	if (!error_parser) {
		error_parser = make_uniq<JSONTreeParser>(parser.Flags());
	}
	error_parser->SetFlags(parser.Flags());
	JSONParseError error;
	return error_parser->Parse(text.data(), text.size(), error);
}

const JSONNode *JsonDirectDecoder::ErrorNode(ondemand::value &value) {
	auto text = TrimJSONToken(value.raw_json_token());
	if (!text.empty() && (text[0] == '{' || text[0] == '[')) {
		const char *start = text.data();
		const idx_t available = document_end > start ? NumericCast<idx_t>(document_end - start) : 0;
		const idx_t end = JsonContainerEnd(start, available);
		if (end == DConstants::INVALID_INDEX) {
			return nullptr;
		}
		text = std::string_view(start, end);
	}
	return ErrorNode(text);
}

string JsonDirectDecoder::ErrorText(std::string_view text) {
	auto node = ErrorNode(text);
	if (node) {
		return JSONCommon::ValToString(*node, 50);
	}
	return text.size() > 50 ? string(text.substr(0, 50)) + "..." : string(text);
}

string JsonDirectDecoder::ErrorValue(ondemand::value &value) {
	auto node = ErrorNode(value);
	if (node) {
		return JSONCommon::ValToString(*node, 50);
	}
	const auto token = TrimJSONToken(value.raw_json_token());
	return token.size() > 50 ? string(token.substr(0, 50)) + "..." : string(token);
}

bool JsonDirectDecoder::FailExpected(const char *expected, ondemand::value &value) {
	auto node = ErrorNode(value);
	if (!node) {
		return Fail(StringUtil::Format("Expected %s, but got %s", expected, ErrorValue(value)));
	}
	return Fail(StringUtil::Format("Expected %s, but got %s: %s", expected, JSONCommon::ValTypeToString(*node),
	                               JSONCommon::ValToString(*node, 50)));
}

bool JsonDirectDecoder::Special(ondemand::value &value) {
	double special;
	return HasFlag(parser.Flags(), JSONReadFlags::ALLOW_INF_AND_NAN) &&
	       ParseJSONInfOrNan(value.raw_json_token(), special);
}

bool JsonDirectDecoder::OtherShape(ondemand::value &value, ondemand::json_type type, JsonShape &shape) {
	switch (type) {
	case ondemand::json_type::null: {
		bool is_null = false;
		auto error = value.is_null().get(is_null);
		if (error && error != simdjson::INCORRECT_TYPE) {
			return false;
		}
		if (is_null) {
			shape = JsonShape::NULL_VALUE;
			return true;
		}
		shape = JsonShape::SCALAR;
		return Special(value);
	}
	default:
		shape = JsonShape::SCALAR;
		return Special(value);
	}
}

bool JsonDirectDecoder::Skip(ondemand::value &value, ValidityMask &validity, idx_t row) {
	validity.SetInvalid(row);
	return !value.validate();
}

bool JsonDirectDecoder::Scalar(ondemand::value &value, JsonShape shape, bool raw_numbers, JsonScalar &scalar) {
	if (shape == JsonShape::STRING) {
		scalar.kind = JsonScalar::Kind::TEXT;
		return !value.get_string().get(scalar.text);
	}
	if (shape != JsonShape::SCALAR) {
		scalar.kind = JsonScalar::Kind::OTHER;
		return true;
	}
	ondemand::json_type type;
	if (value.type().get(type)) {
		return false;
	}
	if (type == ondemand::json_type::boolean) {
		scalar.kind = JsonScalar::Kind::BOOLEAN;
		return !value.get_bool().get(scalar.boolean);
	}
	const auto flags = parser.Flags();
	const auto token = TrimJSONToken(value.raw_json_token());
	if (type != ondemand::json_type::number) {
		scalar.kind = JsonScalar::Kind::DOUBLE;
		return HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN) && ParseJSONInfOrNan(token, scalar.real);
	}
	const bool special_sign = token.size() > 1 && token[0] == '-' && (token[1] < '0' || token[1] > '9');
	if (special_sign && HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN) && ParseJSONInfOrNan(token, scalar.real)) {
		scalar.kind = JsonScalar::Kind::DOUBLE;
		return true;
	}
	if (raw_numbers && HasFlag(flags, JSONReadFlags::NUMBER_AS_RAW)) {
		scalar.kind = JsonScalar::Kind::TEXT;
		scalar.text = token;
		return true;
	}
	ondemand::number number;
	const auto error = value.get_number().get(number);
	if (error == simdjson::BIGINT_ERROR || error == simdjson::NUMBER_ERROR) {
		double real;
		const auto parsed =
		    TextParse::Float<TextForm::Json>(token.data(), token.size(), token.data() + token.size(), '.', real);
		if (parsed.failure != TextFailure::NONE && parsed.failure != TextFailure::RANGE) {
			return false;
		}
		const bool overflow = std::isinf(real);
		const bool big = error == simdjson::BIGINT_ERROR || overflow;
		if (HasFlag(flags, JSONReadFlags::NUMBER_AS_RAW) || (big && HasFlag(flags, JSONReadFlags::BIGNUM_AS_RAW))) {
			scalar.kind = JsonScalar::Kind::TEXT;
			scalar.text = token;
			return true;
		}
		if (overflow && !HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN)) {
			return false;
		}
		scalar.kind = JsonScalar::Kind::DOUBLE;
		scalar.real = real;
		return true;
	}
	if (error) {
		return false;
	}
	switch (number.get_number_type()) {
	case ondemand::number_type::signed_integer:
		scalar.kind = JsonScalar::Kind::SIGNED;
		scalar.signed_integer = number.get_int64();
		return true;
	case ondemand::number_type::unsigned_integer:
		scalar.kind = JsonScalar::Kind::UNSIGNED;
		scalar.unsigned_integer = number.get_uint64();
		return true;
	case ondemand::number_type::floating_point_number:
		scalar.kind = JsonScalar::Kind::DOUBLE;
		scalar.real = number.get_double();
		return true;
	default:
		return false;
	}
}

bool JsonDirectDecoder::Text(ondemand::value &value, JsonShape shape, bool raw_numbers, Vector &target,
                             string_t &result) {
	switch (shape) {
	case JsonShape::STRING:
		return StringText(value, target, result);
	case JsonShape::OBJECT:
	case JsonShape::ARRAY: {
		std::string_view raw;
		if (value.raw_json().get(raw)) {
			return false;
		}
		JSONParseError error;
		if (!parser.Write(raw.data(), raw.size(), writer, error)) {
			return false;
		}
		const auto text = writer.View();
		result = StringVector::AddStringOrBlob(target, text.data(), text.size());
		return true;
	}
	default:
		break;
	}
	JsonScalar scalar;
	if (!Scalar(value, shape, raw_numbers, scalar)) {
		return false;
	}
	auto &heap = StringVector::GetStringHeap(target);
	switch (scalar.kind) {
	case JsonScalar::Kind::BOOLEAN:
		result = StringCast::Operation<bool>(scalar.boolean, heap);
		return true;
	case JsonScalar::Kind::SIGNED:
		result = StringCast::Operation<int64_t>(scalar.signed_integer, heap);
		return true;
	case JsonScalar::Kind::UNSIGNED:
		result = StringCast::Operation<uint64_t>(scalar.unsigned_integer, heap);
		return true;
	case JsonScalar::Kind::DOUBLE:
		result = StringCast::Operation<double>(scalar.real, heap);
		return true;
	case JsonScalar::Kind::TEXT:
		result = StringVector::AddStringOrBlob(target, scalar.text.data(), scalar.text.size());
		return true;
	default:
		return false;
	}
}

bool JsonDirectDecoder::Mismatch(idx_t id, const char *expected, ondemand::value &value, idx_t row) {
	auto &state = states[id];
	JsonShape shape;
	if (!Shape(value, shape)) {
		return false;
	}
	state.validity->SetInvalid(row);
	if (shape == JsonShape::NULL_VALUE) {
		return true;
	}
	if (options.strict_cast) {
		return FailExpected(expected, value);
	}
	return !value.validate();
}

optional_ptr<const JsonKeyHint> JsonDirectDecoder::UnescapedHint(const JsonKeyMap &keys, ondemand::field &field) {
	std::string_view key;
	if (field.unescaped_key().get(key)) {
		return nullptr;
	}
	key_scratch.key.assign(key.data(), key.size());
	return &keys.Find(key, key_scratch);
}

bool JsonDirectDecoder::Struct(idx_t id, ondemand::value &value, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	ondemand::json_type type;
	if (value.type().get(type)) {
		return false;
	}
	if (type != ondemand::json_type::object) {
		JsonShape shape;
		if (!Shape(value, shape)) {
			return false;
		}
		if (shape == JsonShape::NULL_VALUE) {
			state.validity->SetInvalid(row);
			return true;
		}
		state.validity->SetValid(row);
		if (options.strict_cast) {
			return FailExpected("OBJECT", value);
		}
		return !value.validate();
	}
	ondemand::object object;
	if (value.get_object().get(object)) {
		return false;
	}
	state.validity->SetValid(row);
	auto found = state.found.Data();
	memset(found, 0, state.found.Size());
	idx_t position = 0;
	JsonObjectError pending = JsonObjectError::NONE;
	std::string_view pending_key;
	for (auto field_result : object) {
		ondemand::field field;
		if (std::move(field_result).get(field)) {
			return false;
		}
		const auto escaped = field.escaped_key();
		auto hint = node.keys.Match(state.hints, position++, escaped);
		if (ABSL_PREDICT_FALSE(!hint)) {
			hint = UnescapedHint(node.keys, field);
			if (!hint) {
				return false;
			}
		}
		const idx_t column = hint->column;
		const auto use = JsonKeyMap::Use(*hint, found);
		auto child = std::move(field).value();
		if (use != JsonKeyUse::TAKE) {
			if (pending == JsonObjectError::NONE &&
			    ((use == JsonKeyUse::UNKNOWN && node.unknown_key_error && options.error_unknown_key) ||
			     (use == JsonKeyUse::DUPLICATE && options.error_duplicate_key))) {
				pending = use == JsonKeyUse::UNKNOWN ? JsonObjectError::UNKNOWN : JsonObjectError::DUPLICATE;
				pending_key = hint == &key_scratch ? std::string_view(hint->key) : escaped;
			}
			if (child.validate()) {
				return false;
			}
			continue;
		}
		if (!Decode(node.children[column], child, row)) {
			return false;
		}
	}
	if (pending == JsonObjectError::NONE && options.error_missing_key) {
		for (idx_t i = 0; i < node.children.size(); i++) {
			if (!found[i]) {
				pending = JsonObjectError::MISSING;
				pending_key = node.names[i];
				break;
			}
		}
	}
	if (pending != JsonObjectError::NONE) {
		return Fail(JsonObjectErrorMessage(pending, ErrorValue(value), pending_key));
	}
	return true;
}

bool JsonDirectDecoder::List(idx_t id, ondemand::value &value, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	ondemand::json_type type;
	if (value.type().get(type)) {
		return false;
	}
	if (type != ondemand::json_type::array) {
		return Mismatch(id, "ARRAY", value, row);
	}
	ondemand::array array;
	if (value.get_array().get(array)) {
		return false;
	}
	state.validity->SetValid(row);
	const idx_t offset = state.list_size;
	for (auto element_result : array) {
		ondemand::value element;
		if (std::move(element_result).get(element)) {
			return false;
		}
		if (state.list_size == state.list_capacity) {
			Grow(id);
		}
		if (!Decode(node.child, element, state.list_size)) {
			return false;
		}
		state.list_size++;
	}
	auto &entry = reinterpret_cast<list_entry_t *>(state.data)[row];
	entry.offset = offset;
	entry.length = state.list_size - offset;
	return true;
}

bool JsonDirectDecoder::Map(idx_t id, ondemand::value &value, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	ondemand::json_type type;
	if (value.type().get(type)) {
		return false;
	}
	if (type != ondemand::json_type::object) {
		return Mismatch(id, "OBJECT", value, row);
	}
	ondemand::object object;
	if (value.get_object().get(object)) {
		return false;
	}
	state.validity->SetValid(row);
	const idx_t offset = state.list_size;
	for (auto field_result : object) {
		ondemand::field field;
		if (std::move(field_result).get(field)) {
			return false;
		}
		if (state.list_size == state.list_capacity) {
			Grow(id);
		}
		if (node.key == DConstants::INVALID_INDEX) {
			std::string_view key = field.escaped_key();
			if (!PlainString(key) && field.unescaped_key().get(key)) {
				return false;
			}
			state.keys[state.list_size] =
			    key.size() <= string_t::INLINE_LENGTH
			        ? string_t(key.data(), UnsafeNumericCast<uint32_t>(key.size()))
			        : StringVector::AddStringOrBlob(MapVector::GetKeys(*state.target), key.data(), key.size());
		} else {
			const auto token = TrimJSONToken(field.key_raw_json_token());
			const bool going = keep_going;
			keep_going = false;
			const auto status = DecodeText(node.key, token, state.list_size);
			keep_going = going;
			if (status == JsonDecodeStatus::SYNTAX) {
				return false;
			}
			if (status == JsonDecodeStatus::CONVERSION) {
				throw ConversionException(StringUtil::Format(
				    "%s. Cannot default to NULL, because map keys cannot be NULL", options.error_message));
			}
		}
		auto child = std::move(field).value();
		if (!Decode(node.child, child, state.list_size)) {
			return false;
		}
		state.list_size++;
	}
	auto &entry = reinterpret_cast<list_entry_t *>(state.data)[row];
	entry.offset = offset;
	entry.length = state.list_size - offset;
	return true;
}

bool JsonDirectDecoder::Tuple(idx_t id, ondemand::value &value, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	ondemand::json_type type;
	if (value.type().get(type)) {
		return false;
	}
	if (type != ondemand::json_type::array) {
		return Mismatch(id, "ARRAY", value, row);
	}
	ondemand::array array;
	if (value.get_array().get(array)) {
		return false;
	}
	state.validity->SetValid(row);
	idx_t index = 0;
	for (auto element_result : array) {
		ondemand::value element;
		if (std::move(element_result).get(element)) {
			return false;
		}
		if (index < node.children.size()) {
			if (!Decode(node.children[index], element, row)) {
				return false;
			}
		} else if (element.validate()) {
			return false;
		}
		index++;
	}
	return true;
}

bool JsonDirectDecoder::Array(idx_t id, ondemand::value &value, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	ondemand::json_type type;
	if (value.type().get(type)) {
		return false;
	}
	if (type != ondemand::json_type::array) {
		return Mismatch(id, "ARRAY", value, row);
	}
	ondemand::array array;
	if (value.get_array().get(array)) {
		return false;
	}
	size_t elements;
	if (array.count_elements().get(elements)) {
		return false;
	}
	if (elements != node.size) {
		state.validity->SetInvalid(row);
		if (options.strict_cast) {
			return Fail(StringUtil::Format("Expected array of size %u, but got '%s' with size %u", node.size,
			                               ErrorValue(value), idx_t(elements)));
		}
		return true;
	}
	state.validity->SetValid(row);
	idx_t index = row * node.size;
	for (auto element_result : array) {
		ondemand::value element;
		if (std::move(element_result).get(element)) {
			return false;
		}
		if (!Decode(node.child, element, index++)) {
			return false;
		}
	}
	return true;
}

bool JsonDirectDecoder::Union(idx_t id, ondemand::value &value, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	ondemand::json_type type;
	if (value.type().get(type)) {
		return false;
	}
	if (type != ondemand::json_type::object) {
		JsonShape shape;
		if (!Shape(value, shape)) {
			return false;
		}
		state.validity->SetInvalid(row);
		state.tags->SetInvalid(row);
		if (shape == JsonShape::NULL_VALUE) {
			return true;
		}
		if (!options.strict_cast) {
			return !value.validate();
		}
		auto error_node = ErrorNode(value);
		return Fail(StringUtil::Format("Expected an object representing a union, got %s",
		                               error_node ? JSONTypeDescription(*error_node) : "unknown"));
	}
	ondemand::object object;
	if (value.get_object().get(object)) {
		return false;
	}
	size_t fields;
	if (object.count_fields().get(fields)) {
		return false;
	}
	if (fields != 1) {
		state.validity->SetInvalid(row);
		state.tags->SetInvalid(row);
		if (!options.strict_cast) {
			return true;
		}
		return Fail(fields > 1 ? "Found object containing more than one key, instead of union"
		                       : "Found empty object, instead of union");
	}
	for (auto field_result : object) {
		ondemand::field field;
		if (std::move(field_result).get(field)) {
			return false;
		}
		std::string_view key;
		if (field.unescaped_key().get(key)) {
			return false;
		}
		idx_t tag = 0;
		while (tag < node.names.size() && node.names[tag] != key) {
			tag++;
		}
		if (tag == node.names.size()) {
			state.validity->SetInvalid(row);
			state.tags->SetInvalid(row);
			if (!options.strict_cast) {
				return true;
			}
			return Fail(StringUtil::Format("Found object containing unknown key, instead of union: %s", string(key)));
		}
		reinterpret_cast<union_tag_t *>(state.data)[row] = NumericCast<union_tag_t>(tag);
		state.validity->SetValid(row);
		state.tags->SetValid(row);
		auto child = std::move(field).value();
		if (!Decode(node.children[tag], child, row)) {
			return false;
		}
	}
	return true;
}

bool JsonDirectDecoder::GeometryValue(idx_t id, ondemand::value &value, idx_t row) {
	auto &state = states[id];
	JsonShape shape;
	if (!Shape(value, shape)) {
		return false;
	}
	auto &string_validity = FlatVector::ValidityMutable(*state.strings);
	switch (shape) {
	case JsonShape::NULL_VALUE:
		state.validity->SetInvalid(row);
		string_validity.SetInvalid(row);
		return true;
	case JsonShape::STRING: {
		std::string_view text;
		if (value.get_string().get(text)) {
			return false;
		}
		FlatVector::GetDataMutable<string_t>(*state.strings)[row] = StringVector::AddString(*state.strings, text);
		string_validity.SetValid(row);
		return true;
	}
	case JsonShape::OBJECT: {
		std::string_view raw;
		if (value.raw_json().get(raw)) {
			return false;
		}
		JSONParseError error;
		auto root = parser.Parse(raw.data(), raw.size(), error);
		if (!root) {
			return false;
		}
		state.any_object = true;
		string message;
		auto &result = reinterpret_cast<string_t *>(state.data)[row];
		if (JSONGeometry::FromGeoJSON(root, result, *state.target, message)) {
			state.validity->SetValid(row);
			return true;
		}
		if (message.empty()) {
			message = StringUtil::Format("Unable to cast '%s' to GEOMETRY", JSONCommon::ValToString(*root, 50));
		}
		state.validity->SetInvalid(row);
		return options.strict_cast ? Fail(std::move(message)) : true;
	}
	default:
		state.validity->SetInvalid(row);
		if (options.strict_cast) {
			return Fail(StringUtil::Format("Unable to cast '%s' to GEOMETRY", ErrorValue(value)));
		}
		return !value.validate();
	}
}

bool JsonDirectDecoder::Alias(idx_t id, ondemand::value &value, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	JsonShape shape;
	if (!Shape(value, shape)) {
		return false;
	}
	if (shape == JsonShape::NULL_VALUE) {
		state.validity->SetInvalid(row);
		return true;
	}
	if (shape == JsonShape::STRING) {
		std::string_view text;
		if (value.get_string().get(text)) {
			return false;
		}
		reinterpret_cast<string_t *>(state.data)[row] = StringVector::AddString(*state.strings, text);
		state.validity->SetValid(row);
		state.string_rows++;
		return true;
	}
	state.other_rows++;
	return Decode(node.child, value, row);
}

bool JsonDirectDecoder::Json(idx_t id, ondemand::value &value, idx_t row) {
	auto &state = states[id];
	JsonShape shape;
	if (!Shape(value, shape)) {
		return false;
	}
	if (shape == JsonShape::NULL_VALUE) {
		state.validity->SetInvalid(row);
		return true;
	}
	std::string_view raw;
	if (value.raw_json().get(raw)) {
		return false;
	}
	JSONParseError error;
	if (!parser.Write(raw.data(), raw.size(), writer, error)) {
		return false;
	}
	const auto text = writer.View();
	reinterpret_cast<string_t *>(state.data)[row] = StringVector::AddString(*state.target, text.data(), text.size());
	state.validity->SetValid(row);
	return true;
}

bool JsonDirectDecoder::Other(idx_t id, ondemand::value &value, idx_t row) {
	auto &state = states[id];
	switch (nodes[id].kind) {
	case JsonDirectKind::TEXT: {
		JsonShape shape;
		if (!Shape(value, shape)) {
			return false;
		}
		if (shape == JsonShape::NULL_VALUE) {
			state.validity->SetInvalid(row);
			return true;
		}
		const bool raw_numbers = HasFlag(parser.Flags(), JSONReadFlags::NUMBER_AS_RAW);
		if (!Text(value, shape, raw_numbers, *state.strings, reinterpret_cast<string_t *>(state.data)[row])) {
			return false;
		}
		state.validity->SetValid(row);
		return true;
	}
	case JsonDirectKind::JSON:
		return Json(id, value, row);
	case JsonDirectKind::GEOMETRY:
		return GeometryValue(id, value, row);
	case JsonDirectKind::ALIAS:
		return Alias(id, value, row);
	case JsonDirectKind::TUPLE:
		return Tuple(id, value, row);
	case JsonDirectKind::ARRAY:
		return Array(id, value, row);
	case JsonDirectKind::UNION:
		return Union(id, value, row);
	default:
		return !value.validate();
	}
}

bool JsonDirectDecoder::Value(JsonDirectKind kind, data_ptr_t data, ValidityMask &validity, Vector &string_vector,
                              Vector &vector, ondemand::value &value, idx_t row) {
	JsonShape shape;
	if (!Shape(value, shape)) {
		return false;
	}
	if (shape == JsonShape::NULL_VALUE) {
		validity.SetInvalid(row);
		return true;
	}
	const bool strict = options.strict_cast;
	const auto &column_type = vector.GetType();
	if (kind == JsonDirectKind::STRING) {
		if (shape == JsonShape::STRING) {
			std::string_view text;
			if (value.get_string().get(text)) {
				return false;
			}
			reinterpret_cast<string_t *>(data)[row] = StringVector::AddString(string_vector, text);
			return true;
		}
		if (strict) {
			validity.SetInvalid(row);
			return Fail(StringUtil::Format("Unable to cast '%s' to %s", ErrorValue(value),
			                               EnumUtil::ToString(column_type.id())));
		}
		return Skip(value, validity, row);
	}
	if (column_type.id() == LogicalTypeId::VARCHAR || column_type.id() == LogicalTypeId::BLOB) {
		auto &result = reinterpret_cast<string_t *>(data)[row];
		if (ABSL_PREDICT_TRUE(shape == JsonShape::STRING)) {
			return StringText(value, vector, result);
		}
		return Text(value, shape, false, vector, result);
	}
	const bool decimal = column_type.id() == LogicalTypeId::DECIMAL;
	JsonScalar scalar;
	if (!Scalar(value, shape, decimal, scalar)) {
		return false;
	}
	bool cast;
	switch (column_type.id()) {
	case LogicalTypeId::BOOLEAN:
		cast = JsonScalarNumber<bool>(scalar, strict, reinterpret_cast<bool *>(data)[row]);
		break;
	case LogicalTypeId::TINYINT:
		cast = JsonScalarNumber<int8_t>(scalar, strict, reinterpret_cast<int8_t *>(data)[row]);
		break;
	case LogicalTypeId::SMALLINT:
		cast = JsonScalarNumber<int16_t>(scalar, strict, reinterpret_cast<int16_t *>(data)[row]);
		break;
	case LogicalTypeId::INTEGER:
		cast = JsonScalarNumber<int32_t>(scalar, strict, reinterpret_cast<int32_t *>(data)[row]);
		break;
	case LogicalTypeId::BIGINT:
		cast = JsonScalarNumber<int64_t>(scalar, strict, reinterpret_cast<int64_t *>(data)[row]);
		break;
	case LogicalTypeId::UTINYINT:
		cast = JsonScalarNumber<uint8_t>(scalar, strict, reinterpret_cast<uint8_t *>(data)[row]);
		break;
	case LogicalTypeId::USMALLINT:
		cast = JsonScalarNumber<uint16_t>(scalar, strict, reinterpret_cast<uint16_t *>(data)[row]);
		break;
	case LogicalTypeId::UINTEGER:
		cast = JsonScalarNumber<uint32_t>(scalar, strict, reinterpret_cast<uint32_t *>(data)[row]);
		break;
	case LogicalTypeId::UBIGINT:
		cast = JsonScalarNumber<uint64_t>(scalar, strict, reinterpret_cast<uint64_t *>(data)[row]);
		break;
	case LogicalTypeId::HUGEINT:
		cast = JsonScalarNumber<hugeint_t>(scalar, strict, reinterpret_cast<hugeint_t *>(data)[row]);
		break;
	case LogicalTypeId::UHUGEINT:
		cast = JsonScalarNumber<uhugeint_t>(scalar, strict, reinterpret_cast<uhugeint_t *>(data)[row]);
		break;
	case LogicalTypeId::FLOAT:
		cast = JsonScalarNumber<float>(scalar, strict, reinterpret_cast<float *>(data)[row]);
		break;
	case LogicalTypeId::DOUBLE:
		cast = JsonScalarNumber<double>(scalar, strict, reinterpret_cast<double *>(data)[row]);
		break;
	case LogicalTypeId::DECIMAL: {
		const auto width = DecimalType::GetWidth(column_type);
		const auto scale = DecimalType::GetScale(column_type);
		auto &parameters = options.parameters;
		switch (column_type.InternalType()) {
		case PhysicalType::INT16:
			cast = JsonScalarDecimal<int16_t>(scalar, parameters, width, scale, reinterpret_cast<int16_t *>(data)[row]);
			break;
		case PhysicalType::INT32:
			cast = JsonScalarDecimal<int32_t>(scalar, parameters, width, scale, reinterpret_cast<int32_t *>(data)[row]);
			break;
		case PhysicalType::INT64:
			cast = JsonScalarDecimal<int64_t>(scalar, parameters, width, scale, reinterpret_cast<int64_t *>(data)[row]);
			break;
		default:
			cast = JsonScalarDecimal<hugeint_t>(scalar, parameters, width, scale,
			                                    reinterpret_cast<hugeint_t *>(data)[row]);
			break;
		}
		break;
	}
	default:
		throw InternalException("JSON value decoder reached a type it does not decode: %s", column_type.ToString());
	}
	if (cast) {
		return true;
	}
	validity.SetInvalid(row);
	if (strict) {
		return Fail(StringUtil::Format(decimal ? "Failed to cast value to decimal: %s"
		                                       : "Failed to cast value to numerical: %s",
		                               ErrorValue(value)));
	}
	return shape == JsonShape::OBJECT || shape == JsonShape::ARRAY ? !value.validate() : true;
}

JsonDecodeStatus JsonDirectDecoder::IterateWrapped(idx_t id, ondemand::parser &document_parser,
                                                   optional_ptr<JSONParserBuffers> memory, const char *json, idx_t len,
                                                   idx_t readable, idx_t row) {
	ondemand::document document;
	const auto code = document_parser.iterate(json, len, readable).get(document);
	ThrowAllocation(code, memory);
	if (code) {
		return JsonDecodeStatus::SYNTAX;
	}
	ondemand::array array;
	if (document.get_array().get(array)) {
		return JsonDecodeStatus::SYNTAX;
	}
	idx_t seen = 0;
	for (auto element_result : array) {
		ondemand::value element;
		if (std::move(element_result).get(element) || seen++ != 0) {
			return JsonDecodeStatus::SYNTAX;
		}
		if (!Decode(id, element, row)) {
			return Failure();
		}
	}
	if (seen != 1 || !document.at_end()) {
		return JsonDecodeStatus::SYNTAX;
	}
	return JsonDecodeStatus::DECODED;
}

JsonDecodeStatus JsonDirectDecoder::DecodeWrapped(idx_t id, ondemand::parser &document_parser,
                                                  optional_ptr<JSONParserBuffers> memory, const char *json, idx_t len,
                                                  idx_t readable, idx_t row) {
	const auto saved_end = document_end;
	const auto saved_readable = readable_end;
	document_end = json + len - 1;
	readable_end = json + readable;
	const auto status = IterateWrapped(id, document_parser, memory, json, len, readable, row);
	document_end = saved_end;
	readable_end = saved_readable;
	return status;
}

JsonDecodeStatus JsonDirectDecoder::DecodeDocument(idx_t id, ondemand::parser &document_parser,
                                                   optional_ptr<JSONParserBuffers> memory, const char *json, idx_t len,
                                                   idx_t readable, idx_t row) {
	const idx_t start = JsonSkipSpace(json, len, 0);
	if (start < len && (json[start] == '{' || json[start] == '[')) {
		return DecodeContainer(id, document_parser, memory, json, len, readable, row);
	}
	return DecodeScalarDocument(id, document_parser, memory, json, len, row);
}

JsonDecodeStatus JsonDirectDecoder::DecodeScalarDocument(idx_t id, ondemand::parser &document_parser,
                                                         optional_ptr<JSONParserBuffers> memory, const char *json,
                                                         idx_t len, idx_t row) {
	const idx_t wrapped = len + 2;
	if (wrap.size() < wrapped + JSONTreeParser::PADDING) {
		wrap.resize(wrapped + JSONTreeParser::PADDING);
	}
	wrap[0] = '[';
	memcpy(wrap.data() + 1, json, len);
	wrap[wrapped - 1] = ']';
	memset(wrap.data() + wrapped, 0, JSONTreeParser::PADDING);
	return DecodeWrapped(id, document_parser, memory, wrap.data(), wrapped, wrap.size(), row);
}

JsonDecodeStatus JsonDirectDecoder::DecodeText(idx_t id, std::string_view text, idx_t row) {
	if (!key_parser) {
		key_parser = make_uniq<ondemand::parser>();
	}
	const idx_t wrapped = text.size() + 2;
	if (key_wrap.size() < wrapped + JSONTreeParser::PADDING) {
		key_wrap.resize(wrapped + JSONTreeParser::PADDING);
	}
	key_wrap[0] = '[';
	memcpy(key_wrap.data() + 1, text.data(), text.size());
	key_wrap[wrapped - 1] = ']';
	memset(key_wrap.data() + wrapped, 0, JSONTreeParser::PADDING);
	return DecodeWrapped(id, *key_parser, nullptr, key_wrap.data(), wrapped, key_wrap.size(), row);
}

void JsonDirectDecoder::Null(idx_t id, idx_t row) {
	auto &node = nodes[id];
	auto &state = states[id];
	switch (node.kind) {
	case JsonDirectKind::STRUCT:
	case JsonDirectKind::TUPLE:
	case JsonDirectKind::UNION:
		state.validity->SetInvalid(row);
		if (node.kind == JsonDirectKind::UNION) {
			state.tags->SetInvalid(row);
		}
		for (auto child : node.children) {
			Null(child, row);
		}
		return;
	case JsonDirectKind::ALIAS:
		state.validity->SetInvalid(row);
		Null(node.child, row);
		return;
	case JsonDirectKind::GEOMETRY:
		state.validity->SetInvalid(row);
		FlatVector::ValidityMutable(*state.strings).SetInvalid(row);
		return;
	default:
		state.validity->SetInvalid(row);
		return;
	}
}

bool JsonDirectDecoder::FinishGeometry(idx_t id, idx_t count) {
	auto &state = states[id];
	if (!state.any_object) {
		return JSONTransform::CastValues(*state.strings, *state.target, count, options, true);
	}
	auto strings = FlatVector::GetData<string_t>(*state.strings);
	auto &string_validity = FlatVector::Validity(*state.strings);
	auto results = reinterpret_cast<string_t *>(state.data);
	bool success = true;
	for (idx_t i = 0; i < count; i++) {
		if (!string_validity.RowIsValid(i)) {
			continue;
		}
		string error;
		try {
			if (Geometry::FromString(strings[i], results[i], *state.target, true)) {
				state.validity->SetValid(i);
				continue;
			}
		} catch (std::exception &ex) {
			ErrorData error_data(ex);
			error = error_data.RawMessage();
		}
		if (error.empty()) {
			error = StringUtil::Format("Unable to cast '%s' to GEOMETRY", JsonStringText(strings[i]));
		}
		state.validity->SetInvalid(i);
		if (success && options.strict_cast) {
			options.error_message = error;
			options.object_index = i;
			success = false;
		}
	}
	return success;
}

bool JsonDirectDecoder::FinishAlias(idx_t id, idx_t count) {
	auto &node = nodes[id];
	auto &state = states[id];
	auto &target = *state.target;
	if (state.other_rows == 0) {
		return JSONTransform::CastValues(*state.strings, target, count, options, true);
	}
	if (state.string_rows == 0) {
		const bool success = Finish(node.child, count);
		return JSONTransform::CastValues(*state.storage, target, count, options, success);
	}
	Vector from_strings(target.GetType(), count);
	bool success = JSONTransform::CastValues(*state.strings, from_strings, count, options, true);
	const bool storage = Finish(node.child, count);
	success = JSONTransform::CastValues(*state.storage, target, count, options, storage) && success;
	auto &string_validity = FlatVector::Validity(*state.strings);
	for (idx_t i = 0; i < count; i++) {
		if (string_validity.RowIsValid(i)) {
			target.SetValue(i, from_strings.GetValue(i));
		}
	}
	return success;
}

bool JsonDirectDecoder::Finish(idx_t id, idx_t count) {
	auto &node = nodes[id];
	auto &state = states[id];
	switch (node.kind) {
	case JsonDirectKind::STRING:
		return JSONTransform::TransformStrings(*state.strings, *state.target, count, options);
	case JsonDirectKind::TEXT:
		return JSONTransform::CastValues(*state.strings, *state.target, count, options, true);
	case JsonDirectKind::GEOMETRY:
		return FinishGeometry(id, count);
	case JsonDirectKind::ALIAS:
		return FinishAlias(id, count);
	case JsonDirectKind::UNSUPPORTED:
		throw NotImplementedException("Cannot read a value of type %s from a json file",
		                              state.target->GetType().ToString());
	case JsonDirectKind::STRUCT: {
		auto &entries = StructVector::GetEntries(*state.target);
		for (auto slot : node.unprojected) {
			ConstantVector::SetNull(entries[slot], count_t(count));
		}
		bool success = true;
		for (auto child : node.children) {
			success = Finish(child, count) && success;
		}
		return success;
	}
	case JsonDirectKind::TUPLE:
	case JsonDirectKind::UNION: {
		bool success = true;
		for (auto child : node.children) {
			success = Finish(child, count) && success;
		}
		return success;
	}
	case JsonDirectKind::LIST:
	case JsonDirectKind::MAP:
		ListVector::SetListSize(*state.target, state.list_size);
		if (node.key != DConstants::INVALID_INDEX && !Finish(node.key, state.list_size)) {
			throw ConversionException(StringUtil::Format("%s. Cannot default to NULL, because map keys cannot be NULL",
			                                             options.error_message));
		}
		if (Finish(node.child, state.list_size)) {
			return true;
		}
		options.object_index = RowOfElement(reinterpret_cast<const list_entry_t *>(state.data), *state.validity, count,
		                                    options.object_index);
		return false;
	case JsonDirectKind::ARRAY:
		if (Finish(node.child, count * node.size)) {
			return true;
		}
		options.object_index = node.size == 0 ? 0 : options.object_index / node.size;
		return false;
	default:
		return true;
	}
}

} // namespace duckdb
