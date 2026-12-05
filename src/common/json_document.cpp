#include "duckdb/common/json_document.hpp"
#include "duckdb/common/number_text.hpp"
#include "duckdb/common/types/cast_helpers.hpp"
#include "duckdb/formats/utf8_validation.hpp"
#include "duckdb/common/json_raw_reader.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/json_parser_buffers.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/likely.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/read_within_page.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/text_parse.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/formats/json_ranges.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "simdutf.h"

#include <bit>
#ifdef __BMI2__
#include <immintrin.h>
#endif
#include <charconv>
#include <cmath>
#include <cstring>
#include <simdjson.h>
#include <simdjson/internal/json_escape.h>

namespace duckdb {

namespace ondemand = simdjson::ondemand;

double JSONNode::GetNumber() const {
	switch (type) {
	case JSONValueType::UNSIGNED_INTEGER:
		return static_cast<double>(unsigned_integer);
	case JSONValueType::SIGNED_INTEGER:
		return static_cast<double>(signed_integer);
	case JSONValueType::DOUBLE:
		return real;
	default:
		return 0;
	}
}

const JSONNode *JSONNode::Get(std::string_view key) const {
	if (type != JSONValueType::OBJECT) {
		return nullptr;
	}
	auto member = First();
	for (uint32_t i = 0; i < size; i++) {
		if (member->GetString() == key) {
			return member + 1;
		}
		member = (member + 1)->Next();
	}
	return nullptr;
}

const JSONNode *JSONNode::Get(idx_t index) const {
	if (type != JSONValueType::ARRAY || index >= size) {
		return nullptr;
	}
	auto element = First();
	for (idx_t i = 0; i < index; i++) {
		element = element->Next();
	}
	return element;
}

bool JSONEquals(const JSONNode &left, const JSONNode &right) {
	if (left.type != right.type) {
		const bool left_int = left.IsInteger();
		if (!left_int || !right.IsInteger()) {
			return false;
		}
		const auto &signed_node = left.type == JSONValueType::SIGNED_INTEGER ? left : right;
		const auto &unsigned_node = left.type == JSONValueType::SIGNED_INTEGER ? right : left;
		return signed_node.signed_integer >= 0 && signed_node.unsigned_integer == unsigned_node.unsigned_integer;
	}
	switch (left.type) {
	case JSONValueType::OBJECT: {
		if (left.size != right.size) {
			return false;
		}
		auto cursor = right.First();
		uint32_t cursor_index = 0;
		auto member = left.First();
		for (uint32_t i = 0; i < left.size; i++) {
			const auto key = member->GetString();
			const JSONNode *other = nullptr;
			for (uint32_t step = 0; step < right.size; step++) {
				if (cursor_index == right.size) {
					cursor = right.First();
					cursor_index = 0;
				}
				auto candidate = cursor;
				cursor = (cursor + 1)->Next();
				cursor_index++;
				if (candidate->GetString() == key) {
					other = candidate + 1;
					break;
				}
			}
			if (!other || !JSONEquals(*(member + 1), *other)) {
				return false;
			}
			member = (member + 1)->Next();
		}
		return true;
	}
	case JSONValueType::ARRAY: {
		if (left.size != right.size) {
			return false;
		}
		auto l = left.First();
		auto r = right.First();
		for (uint32_t i = 0; i < left.size; i++) {
			if (!JSONEquals(*l, *r)) {
				return false;
			}
			l = l->Next();
			r = r->Next();
		}
		return true;
	}
	case JSONValueType::STRING:
	case JSONValueType::RAW:
		return left.GetString() == right.GetString();
	case JSONValueType::BOOLEAN:
		return left.boolean == right.boolean;
	case JSONValueType::UNSIGNED_INTEGER:
	case JSONValueType::SIGNED_INTEGER:
	case JSONValueType::DOUBLE:
		return left.unsigned_integer == right.unsigned_integer;
	default:
		return true;
	}
}

const char *JSONTypeDescription(const JSONNode &node) {
	switch (node.type) {
	case JSONValueType::RAW:
		return "raw";
	case JSONValueType::JSON_NULL:
		return "null";
	case JSONValueType::STRING:
		return "string";
	case JSONValueType::ARRAY:
		return "array";
	case JSONValueType::OBJECT:
		return "object";
	case JSONValueType::BOOLEAN:
		return node.boolean ? "true" : "false";
	case JSONValueType::UNSIGNED_INTEGER:
		return "uint";
	case JSONValueType::SIGNED_INTEGER:
		return "sint";
	case JSONValueType::DOUBLE:
		return "real";
	default:
		return "unknown";
	}
}

struct JSONBuildFrame {
	idx_t index;
	uint32_t count;
	bool object;
	ondemand::array_iterator element;
	ondemand::object_iterator member;
};

struct JSONWalkFrame {
	ondemand::object_iterator member;
	ondemand::array_iterator element;
	bool object;
	bool done;
	bool wild;
	idx_t begin;
	idx_t end;
	idx_t restore;
	uint64_t stamp;
	idx_t open;
	idx_t found;
	idx_t index;
	idx_t count;
};

static_assert(JSONTreeParser::PADDING >= simdjson::SIMDJSON_PADDING, "JSONTreeParser::PADDING covers simdjson's");

template <class T>
struct JSONStateAllocator {
	using value_type = T;

	explicit JSONStateAllocator(Allocator &allocator_p) : allocator(&allocator_p) {
	}
	template <class U>
	JSONStateAllocator(const JSONStateAllocator<U> &other) : allocator(other.allocator) {
	}

	T *allocate(size_t count) {
		return reinterpret_cast<T *>(allocator->AllocateData(count * sizeof(T)));
	}
	void deallocate(T *pointer, size_t count) {
		allocator->FreeData(data_ptr_cast(pointer), count * sizeof(T));
	}
	template <class U>
	bool operator==(const JSONStateAllocator<U> &other) const {
		return allocator == other.allocator;
	}
	template <class U>
	void construct(U *pointer) {
		::new (static_cast<void *>(pointer)) U;
	}
	template <class U, class... ARGS>
	void construct(U *pointer, ARGS &&... args) {
		::new (static_cast<void *>(pointer)) U(std::forward<ARGS>(args)...);
	}

	Allocator *allocator;
};

using JSONNodes = vector<JSONNode, true, JSONStateAllocator<JSONNode>>;

struct JSONTreeParserState {
	explicit JSONTreeParserState(Allocator &allocator)
	    : buffers(allocator), nodes(JSONStateAllocator<JSONNode>(allocator)), strings(allocator) {
		parser.set_allocator(&buffers.callbacks);
	}

	JSONParserBuffers buffers;
	ondemand::parser parser;
	AllocatedData input;
	std::string_view utf8_replacement = "\xEF\xBF\xBD";
	string cleaned;
	string uncommaed;
	string checked;
	vector<idx_t> commas;
	vector<idx_t> words;
	bool lenient = false;
	JSONNodes nodes;
	vector<JSONBuildFrame> frames;
	vector<idx_t> open;
	ArenaAllocator strings;
	vector<uint32_t> active;
	vector<uint64_t> stamps;
	uint64_t stamp = 0;
	vector<JSONWalkFrame> walk;
	vector<idx_t> trailing;
};

bool ParseJSONInfOrNan(std::string_view token, double &result) {
	token = TrimJSONToken(token);
	const bool negative = token.starts_with('-');
	if (negative) {
		token.remove_prefix(1);
	}
	if (StringUtil::CIEquals(token, "nan")) {
		result = std::numeric_limits<double>::quiet_NaN();
		return true;
	}
	if (StringUtil::CIEquals(token, "inf") || StringUtil::CIEquals(token, "infinity")) {
		result = negative ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
		return true;
	}
	return false;
}

static simdjson::error_code JSONRawToken(ondemand::value &value, std::string_view &token) {
	token = value.raw_json_token();
	return simdjson::SUCCESS;
}

static simdjson::error_code JSONRawToken(ondemand::document &document, std::string_view &token) {
	return document.raw_json_token().get(token);
}

static JSONNode MakeJSONNode(JSONValueType type) {
	JSONNode node;
	node.type = type;
	node.boolean = false;
	node.size = 0;
	node.unsigned_integer = 0;
	return node;
}

struct JSONBuildContext {
	JSONReadFlags flags;
	JSONNodes &nodes;
	vector<JSONBuildFrame> &frames;
	optional_ptr<ArenaAllocator> keep;
	const char *input;
	const char *input_end;
	bool borrowed = false;
	const char *original = nullptr;

	simdjson_inline JSONNode MakeString(JSONValueType type, std::string_view text) {
		auto node = MakeJSONNode(type);
		node.size = NumericCast<uint32_t>(text.size());
		const bool in_input = text.data() >= input && text.data() < input_end;
		node.boolean = type == JSONValueType::STRING && in_input;
		if (borrowed && in_input) {
			node.str = original ? original + (text.data() - input) : text.data();
			return node;
		}
		node.str = keep && !text.empty() ? Keep(text) : text.data();
		return node;
	}
	DUCKDB_NOINLINE const char *Keep(std::string_view text) {
		auto copy = keep->Allocate(text.size());
		memcpy(copy, text.data(), text.size());
		return const_char_ptr_cast(copy);
	}
};

class JSONNodeWriter {
public:
	JSONNodeWriter(JSONBuildContext &context_p, vector<idx_t> &open_p, idx_t reserve)
	    : context(context_p), open(open_p), first(nullptr), out(nullptr), end(nullptr) {
		open.clear();
		Grow(context.nodes.size(), reserve);
	}

	simdjson_inline void Finish() {
		context.nodes.resize(Size());
	}
	simdjson_inline idx_t Size() const {
		return NumericCast<idx_t>(out - first);
	}

	simdjson_inline void Open(JSONValueType type) {
		open.push_back(Size());
		Add() = MakeJSONNode(type);
	}
	simdjson_inline void Close(uint32_t count) {
		auto &node = first[open.back()];
		open.pop_back();
		node.size = count;
		node.nodes = NumericCast<uint64_t>(out - &node);
	}
	simdjson_inline void String(std::string_view value) {
		Add() = context.MakeString(JSONValueType::STRING, value);
	}
	simdjson_inline void SignedInteger(int64_t value) {
		auto &node = Add();
		node = MakeJSONNode(JSONValueType::SIGNED_INTEGER);
		node.signed_integer = value;
	}
	simdjson_inline void UnsignedInteger(uint64_t value) {
		auto &node = Add();
		node = MakeJSONNode(JSONValueType::UNSIGNED_INTEGER);
		node.unsigned_integer = value;
	}
	simdjson_inline void Double(double value) {
		auto &node = Add();
		node = MakeJSONNode(JSONValueType::DOUBLE);
		node.real = value;
	}
	simdjson_inline void Boolean(bool value) {
		auto &node = Add();
		node = MakeJSONNode(JSONValueType::BOOLEAN);
		node.boolean = value;
	}
	simdjson_inline void Null() {
		Add() = MakeJSONNode(JSONValueType::JSON_NULL);
	}

private:
	simdjson_inline JSONNode &Add() {
		if (simdjson_unlikely(out == end)) {
			GrowFull();
		}
		return *out++;
	}
	DUCKDB_NOINLINE void GrowFull() {
		const auto used = Size();
		Grow(used, MaxValue<idx_t>(used, 16));
	}
	void Grow(idx_t used, idx_t extra) {
		context.nodes.resize(used + extra);
		first = context.nodes.data();
		out = first + used;
		end = first + context.nodes.size();
	}

	JSONBuildContext &context;
	vector<idx_t> &open;
	JSONNode *first;
	JSONNode *out;
	JSONNode *end;
};

class JSONNodeVisitor {
public:
	JSONNodeVisitor(JSONBuildContext &context, vector<idx_t> &open, idx_t len) : writer(context, open, len / 8 + 16) {
	}

	void Finish() {
		writer.Finish();
	}

	simdjson_inline simdjson::error_code on_object_start() {
		writer.Open(JSONValueType::OBJECT);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_object_end(uint32_t count) {
		writer.Close(count);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_array_start() {
		writer.Open(JSONValueType::ARRAY);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_array_end(uint32_t count) {
		writer.Close(count);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_key(std::string_view key) {
		writer.String(key);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_string(std::string_view value) {
		writer.String(value);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_int64(int64_t value, const char *) {
		writer.SignedInteger(value);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_uint64(uint64_t value, const char *) {
		writer.UnsignedInteger(value);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_double(double value, const char *) {
		writer.Double(value);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_bool(bool value) {
		writer.Boolean(value);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_null() {
		writer.Null();
		return simdjson::SUCCESS;
	}

private:
	JSONNodeWriter writer;
};

class JSONWriteVisitor {
public:
	JSONWriteVisitor(JSONStringWriter &writer_p, const char *input_p, idx_t len)
	    : writer(writer_p), input(input_p), input_end(input_p + len), joined(!writer_p.Pretty()) {
	}

	simdjson_inline simdjson::error_code on_object_start() {
		Interrupt();
		writer.StartObject();
		depth++;
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_object_end(uint32_t) {
		Flush();
		writer.EndObject();
		depth--;
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_array_start() {
		Interrupt();
		writer.StartArray();
		depth++;
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_array_end(uint32_t) {
		Flush();
		writer.EndArray();
		depth--;
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_key(std::string_view key) {
		if (joined && InDocument(key)) {
			key_text = key;
		} else {
			Flush();
			writer.Key(key, InDocument(key));
			keyed = true;
		}
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_string(std::string_view value) {
		if (InDocument(value)) {
			Piece(value.data() - 1, value.data() + value.size() + 1);
		} else {
			Interrupt();
			writer.String(value);
		}
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_int64(int64_t value, const char *raw) {
		if ((raw[0] == '-') != (value < 0)) {
			Interrupt();
			writer.SignedInteger(value);
			return simdjson::SUCCESS;
		}
		const auto magnitude = value < 0 ? 0 - static_cast<uint64_t>(value) : static_cast<uint64_t>(value);
		Piece(raw, raw + (value < 0) + NumberText::Digits(magnitude));
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_uint64(uint64_t value, const char *raw) {
		Piece(raw, raw + NumberText::Digits(value));
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_double(double value, const char *) {
		Interrupt();
		writer.Double(value);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_bool(bool value) {
		Interrupt();
		writer.Boolean(value);
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_null() {
		Interrupt();
		writer.Null();
		return simdjson::SUCCESS;
	}

private:
	simdjson_inline bool InDocument(std::string_view text) const {
		return text.data() >= input && text.data() < input_end;
	}
	simdjson_inline void Flush() {
		if (run_begin) {
			writer.Items(std::string_view(run_begin, NumericCast<idx_t>(run_end - run_begin)), run_items);
			run_begin = nullptr;
		}
	}
	simdjson_inline void Interrupt() {
		keyed = false;
		Flush();
		if (key_text.data()) {
			writer.Key(key_text, true);
			key_text = std::string_view();
		}
	}
	simdjson_inline void Piece(const char *begin, const char *end) {
		if (!joined || depth == 0 || keyed) {
			Interrupt();
			writer.Raw(std::string_view(begin, NumericCast<idx_t>(end - begin)));
			return;
		}
		if (key_text.data()) {
			const auto key = key_text;
			key_text = std::string_view();
			if (begin != key.data() + key.size() + 2) {
				Flush();
				writer.Key(key, true);
				writer.Raw(std::string_view(begin, NumericCast<idx_t>(end - begin)));
				return;
			}
			begin = key.data() - 1;
		}
		if (run_begin && begin == run_end + 1 && *run_end == ',') {
			run_end = end;
			run_items++;
			return;
		}
		Flush();
		run_begin = begin;
		run_end = end;
		run_items = 1;
	}

	JSONStringWriter &writer;
	const char *input;
	const char *input_end;
	bool joined;
	bool keyed = false;
	idx_t depth = 0;
	std::string_view key_text;
	const char *run_begin = nullptr;
	const char *run_end = nullptr;
	uint32_t run_items = 0;
};

class JSONCompactVisitor {
public:
	JSONCompactVisitor(const char *start, const char *input_p, idx_t len, JSONWriteFlags flags_p)
	    : cursor(start), input(input_p), input_end(input_p + len), flags(flags_p) {
	}

	const char *End() const {
		return cursor;
	}

	simdjson_inline simdjson::error_code on_object_start() {
		return Open('{');
	}
	simdjson_inline simdjson::error_code on_object_end(uint32_t) {
		return Close('}');
	}
	simdjson_inline simdjson::error_code on_array_start() {
		return Open('[');
	}
	simdjson_inline simdjson::error_code on_array_end(uint32_t) {
		return Close(']');
	}
	simdjson_inline simdjson::error_code on_key(std::string_view key) {
		const char *next = Next();
		if (!InDocument(key) || next != key.data() - 1) {
			return simdjson::INCORRECT_TYPE;
		}
		cursor = key.data() + key.size() + 1;
		after_key = true;
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code on_string(std::string_view value) {
		if (!InDocument(value)) {
			return simdjson::INCORRECT_TYPE;
		}
		return Token(value.data() - 1, value.data() + value.size() + 1);
	}
	simdjson_inline simdjson::error_code on_int64(int64_t value, const char *raw) {
		if ((raw[0] == '-') != (value < 0)) {
			return simdjson::INCORRECT_TYPE;
		}
		const auto magnitude = value < 0 ? 0 - static_cast<uint64_t>(value) : static_cast<uint64_t>(value);
		return Token(raw, raw + (value < 0) + NumberText::Digits(magnitude));
	}
	simdjson_inline simdjson::error_code on_uint64(uint64_t value, const char *raw) {
		return Token(raw, raw + NumberText::Digits(value));
	}
	simdjson_inline simdjson::error_code on_double(double value, const char *raw) {
		char text[JSONStringWriter::MAX_DOUBLE_LENGTH];
		const char *end = JSONStringWriter::WriteDouble(text, value, flags);
		if (!end) {
			return simdjson::INCORRECT_TYPE;
		}
		const auto size = NumericCast<idx_t>(end - text);
		if (memcmp(raw, text, size) != 0 || NumberByte(raw[size])) {
			return simdjson::INCORRECT_TYPE;
		}
		return Token(raw, raw + size);
	}
	simdjson_inline simdjson::error_code on_bool(bool value) {
		return Literal(value ? std::string_view("true") : std::string_view("false"));
	}
	simdjson_inline simdjson::error_code on_null() {
		return Literal(JSONStringWriter::NULL_TEXT);
	}

private:
	simdjson_inline bool InDocument(std::string_view text) const {
		return text.data() >= input && text.data() < input_end;
	}
	static bool NumberByte(char c) {
		return StringUtil::CharacterIsDigit(c) || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-';
	}
	simdjson_inline const char *Next() const {
		if (after_key) {
			return *cursor == ':' ? cursor + 1 : nullptr;
		}
		if (first) {
			return cursor;
		}
		return *cursor == ',' ? cursor + 1 : nullptr;
	}
	simdjson_inline simdjson::error_code Token(const char *begin, const char *end) {
		if (Next() != begin) {
			return simdjson::INCORRECT_TYPE;
		}
		cursor = end;
		first = false;
		after_key = false;
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code Literal(std::string_view text) {
		const char *begin = Next();
		if (!begin || memcmp(begin, text.data(), text.size()) != 0) {
			return simdjson::INCORRECT_TYPE;
		}
		return Token(begin, begin + text.size());
	}
	simdjson_inline simdjson::error_code Open(char bracket) {
		const char *begin = Next();
		if (!begin || *begin != bracket) {
			return simdjson::INCORRECT_TYPE;
		}
		cursor = begin + 1;
		first = true;
		after_key = false;
		return simdjson::SUCCESS;
	}
	simdjson_inline simdjson::error_code Close(char bracket) {
		if (*cursor != bracket) {
			return simdjson::INCORRECT_TYPE;
		}
		cursor++;
		first = false;
		return simdjson::SUCCESS;
	}

	const char *cursor;
	const char *input;
	const char *input_end;
	JSONWriteFlags flags;
	bool first = true;
	bool after_key = false;
};

struct JSONCheckVisitor {
	simdjson::error_code on_object_start() {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_object_end(uint32_t) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_array_start() {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_array_end(uint32_t) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_key(std::string_view) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_string(std::string_view) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_int64(int64_t, const char *) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_uint64(uint64_t, const char *) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_double(double, const char *) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_bool(bool) {
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_null() {
		return simdjson::SUCCESS;
	}
};

struct JSONRootSizeVisitor : JSONCheckVisitor {
	simdjson::error_code on_object_start() {
		depth++;
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_object_end(uint32_t count) {
		return Close(count);
	}
	simdjson::error_code on_array_start() {
		depth++;
		return simdjson::SUCCESS;
	}
	simdjson::error_code on_array_end(uint32_t count) {
		return Close(count);
	}

	simdjson::error_code Close(uint32_t count) {
		if (--depth == 0) {
			root_size = count;
		}
		return simdjson::SUCCESS;
	}

	idx_t depth = 0;
	optional_idx root_size;
};

template <class VALUE>
static simdjson::error_code ReadJSONNumberOf(VALUE &value, std::string_view token, JSONReadFlags flags,
                                             JSONNumberRaw raw, JSONNumber &result) {
	const bool special_sign = token.size() > 1 && token[0] == '-' && !StringUtil::CharacterIsDigit(token[1]);
	if (special_sign && HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN) && ParseJSONInfOrNan(token, result.real)) {
		result.kind = JSONNumberKind::DOUBLE;
		return simdjson::SUCCESS;
	}
	if (raw == JSONNumberRaw::UNCHECKED) {
		result.kind = JSONNumberKind::RAW;
		return simdjson::SUCCESS;
	}
	ondemand::number number;
	const auto error = value.get_number().get(number);
	if (error == simdjson::BIGINT_ERROR || error == simdjson::NUMBER_ERROR) {
		double real;
		const auto parsed =
		    TextParse::Float<TextForm::Json>(token.data(), token.size(), token.data() + token.size(), '.', real);
		if (parsed.failure != TextFailure::NONE && parsed.failure != TextFailure::RANGE) {
			return simdjson::NUMBER_ERROR;
		}
		const bool overflow = std::isinf(real);
		const bool big = error == simdjson::BIGINT_ERROR || overflow;
		if (HasFlag(flags, JSONReadFlags::NUMBER_AS_RAW) || (big && HasFlag(flags, JSONReadFlags::BIGNUM_AS_RAW))) {
			result.kind = JSONNumberKind::RAW;
			return simdjson::SUCCESS;
		}
		if (overflow && !HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN)) {
			return simdjson::NUMBER_ERROR;
		}
		result.kind = JSONNumberKind::DOUBLE;
		result.real = real;
		return simdjson::SUCCESS;
	}
	if (error) {
		return error;
	}
	if (raw == JSONNumberRaw::CHECKED) {
		result.kind = JSONNumberKind::RAW;
		return simdjson::SUCCESS;
	}
	switch (number.get_number_type()) {
	case ondemand::number_type::signed_integer:
		result.kind = JSONNumberKind::SIGNED;
		result.signed_integer = number.get_int64();
		return simdjson::SUCCESS;
	case ondemand::number_type::unsigned_integer:
		result.kind = JSONNumberKind::UNSIGNED;
		result.unsigned_integer = number.get_uint64();
		return simdjson::SUCCESS;
	default:
		result.kind = JSONNumberKind::DOUBLE;
		result.real = number.get_double();
		return simdjson::SUCCESS;
	}
}

simdjson::error_code ReadJSONNumber(ondemand::value &value, std::string_view token, JSONReadFlags flags,
                                    JSONNumberRaw raw, JSONNumber &result) {
	return ReadJSONNumberOf(value, token, flags, raw, result);
}

template <class VALUE>
static simdjson::error_code BuildJSONNumber(VALUE &value, JSONBuildContext &context) {
	std::string_view token;
	if (auto error = JSONRawToken(value, token)) {
		return error;
	}
	token = TrimJSONToken(token);
	JSONNumber number;
	const auto raw =
	    HasFlag(context.flags, JSONReadFlags::NUMBER_AS_RAW) ? JSONNumberRaw::CHECKED : JSONNumberRaw::NEVER;
	if (auto error = ReadJSONNumberOf(value, token, context.flags, raw, number)) {
		return error;
	}
	if (number.kind == JSONNumberKind::RAW) {
		context.nodes.push_back(context.MakeString(JSONValueType::RAW, token));
		return simdjson::SUCCESS;
	}
	JSONNode node;
	switch (number.kind) {
	case JSONNumberKind::SIGNED:
		node = MakeJSONNode(JSONValueType::SIGNED_INTEGER);
		node.signed_integer = number.signed_integer;
		break;
	case JSONNumberKind::UNSIGNED:
		node = MakeJSONNode(JSONValueType::UNSIGNED_INTEGER);
		node.unsigned_integer = number.unsigned_integer;
		break;
	default:
		node = MakeJSONNode(JSONValueType::DOUBLE);
		node.real = number.real;
		break;
	}
	context.nodes.push_back(node);
	return simdjson::SUCCESS;
}

template <class VALUE>
static simdjson::error_code BuildJSONInfOrNan(VALUE &value, JSONBuildContext &context, simdjson::error_code error) {
	std::string_view token;
	double special;
	if (!HasFlag(context.flags, JSONReadFlags::ALLOW_INF_AND_NAN) || JSONRawToken(value, token) ||
	    !ParseJSONInfOrNan(token, special)) {
		return error;
	}
	auto node = MakeJSONNode(JSONValueType::DOUBLE);
	node.real = special;
	context.nodes.push_back(node);
	return simdjson::SUCCESS;
}

template <class VALUE>
static simdjson::error_code StartJSONValue(VALUE &value, JSONBuildContext &context) {
	auto &nodes = context.nodes;
	const bool replace = HasFlag(context.flags, JSONReadFlags::ALLOW_INVALID_UNICODE);
	ondemand::json_type type;
	if (value.type().get(type)) {
		return simdjson::INCORRECT_TYPE;
	}
	switch (type) {
	case ondemand::json_type::object: {
		ondemand::object object;
		if (auto error = value.get_object().get(object)) {
			return error;
		}
		JSONBuildFrame frame {nodes.size(), 0, true, {}, {}};
		if (auto error = std::move(object).begin().get(frame.member)) {
			return error;
		}
		nodes.push_back(MakeJSONNode(JSONValueType::OBJECT));
		context.frames.push_back(frame);
		return simdjson::SUCCESS;
	}
	case ondemand::json_type::array: {
		ondemand::array array;
		if (auto error = value.get_array().get(array)) {
			return error;
		}
		JSONBuildFrame frame {nodes.size(), 0, false, {}, {}};
		if (auto error = std::move(array).begin().get(frame.element)) {
			return error;
		}
		nodes.push_back(MakeJSONNode(JSONValueType::ARRAY));
		context.frames.push_back(frame);
		return simdjson::SUCCESS;
	}
	case ondemand::json_type::string: {
		std::string_view text;
		if (auto error = value.get_string(replace).get(text)) {
			return error;
		}
		nodes.push_back(context.MakeString(JSONValueType::STRING, text));
		return simdjson::SUCCESS;
	}
	case ondemand::json_type::number:
		return BuildJSONNumber(value, context);
	case ondemand::json_type::boolean: {
		bool boolean;
		if (auto error = value.get_bool().get(boolean)) {
			std::string_view token;
			if (error != simdjson::INCORRECT_TYPE || JSONRawToken(value, token) || token.empty()) {
				return error;
			}
			return token[0] == 't' ? simdjson::T_ATOM_ERROR : simdjson::F_ATOM_ERROR;
		}
		auto node = MakeJSONNode(JSONValueType::BOOLEAN);
		node.boolean = boolean;
		nodes.push_back(node);
		return simdjson::SUCCESS;
	}
	case ondemand::json_type::null: {
		bool is_null = false;
		auto error = value.is_null().get(is_null);
		if (error && error != simdjson::INCORRECT_TYPE) {
			return error;
		}
		if (!is_null) {
			return BuildJSONInfOrNan(value, context, simdjson::N_ATOM_ERROR);
		}
		nodes.push_back(MakeJSONNode(JSONValueType::JSON_NULL));
		return simdjson::SUCCESS;
	}
	default:
		return BuildJSONInfOrNan(value, context, simdjson::TAPE_ERROR);
	}
}

static void AdvanceJSONFrame(JSONBuildFrame &frame) {
	if (frame.object) {
		++frame.member;
	} else {
		++frame.element;
	}
}

template <class VALUE>
static simdjson::error_code BuildJSONValue(VALUE &root, JSONBuildContext &context) {
	auto &nodes = context.nodes;
	auto &frames = context.frames;
	const bool replace = HasFlag(context.flags, JSONReadFlags::ALLOW_INVALID_UNICODE);
	if (auto error = StartJSONValue(root, context)) {
		return error;
	}
	while (!frames.empty()) {
		auto &frame = frames.back();
		const bool more =
		    frame.object ? frame.member != ondemand::object_iterator {} : frame.element != ondemand::array_iterator {};
		if (!more) {
			auto &node = nodes[frame.index];
			node.size = frame.count;
			node.nodes = nodes.size() - frame.index;
			frames.pop_back();
			if (!frames.empty()) {
				AdvanceJSONFrame(frames.back());
			}
			continue;
		}
		frame.count++;
		const auto depth = frames.size();
		if (frame.object) {
			ondemand::field field;
			if (auto error = (*frame.member).get(field)) {
				return error;
			}
			std::string_view key;
			if (auto error = field.unescaped_key(replace).get(key)) {
				return error;
			}
			nodes.push_back(context.MakeString(JSONValueType::STRING, key));
			if (auto error = StartJSONValue(field.value(), context)) {
				return error;
			}
		} else {
			ondemand::value child;
			if (auto error = (*frame.element).get(child)) {
				return error;
			}
			if (auto error = StartJSONValue(child, context)) {
				return error;
			}
		}
		if (frames.size() == depth) {
			AdvanceJSONFrame(frames.back());
		}
	}
	return simdjson::SUCCESS;
}

static const char *JSONErrorMessage(simdjson::error_code error) {
	switch (error) {
	case simdjson::EMPTY:
		return "input data is empty";
	case simdjson::UTF8_ERROR:
		return "invalid utf-8 encoding in string";
	case simdjson::STRING_ERROR:
		return "invalid escaped sequence in string";
	case simdjson::UNESCAPED_CHARS:
		return "unexpected control character in string";
	case simdjson::INCOMPLETE_ARRAY_OR_OBJECT:
		return "unexpected end of data";
	case simdjson::NUMBER_ERROR:
	case simdjson::BIGINT_ERROR:
		return "invalid number";
	case simdjson::T_ATOM_ERROR:
		return "invalid literal, expected 'true'";
	case simdjson::F_ATOM_ERROR:
		return "invalid literal, expected 'false'";
	case simdjson::N_ATOM_ERROR:
		return "invalid literal, expected 'null'";
	case simdjson::INCORRECT_TYPE:
		return "unexpected character, expected a JSON value";
	case simdjson::DEPTH_ERROR:
		return "the document is nested too deeply";
	case simdjson::CAPACITY:
		return "the document is too large";
	case simdjson::TRAILING_CONTENT:
		return "unexpected content after document";
	default:
		return "unexpected character";
	}
}

static optional_idx ParseInto(JSONTreeParserState &st, JSONReadFlags flags, const char *data, idx_t len, idx_t readable,
                              bool append, bool borrowed, JSONParseError &error,
                              optional_ptr<idx_t> consumed = nullptr);

JSONTreeParser::JSONTreeParser(JSONReadFlags flags_p, Allocator &allocator)
    : flags(flags_p), state(make_uniq<JSONTreeParserState>(allocator)) {
	SetFlags(flags_p);
}

JSONTreeParser::~JSONTreeParser() = default;
JSONTreeParser::JSONTreeParser(JSONTreeParser &&other) noexcept = default;
JSONTreeParser &JSONTreeParser::operator=(JSONTreeParser &&other) noexcept = default;

void JSONTreeParser::SetFlags(JSONReadFlags flags_p) {
	flags = flags_p;
}

void JSONTreeParser::SetUtf8Replacement(std::string_view replacement) {
	state->utf8_replacement = replacement;
}

idx_t JSONTreeParser::NodeCount() const {
	return state->nodes.size();
}

void JSONTreeParser::Clear() {
	state->nodes.clear();
	state->strings.Reset();
}

const JSONNode *JSONTreeParser::Node(idx_t index) const {
	return state->nodes.data() + index;
}

const JSONNode *JSONTreeParser::Parse(const char *data, idx_t len, JSONParseError &error) {
	state->nodes.clear();
	auto root = ParseInto(*state, flags, data, len, len, false, false, error);
	return root.IsValid() ? state->nodes.data() + root.GetIndex() : nullptr;
}

const JSONNode *JSONTreeParser::ParseBorrowed(const char *data, idx_t len, JSONParseError &error) {
	state->nodes.clear();
	auto root = ParseInto(*state, flags, data, len, len, false, true, error);
	return root.IsValid() ? state->nodes.data() + root.GetIndex() : nullptr;
}

optional_idx JSONTreeParser::ParseAppend(const char *data, idx_t len, JSONParseError &error) {
	return ParseInto(*state, flags, data, len, len, true, false, error);
}

optional_idx JSONTreeParser::ParseAppendBorrowed(const char *data, idx_t len, JSONParseError &error) {
	return ParseInto(*state, flags, data, len, len, true, true, error);
}

optional_idx JSONTreeParser::ParseAppend(const char *data, idx_t len, idx_t readable, JSONParseError &error) {
	return ParseInto(*state, flags, data, len, readable, true, false, error);
}

const JSONNode *JSONTreeParser::ParsePrefix(const char *data, idx_t len, idx_t &consumed, JSONParseError &error) {
	state->nodes.clear();
	auto root = ParseInto(*state, flags, data, len, len, false, false, error, &consumed);
	return root.IsValid() ? state->nodes.data() + root.GetIndex() : nullptr;
}

static simdjson::error_code DiagnoseJSONRoot(const char *data, idx_t len, JSONReadFlags flags,
                                             simdjson::error_code code, idx_t &position) {
	const idx_t start = JsonSkipSpace(data, len, 0);
	if (start == len) {
		return code;
	}
	const std::string_view rest(data + start, len - start);
	const auto literal = [&](std::string_view keyword, simdjson::error_code atom_error) {
		const bool complete = rest.size() >= keyword.size() && rest.substr(0, keyword.size()) == keyword &&
		                      (rest.size() == keyword.size() || !StringUtil::CharacterIsAlpha(rest[keyword.size()]));
		if (complete) {
			return code;
		}
		position = start;
		return atom_error;
	};
	switch (rest[0]) {
	case 't':
		return literal("true", simdjson::T_ATOM_ERROR);
	case 'f':
		return literal("false", simdjson::F_ATOM_ERROR);
	case 'n':
		return literal("null", simdjson::N_ATOM_ERROR);
	case '{':
	case '[':
	case '"':
	case '-':
		return code;
	case 'N':
	case 'I':
	case '+':
		if (HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN)) {
			return code;
		}
		break;
	default:
		if (StringUtil::CharacterIsDigit(rest[0])) {
			return code;
		}
		break;
	}
	position = start;
	return simdjson::INCORRECT_TYPE;
}

static optional_idx JSONEscapeUnit(const char *data, idx_t len, idx_t pos) {
	if (pos + 6 > len || data[pos] != '\\' || data[pos + 1] != 'u') {
		return optional_idx();
	}
	idx_t unit = 0;
	for (idx_t i = pos + 2; i < pos + 6; i++) {
		const int digit = Blob::HEX_MAP[static_cast<uint8_t>(data[i])];
		if (digit < 0) {
			return optional_idx();
		}
		unit = unit * 16 + static_cast<idx_t>(digit);
	}
	return unit;
}

static optional_idx JSONStringFault(const char *data, idx_t len, const char *&message) {
	bool in_string = false;
	for (idx_t i = 0; i < len; i++) {
		const auto c = static_cast<uint8_t>(data[i]);
		if (!in_string || c == '"') {
			in_string = c == '"' ? !in_string : in_string;
			continue;
		}
		if (c < 0x20) {
			message = "unexpected control character in string";
			return i;
		}
		if (c != '\\' || i + 1 >= len) {
			continue;
		}
		switch (data[i + 1]) {
		case '"':
		case '\\':
		case '/':
		case 'b':
		case 'f':
		case 'n':
		case 'r':
		case 't':
			i++;
			continue;
		case 'u':
			break;
		default:
			message = "invalid escaped sequence in string";
			return i;
		}
		const auto unit = JSONEscapeUnit(data, len, i);
		if (!unit.IsValid()) {
			message = "invalid escaped sequence in string";
			return i;
		}
		if (unit.GetIndex() >= 0xDC00 && unit.GetIndex() <= 0xDFFF) {
			message = "invalid high surrogate in string";
			return i;
		}
		if (unit.GetIndex() >= 0xD800 && unit.GetIndex() <= 0xDBFF) {
			const auto low = JSONEscapeUnit(data, len, i + 6);
			if (!low.IsValid() || low.GetIndex() < 0xDC00 || low.GetIndex() > 0xDFFF) {
				message = "no low surrogate in string";
				return i;
			}
			i += 6;
		}
		i += 5;
	}
	return optional_idx();
}

static optional_idx JSONParseFailure(JSONParseError &error, const char *message, idx_t position) {
	error.has_error = true;
	error.message = message;
	error.position = position;
	return optional_idx();
}

static optional_idx RootContainerEnd(const char *data, idx_t len) {
	const idx_t pos = JsonSkipSpace(data, len, 0);
	if (pos == len || (data[pos] != '[' && data[pos] != '{')) {
		return optional_idx();
	}
	const idx_t end = JsonContainerEnd(data + pos, len - pos);
	return end == DConstants::INVALID_INDEX ? optional_idx() : optional_idx(pos + end);
}

static void FindJSONLenientTokens(const char *data, idx_t len, vector<idx_t> &commas, vector<idx_t> *words,
                                  char *copy = nullptr) {
	commas.clear();
	if (words) {
		words->clear();
	}
	uint64_t escape_carry = 0;
	uint64_t in_string = 0;
	char previous = '[';
	optional_idx pending;
	ScanJsonBlocks(data, len, escape_carry, in_string, [&](const JsonBlock &block) {
		const idx_t offset = block.offset;
		if (copy) {
			memcpy(copy + offset, data + offset, MinValue<idx_t>(CSV_BLOCK_BYTES, len - offset));
		}
		const uint64_t significant = ~block.vector.EqualAny(' ', '\n', '\r', '\t') & block.valid;
		const uint64_t outside = ~(block.strings | block.quotes);
		const uint64_t closers = block.Marks(']', '}') & outside;
		if (pending.IsValid() && significant) {
			if ((closers >> std::countr_zero(significant)) & 1) {
				commas.push_back(pending.GetIndex());
			}
			pending = optional_idx();
		}
		const uint64_t comma_bits = block.Marks(',') & outside;
#ifdef __BMI2__
		if (comma_bits) {
			const uint64_t blockers = (block.Marks('[', '{', ':') & outside) | comma_bits;
			const bool previous_blocks = previous == '[' || previous == '{' || previous == ',' || previous == ':';
			const uint64_t eligible = _pext_u64(comma_bits, significant) &
			                          ~((_pext_u64(blockers, significant) << 1) | (previous_blocks ? 1 : 0));
			for (uint64_t found = _pdep_u64(eligible & (_pext_u64(closers, significant) >> 1), significant); found;
			     found &= found - 1) {
				commas.push_back(offset + std::countr_zero(found));
			}
			const int last = std::popcount(significant) - 1;
			if ((eligible >> last) & 1) {
				pending = offset + 63 - std::countl_zero(significant);
			}
		}
#else
		    for (uint64_t bits = comma_bits; bits; bits &= bits - 1) {
			    const auto bit = std::countr_zero(bits);
			    const uint64_t before = significant & ((uint64_t(1) << bit) - 1);
			    const char prior = before ? data[offset + 63 - std::countl_zero(before)] : previous;
			    if (prior == '[' || prior == '{' || prior == ',' || prior == ':') {
				    continue;
			    }
			    const uint64_t after = bit == 63 ? 0 : significant & (~uint64_t(0) << (bit + 1));
			    if (!after) {
				    pending = offset + bit;
			    } else if ((closers >> std::countr_zero(after)) & 1) {
				    commas.push_back(offset + bit);
			    }
		    }
#endif
		if (words) {
			for (uint64_t starts = block.Marks('N', 'n', 'I', 'i') & outside; starts; starts &= starts - 1) {
				words->push_back(offset + std::countr_zero(starts));
			}
		}
		if (significant) {
			previous = data[offset + 63 - std::countl_zero(significant)];
		}
		return true;
	});
}

bool CopyWithoutJSONTrailingCommas(const char *data, idx_t len, char *out, vector<idx_t> &commas) {
	FindJSONLenientTokens(data, len, commas, nullptr, out);
	for (const auto comma : commas) {
		out[comma] = ' ';
	}
	return !commas.empty();
}

static bool HasJSONByteOrderMark(const char *data, idx_t len) {
	return StringUtil::StartsWithBOM(std::string_view(data, len));
}

bool PadWithoutJSONTrailingCommas(std::string_view input, string &buffer, vector<idx_t> &commas) {
	bool found = false;
	buffer.resize_and_overwrite(input.size() + JSONTreeParser::PADDING, [&](char *out, size_t size) {
		found = CopyWithoutJSONTrailingCommas(input.data(), input.size(), out, commas);
		memset(out + input.size(), 0, JSONTreeParser::PADDING);
		return size;
	});
	return found;
}

static bool RemoveTrailingCommas(JSONTreeParserState &st, const char *data, idx_t len) {
	return PadWithoutJSONTrailingCommas(std::string_view(data, len), st.uncommaed, st.commas);
}

static bool JSONWordByte(char c) {
	return StringUtil::CharacterIsAlpha(c);
}

static const char *StrictJSONCopy(JSONTreeParserState &st, JSONReadFlags flags, const char *data, idx_t len) {
	const bool nan = HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN);
	const bool commas_allowed = HasFlag(flags, JSONReadFlags::ALLOW_TRAILING_COMMAS);
	if (!nan && !commas_allowed) {
		return data;
	}
	FindJSONLenientTokens(data, len, st.commas, nan ? &st.words : nullptr);
	bool copied = false;
	const auto copy = [&]() {
		if (!copied) {
			st.checked.assign(data, len);
			copied = true;
		}
	};
	if (commas_allowed) {
		for (const auto comma : st.commas) {
			copy();
			st.checked[comma] = ' ';
		}
	}
	if (nan) {
		for (const auto begin : st.words) {
			if (begin > 0 && JSONWordByte(data[begin - 1])) {
				continue;
			}
			idx_t end = begin;
			while (end < len && JSONWordByte(data[end])) {
				end++;
			}
			double value;
			if (!ParseJSONInfOrNan(std::string_view(data + begin, end - begin), value)) {
				continue;
			}
			copy();
			st.checked[begin] = '0';
			memset(&st.checked[begin + 1], ' ', end - begin - 1);
		}
	}
	return copied ? st.checked.data() : data;
}

static const char *LenientJSONInput(JSONTreeParserState &st, JSONReadFlags flags, const char *data, idx_t len) {
	if (!st.lenient || !HasFlag(flags, JSONReadFlags::ALLOW_TRAILING_COMMAS) || !RemoveTrailingCommas(st, data, len)) {
		return data;
	}
	return st.uncommaed.data();
}

static optional_idx ParseCleanJSON(JSONTreeParserState &st, JSONReadFlags flags, const char *data, idx_t len,
                                   idx_t readable, bool append, bool borrowed, JSONParseError &error,
                                   optional_ptr<idx_t> consumed, const char *original = nullptr);

static optional_idx ParseInto(JSONTreeParserState &st, JSONReadFlags flags, const char *data, idx_t len, idx_t readable,
                              bool append, bool borrowed, JSONParseError &error, optional_ptr<idx_t> consumed) {
	if (HasJSONByteOrderMark(data, len)) {
		return JSONParseFailure(error, "byte order mark (BOM) is not supported", 0);
	}
	if (HasFlag(flags, JSONReadFlags::ALLOW_INVALID_UNICODE) && !simdutf::validate_utf8(data, len)) {
		st.cleaned.clear();
		RepairUtf8(data, len, st.utf8_replacement, st.cleaned);
		data = st.cleaned.data();
		len = st.cleaned.size();
		readable = len;
		borrowed = false;
	}
	const idx_t padded = len + JSONTreeParser::PADDING;
	const char *original = borrowed ? data : nullptr;
	const char *lenient = LenientJSONInput(st, flags, data, len);
	if (lenient != data) {
		return ParseCleanJSON(st, flags, lenient, len, padded, append, borrowed, error, consumed, original);
	}
	auto root = ParseCleanJSON(st, flags, data, len, readable, append, borrowed, error, consumed);
	if (!root.IsValid() && HasFlag(flags, JSONReadFlags::ALLOW_TRAILING_COMMAS) &&
	    RemoveTrailingCommas(st, data, len)) {
		JSONParseError retry;
		root = ParseCleanJSON(st, flags, st.uncommaed.data(), len, padded, append, borrowed, retry, consumed, original);
		error = retry;
		st.lenient = root.IsValid();
	}
	return root;
}

static const char *PadJSONInput(JSONTreeParserState &st, const char *data, idx_t len) {
	const idx_t readable = len + JSONTreeParser::PADDING;
	if (readable > st.input.GetSize()) {
		st.input = st.buffers.allocator.Allocate(MaxValue<idx_t>(readable, st.input.GetSize() * 2));
	}
	auto input = char_ptr_cast(st.input.get());
	CopyPaddedJSON(input, data, len);
	return input;
}

static optional_idx ParseCleanJSON(JSONTreeParserState &st, JSONReadFlags flags, const char *data, idx_t len,
                                   idx_t readable, bool append, bool borrowed, JSONParseError &error,
                                   optional_ptr<idx_t> consumed, const char *original) {
	if (readable < len + JSONTreeParser::PADDING) {
		if (!borrowed || !JSONPaddingReadable(data, len)) {
			if (borrowed && !original) {
				original = data;
			}
			data = PadJSONInput(st, data, len);
		}
		readable = len + JSONTreeParser::PADDING;
	}

	const idx_t root = st.nodes.size();
	st.frames.clear();
	JSONBuildContext context {flags, st.nodes,   st.frames, append ? &st.strings : nullptr,
	                          data,  data + len, borrowed,  original};
	const bool visitable = !consumed && !HasFlag(flags, JSONReadFlags::NUMBER_AS_RAW);
	if (visitable && len <= ondemand::parser::MAX_ONE_PASS_VISIT) {
		JSONNodeVisitor visitor(context, st.open, len);
		const auto code = st.parser.visit(simdjson::padded_string_view(data, len, readable), visitor);
		st.buffers.ThrowIfFailed(code);
		if (!code) {
			visitor.Finish();
			return root;
		}
		st.nodes.resize(root);
		st.frames.clear();
	}
	ondemand::document document;
	auto code = st.parser.iterate(data, len, readable).get(document);
	st.buffers.ThrowIfFailed(code);
	if (!code && visitable && len > ondemand::parser::MAX_ONE_PASS_VISIT) {
		JSONNodeVisitor visitor(context, st.open, len);
		if (!document.visit(visitor)) {
			visitor.Finish();
			return root;
		}
		st.nodes.resize(root);
	}
	const bool started = !code;
	std::string_view root_token;
	if (!code) {
		code = document.raw_json_token().get(root_token);
	}
	if (!code) {
		code = BuildJSONValue(document, context);
	}
	if (!code && consumed) {
		const char *end = root_token.data() + root_token.size();
		if (st.nodes[root].IsContainer()) {
			const char *location;
			end = document.at_end() || document.current_location().get(location) ? data + len : location;
		}
		*consumed = NumericCast<idx_t>(end - data);
	}
	if (!code && !consumed) {
		const bool trailing =
		    st.nodes[root].IsContainer() ? !document.at_end() : root_token.data() + root_token.size() < data + len;
		if (trailing) {
			code = simdjson::TRAILING_CONTENT;
		}
	}
	if (code == simdjson::INCOMPLETE_ARRAY_OR_OBJECT && !consumed) {
		const auto root_end = RootContainerEnd(data, len);
		if (root_end.IsValid() && root_end.GetIndex() < len) {
			st.nodes.resize(root);
			const auto prefix_flags = static_cast<JSONReadFlags>(
			    static_cast<uint32_t>(flags) & ~static_cast<uint32_t>(JSONReadFlags::ALLOW_INVALID_UNICODE));
			auto prefix =
			    ParseInto(st, prefix_flags, data, root_end.GetIndex(), readable, append, borrowed, error, nullptr);
			if (!prefix.IsValid()) {
				return prefix;
			}
			st.nodes.resize(root);
			return JSONParseFailure(error, JSONErrorMessage(simdjson::TRAILING_CONTENT),
			                        JsonSkipSpace(data, len, root_end.GetIndex()));
		}
	}
	if (code) {
		idx_t position = 0;
		const char *location;
		const bool scalar_root = !root_token.empty() && root_token[0] != '[' && root_token[0] != '{';
		if (code == simdjson::TRAILING_CONTENT && scalar_root) {
			position = JsonSkipSpace(data, len, NumericCast<idx_t>(root_token.data() + root_token.size() - data));
		} else if (started && !document.current_location().get(location)) {
			position = NumericCast<idx_t>(location - data);
		}
		code = DiagnoseJSONRoot(data, len, flags, code, position);
		if (code == simdjson::UNCLOSED_STRING || code == simdjson::INCOMPLETE_ARRAY_OR_OBJECT ||
		    (code != simdjson::EMPTY && position >= len)) {
			code = simdjson::INCOMPLETE_ARRAY_OR_OBJECT;
			position = len;
		}
		const char *message = code == simdjson::EMPTY && len == 0 ? "input length is 0" : JSONErrorMessage(code);
		if (code == simdjson::STRING_ERROR || code == simdjson::UNESCAPED_CHARS) {
			const auto fault = JSONStringFault(data, len, message);
			position = fault.IsValid() ? fault.GetIndex() : position;
		}
		st.nodes.resize(root);
		return JSONParseFailure(error, message, position);
	}
	return root;
}

static bool JSONVisitable(JSONReadFlags flags, const char *data, idx_t len) {
	constexpr auto rewritten =
	    static_cast<uint32_t>(JSONReadFlags::ALLOW_INVALID_UNICODE | JSONReadFlags::NUMBER_AS_RAW);
	return (static_cast<uint32_t>(flags) & rewritten) == 0 && !HasJSONByteOrderMark(data, len);
}

static const char *ReadableJSONInput(JSONTreeParserState &st, const char *data, idx_t len) {
	return data == st.uncommaed.data() || JSONPaddingReadable(data, len) ? data : PadJSONInput(st, data, len);
}

static simdjson::error_code IterateJSON(JSONTreeParserState &st, const char *input, idx_t len,
                                        ondemand::document &document) {
	const auto code = st.parser.iterate(input, len, len + JSONTreeParser::PADDING).get(document);
	st.buffers.ThrowIfFailed(code);
	return code;
}

template <class V>
static simdjson::error_code VisitJSON(JSONTreeParserState &st, const char *input, idx_t len, V &visitor) {
	const auto code = st.parser.visit(simdjson::padded_string_view(input, len, len + JSONTreeParser::PADDING), visitor);
	st.buffers.ThrowIfFailed(code);
	return code;
}

static simdjson::error_code ValidateJSON(JSONTreeParserState &st, const char *input, idx_t len,
                                         optional_ptr<optional_idx> root_size = nullptr) {
	if (len <= ondemand::parser::MAX_ONE_PASS_VISIT) {
		if (root_size) {
			JSONRootSizeVisitor sizer;
			const auto code = VisitJSON(st, input, len, sizer);
			*root_size = sizer.root_size;
			return code;
		}
		JSONCheckVisitor checker;
		return VisitJSON(st, input, len, checker);
	}
	ondemand::document document;
	if (auto error = IterateJSON(st, input, len, document)) {
		return error;
	}
	return document.validate();
}

simdjson::error_code FindJSONMember(ondemand::object &object, std::string_view key, bool escaped,
                                    ondemand::value &value, bool &found) {
	found = false;
	for (auto member : object) {
		ondemand::field field;
		if (auto error = std::move(member).get(field)) {
			return error;
		}
		JSONMemberKey name(field);
		bool equal;
		if (auto error = name.Equals(key, escaped, equal)) {
			return error;
		}
		if (equal) {
			value = field.value();
			found = true;
			return simdjson::SUCCESS;
		}
	}
	return simdjson::SUCCESS;
}

void JSONPathTrie::Clear() {
	size = 0;
	count = 0;
	NewNode(JSONPathStep {}, false);
}

idx_t JSONPathTrie::NewNode(const JSONPathStep &step, bool fold) {
	if (size == nodes.size()) {
		nodes.emplace_back();
	}
	auto &node = nodes[size];
	node.step = step;
	node.fold = fold;
	node.reverse = false;
	node.children.clear();
	node.key_children.clear();
	node.key_table.clear();
	node.min_key_size = 0;
	node.key_word = 0;
	node.index_children.clear();
	node.paths.clear();
	node.below.clear();
	node.max_index = 0;
	return size++;
}

bool JSONPathTrie::Add(const vector<JSONPathStep> &steps, bool fold, idx_t path) {
	idx_t node = 0;
	for (const auto &step : steps) {
		idx_t next = DConstants::INVALID_INDEX;
		for (const auto child : nodes[node].children) {
			const auto &known = nodes[child];
			if (known.step == step && known.fold == fold) {
				next = child;
				break;
			}
			if ((fold || known.fold) && known.step.is_key && step.is_key &&
			    StringUtil::CIEquals(known.step.key, step.key)) {
				return false;
			}
		}
		if (next == DConstants::INVALID_INDEX) {
			break;
		}
		node = next;
	}
	node = 0;
	for (const auto &step : steps) {
		idx_t next = DConstants::INVALID_INDEX;
		for (const auto child : nodes[node].children) {
			if (nodes[child].step == step && nodes[child].fold == fold) {
				next = child;
				break;
			}
		}
		if (next == DConstants::INVALID_INDEX) {
			next = NewNode(step, fold);
			nodes[node].children.push_back(next);
		}
		node = next;
	}
	nodes[node].paths.push_back(path);
	count++;
	return true;
}

void JSONPathTrie::Finish() {
	for (idx_t id = size; id-- > 0;) {
		auto &node = nodes[id];
		node.below = node.paths;
		const auto &key = node.step.key;
		if (node.step.is_key) {
			uint8_t word[SHORT_KEY] = {};
			memcpy(word, key.data(), MinValue(key.size(), SHORT_KEY));
			memcpy(&node.key_word, word, sizeof(node.key_word));
		}
		for (const auto child : node.children) {
			const auto &known = nodes[child];
			node.below.insert(node.below.end(), known.below.begin(), known.below.end());
			if (known.step.is_key) {
				node.key_children.push_back(child);
			}
			if (known.step.is_index) {
				node.index_children.push_back(child);
				if (known.step.reverse) {
					node.reverse = true;
				} else {
					node.max_index = MaxValue(node.max_index, known.step.index);
				}
			}
		}
		if (node.key_children.empty()) {
			continue;
		}
		node.min_key_size = NumericLimits<idx_t>::Maximum();
		for (const auto child : node.key_children) {
			node.min_key_size = MinValue(node.min_key_size, nodes[child].step.key.size());
		}
		if (node.key_children.size() <= LINEAR_KEYS) {
			continue;
		}
		node.key_table.assign(NextPowerOfTwo(node.key_children.size() * 2), 0);
		const idx_t mask = node.key_table.size() - 1;
		for (idx_t i = 0; i < node.key_children.size(); i++) {
			const auto &child = nodes[node.key_children[i]];
			idx_t slot = KeyHash(child.step.key.size(), child.key_word) >> 32 & mask;
			while (node.key_table[slot]) {
				slot = (slot + 1) & mask;
			}
			node.key_table[slot] = NumericCast<uint32_t>(i + 1);
		}
	}
}

struct JSONPathInput {
	const char *input;
	const char *original;
	idx_t len;
};

static simdjson::error_code OpenJSONPaths(JSONTreeParserState &st, JSONReadFlags flags, const char *data, idx_t len,
                                          bool validate, ondemand::document &document, JSONPathInput &opened) {
	const char *source = data;
	if (HasFlag(flags, JSONReadFlags::ALLOW_INVALID_UNICODE) && !simdutf::validate_utf8(data, len)) {
		st.cleaned.clear();
		RepairUtf8(data, len, st.utf8_replacement, st.cleaned);
		source = st.cleaned.data();
		len = st.cleaned.size();
	}
	const char *input = ReadableJSONInput(st, LenientJSONInput(st, flags, source, len), len);
	opened = {input, input == source ? nullptr : source, len};
	if (auto error = IterateJSON(st, input, len, document)) {
		return error;
	}
	if (validate) {
		const auto error = document.validate();
		st.buffers.ThrowIfFailed(error);
		return error;
	}
	return simdjson::SUCCESS;
}

template <class V>
[[gnu::always_inline]] static inline simdjson::error_code VisitJSONValue(ondemand::value &value, V &visitor,
                                                                         bool past) {
	return past ? value.visit_past(visitor) : value.visit(visitor);
}

template <class V>
[[gnu::always_inline]] static inline simdjson::error_code VisitJSONValue(ondemand::document &document, V &visitor,
                                                                         bool) {
	return document.visit(visitor);
}

template <class VALUE>
static simdjson::error_code BuildJSONNodes(JSONTreeParserState &st, JSONBuildContext &context, bool visit, bool past,
                                           VALUE &value, bool &consumed) {
	const idx_t root = st.nodes.size();
	simdjson::error_code error = simdjson::INCORRECT_TYPE;
	if (visit) {
		JSONNodeVisitor visitor(context, st.open, 0);
		error = VisitJSONValue(value, visitor, past);
		st.buffers.ThrowIfFailed(error);
		visitor.Finish();
	}
	if (!error) {
		return simdjson::SUCCESS;
	}
	st.nodes.resize(root);
	st.frames.clear();
	consumed = true;
	return BuildJSONValue(value, context);
}

template <class VALUE>
const JSONNode *JSONTreeParser::ParseValue(VALUE &value, const char *input, const char *input_end) {
	auto &st = *state;
	st.nodes.clear();
	st.frames.clear();
	JSONBuildContext context {flags, st.nodes, st.frames, nullptr, input, input_end, true, nullptr};
	bool consumed = false;
	if (BuildJSONNodes(st, context, !HasFlag(flags, JSONReadFlags::NUMBER_AS_RAW), false, value, consumed)) {
		st.nodes.clear();
		return nullptr;
	}
	return st.nodes.data();
}

template const JSONNode *JSONTreeParser::ParseValue<ondemand::value>(ondemand::value &value, const char *input,
                                                                     const char *input_end);

template <class WALK>
static bool WalkJSONPathsOrFail(JSONTreeParser &parser, JSONTreeParserState &st, JSONReadFlags flags, const char *data,
                                idx_t len, bool validate, JSONParseError &error, WALK &&walk) {
	if (HasJSONByteOrderMark(data, len)) {
		parser.Parse(data, len, error);
		return false;
	}
	for (idx_t attempt = 0; attempt < 2; attempt++) {
		st.nodes.clear();
		st.frames.clear();
		ondemand::document document;
		JSONPathInput opened;
		auto code = OpenJSONPaths(st, flags, data, len, attempt == 0 && validate, document, opened);
		if (!code) {
			code = walk(document, opened);
			st.buffers.ThrowIfFailed(code);
		}
		if (!code) {
			return true;
		}
		if (attempt == 0 && !parser.Parse(data, len, error)) {
			return false;
		}
	}
	throw InternalException("JSON that parses does not walk: %s", string(data, len));
}

simdjson::error_code WriteJSONValue(ondemand::value &value, JSONStringWriter &writer, const char *input,
                                    const char *input_end, bool past) {
	JSONWriteVisitor visitor(writer, input, NumericCast<idx_t>(input_end - input));
	return past ? value.visit_past(visitor) : value.visit(visitor);
}

bool JSONRewritePadded(JSONTreeParser &parser, JSONStringWriter &writer, const char *json, idx_t len, bool wrap,
                       AllocatedData &out, idx_t &size, JSONParseError &error) {
	const idx_t offset = wrap ? 1 : 0;
	const idx_t capacity = JSONStringWriter::RewriteReserve(len);
	auto &allocator = Allocator::DefaultAllocator();
	out = allocator.Allocate(capacity + 2 * offset + JSONTreeParser::PADDING);
	bool in_place;
	if (!JSONWriteInto(writer, char_ptr_cast(out.get()) + offset, capacity, in_place,
	                   [&]() { return parser.Write(json, len, writer, error); })) {
		return false;
	}
	size = writer.Size();
	if (!in_place) {
		out = allocator.Allocate(size + 2 * offset + JSONTreeParser::PADDING);
		memcpy(char_ptr_cast(out.get()) + offset, writer.View().data(), size);
	}
	if (wrap) {
		size = FinishWrappedJSON(char_ptr_cast(out.get()), size);
	} else {
		memset(char_ptr_cast(out.get()) + size, 0, JSONTreeParser::PADDING);
	}
	return true;
}

bool JSONTreeParser::Write(const char *data, idx_t len, JSONStringWriter &writer, JSONParseError &error) {
	auto &st = *state;
	writer.Clear();
	data = LenientJSONInput(st, flags, data, len);
	if (JSONVisitable(flags, data, len)) {
		const char *input = ReadableJSONInput(st, data, len);
		JSONWriteVisitor visitor(writer, input, len);
		if (!VisitJSON(st, input, len, visitor)) {
			return true;
		}
		writer.Clear();
	}
	auto root = Parse(data, len, error);
	if (!root) {
		return false;
	}
	writer.Value(*root);
	return true;
}

const char *JSONTypeName(JSONValueType type) {
	switch (type) {
	case JSONValueType::JSON_NULL:
		return "NULL";
	case JSONValueType::STRING:
		return "VARCHAR";
	case JSONValueType::ARRAY:
		return "ARRAY";
	case JSONValueType::OBJECT:
		return "OBJECT";
	case JSONValueType::BOOLEAN:
		return "BOOLEAN";
	case JSONValueType::UNSIGNED_INTEGER:
		return "UBIGINT";
	case JSONValueType::SIGNED_INTEGER:
		return "BIGINT";
	case JSONValueType::DOUBLE:
	case JSONValueType::RAW:
		return "DOUBLE";
	default:
		throw InternalException("Unexpected JSON value type in JSONTypeName");
	}
}

static constexpr bool JSON_STRICT_UPFRONT = true;

struct JSONPathContext {
	void Set(const JSONPathTrieNode &node, idx_t offset, idx_t size) {
		for (const auto path : node.paths) {
			matches.items[path] = {walk.row, offset, size};
		}
	}
	template <class VALUE, class V>
	[[gnu::always_inline]] simdjson::error_code Visit(VALUE &value, V &visitor, bool past) {
		const auto error = VisitJSONValue(value, visitor, past);
		st.buffers.ThrowIfFailed(error);
		whole = whole || (!error && std::is_same<VALUE, ondemand::document>::value);
		return error;
	}
	template <class VALUE>
	simdjson::error_code Node(VALUE &value, bool &consumed, const JSONNode *&node) {
		const idx_t root = st.nodes.size();
		if (auto error = BuildJSONNodes(st, build, false, false, value, consumed)) {
			return error;
		}
		node = &st.nodes[root];
		return simdjson::SUCCESS;
	}
	simdjson::error_code Validate(ondemand::value &value, bool past) {
		const auto error = past ? value.validate_past() : value.validate();
		st.buffers.ThrowIfFailed(error);
		return error;
	}
	simdjson::error_code Validate(ondemand::document &document, bool) {
		const auto error = document.validate();
		st.buffers.ThrowIfFailed(error);
		whole = whole || !error;
		return error;
	}
	template <class VALUE>
	simdjson::error_code Check(VALUE &value, bool past, bool &consumed) {
		if (!Validate(value, past)) {
			return simdjson::SUCCESS;
		}
		const JSONNode *node;
		return Node(value, consumed, node);
	}
	template <class VALUE>
	[[gnu::always_inline]] simdjson::error_code WriteText(VALUE &value, ondemand::json_type type, bool past,
	                                                      bool &consumed) {
		if constexpr (std::is_same<VALUE, ondemand::value>::value) {
			if (type == ondemand::json_type::string) {
				std::string_view content;
				if (JSONPlainString(value, content)) {
					writer.VerbatimString(content);
					return simdjson::SUCCESS;
				}
			} else if (type == ondemand::json_type::number) {
				const auto token = TrimJSONToken(value.raw_json_token());
				if (JSONCanonicalInteger(token)) {
					writer.Raw(token);
					return simdjson::SUCCESS;
				}
			}
		}
		return WriteValue(value, type, past, consumed);
	}
	template <class VALUE>
	[[gnu::noinline]] simdjson::error_code WriteValue(VALUE &value, ondemand::json_type type, bool past,
	                                                  bool &consumed) {
		if constexpr (std::is_same<VALUE, ondemand::value>::value) {
			if (visit && !writer.Pretty() &&
			    (type == ondemand::json_type::object || type == ondemand::json_type::array)) {
				const char *open = value.raw_json_token().data();
				JSONCompactVisitor compact(open, input, len, writer.Flags());
				if (!Visit(value, compact, past)) {
					writer.Raw(std::string_view(open, NumericCast<idx_t>(compact.End() - open)));
					return simdjson::SUCCESS;
				}
			}
		}
		const idx_t start = writer.Size();
		if (visit) {
			JSONWriteVisitor writing(writer, input, len);
			if (!Visit(value, writing, past)) {
				return simdjson::SUCCESS;
			}
			writer.Rewind(start);
		}
		const JSONNode *node;
		if (auto error = Node(value, consumed, node)) {
			return error;
		}
		writer.Value(*node);
		return simdjson::SUCCESS;
	}

	JSONTreeParserState &st;
	JSONBuildContext &build;
	JSONStringWriter &writer;
	JSONPathMatches &matches;
	const JSONPathTrieState &walk;
	const char *input;
	idx_t len;
	bool visit;
	bool replace;
	bool whole = false;
};

static bool JSONPlainText(ondemand::value &value, std::string_view &content) {
	return JSONPlainString(value, content);
}

static bool JSONPlainText(ondemand::document &, std::string_view &) {
	return false;
}

template <class VALUE>
static simdjson::error_code JSONNullValue(VALUE &value, bool &is_null) {
	is_null = false;
	const auto error = value.is_null().get(is_null);
	return error == simdjson::INCORRECT_TYPE ? simdjson::SUCCESS : error;
}

enum class JSONPathCheck : uint8_t { VALUE, NONE, ALL };

template <JSONPathOutput OUTPUT, JSONPathCheck CHECK>
struct JSONPathCapture;

template <JSONPathCheck CHECK>
struct JSONPathCapture<JSONPathOutput::JSON, CHECK> {
	template <class VALUE>
	simdjson::error_code Read(VALUE &value, ondemand::json_type type, bool past, const JSONPathTrieNode &node,
	                          bool &consumed) {
		const idx_t start = ctx.writer.Size();
		if (auto error = ctx.WriteText(value, type, past, consumed)) {
			return error;
		}
		ctx.Set(node, start, ctx.writer.Size() - start);
		return simdjson::SUCCESS;
	}

	JSONPathContext &ctx;
};

template <JSONPathCheck CHECK>
struct JSONPathCapture<JSONPathOutput::TEXT, CHECK> {
	template <class VALUE>
	simdjson::error_code Read(VALUE &value, ondemand::json_type type, bool past, const JSONPathTrieNode &node,
	                          bool &consumed) {
		const idx_t start = ctx.writer.Size();
		if (type == ondemand::json_type::string) {
			std::string_view content;
			if (!JSONPlainText(value, content)) {
				if (auto error = value.get_string(ctx.replace).get(content)) {
					return error;
				}
			}
			ctx.writer.Raw(content);
			ctx.Set(node, start, content.size());
			return simdjson::SUCCESS;
		}
		if (type == ondemand::json_type::null) {
			bool is_null;
			if (auto error = JSONNullValue(value, is_null)) {
				return error;
			}
			if (is_null) {
				return simdjson::SUCCESS;
			}
		}
		if (auto error = ctx.WriteText(value, type, past, consumed)) {
			return error;
		}
		ctx.Set(node, start, ctx.writer.Size() - start);
		return simdjson::SUCCESS;
	}

	JSONPathContext &ctx;
};

template <JSONPathCheck CHECK>
struct JSONPathCapture<JSONPathOutput::SCALAR, CHECK> {
	template <class VALUE>
	simdjson::error_code Read(VALUE &value, ondemand::json_type type, bool past, const JSONPathTrieNode &node,
	                          bool &consumed) {
		if (type == ondemand::json_type::object || type == ondemand::json_type::array) {
			if constexpr (CHECK == JSONPathCheck::NONE) {
				return simdjson::SUCCESS;
			}
			return ctx.Check(value, past, consumed);
		}
		if (type == ondemand::json_type::null) {
			bool is_null;
			if (auto error = JSONNullValue(value, is_null)) {
				return error;
			}
			if (is_null) {
				return simdjson::SUCCESS;
			}
		}
		const idx_t start = ctx.writer.Size();
		if (auto error = ctx.WriteText(value, type, past, consumed)) {
			return error;
		}
		ctx.Set(node, start, ctx.writer.Size() - start);
		return simdjson::SUCCESS;
	}

	JSONPathContext &ctx;
};

template <JSONPathCheck CHECK>
struct JSONPathCapture<JSONPathOutput::EXISTS, CHECK> {
	template <class VALUE>
	simdjson::error_code Read(VALUE &value, ondemand::json_type, bool past, const JSONPathTrieNode &node,
	                          bool &consumed) {
		if constexpr (CHECK != JSONPathCheck::NONE) {
			if (auto error = ctx.Check(value, past, consumed)) {
				return error;
			}
		}
		ctx.Set(node, 0, 0);
		return simdjson::SUCCESS;
	}

	JSONPathContext &ctx;
};

template <JSONPathCheck CHECK>
struct JSONPathCapture<JSONPathOutput::LENGTH, CHECK> {
	template <class VALUE>
	simdjson::error_code Read(VALUE &value, ondemand::json_type type, bool past, const JSONPathTrieNode &node,
	                          bool &consumed) {
		idx_t length = 0;
		if (type == ondemand::json_type::array) {
			ondemand::array array;
			if (auto error = value.get_array().get(array)) {
				return error;
			}
			consumed = true;
			if constexpr (CHECK != JSONPathCheck::ALL) {
				size_t elements;
				if (auto error = array.count_elements().get(elements)) {
					return error;
				}
				ctx.Set(node, 0, elements);
				return simdjson::SUCCESS;
			}
			for (auto element : array) {
				ondemand::value item;
				if (auto error = std::move(element).get(item)) {
					return error;
				}
				bool skipped = false;
				if (auto error = ctx.Check(item, true, skipped)) {
					return error;
				}
				length++;
			}
		} else if (CHECK == JSONPathCheck::ALL) {
			if (auto error = ctx.Check(value, past, consumed)) {
				return error;
			}
		}
		ctx.Set(node, 0, length);
		return simdjson::SUCCESS;
	}

	JSONPathContext &ctx;
};

struct JSONTypeVisitor : JSONCheckVisitor {
	simdjson::error_code on_object_start() {
		return Set(JSONValueType::OBJECT);
	}
	simdjson::error_code on_array_start() {
		return Set(JSONValueType::ARRAY);
	}
	simdjson::error_code on_string(std::string_view) {
		return Set(JSONValueType::STRING);
	}
	simdjson::error_code on_int64(int64_t, const char *) {
		return Set(JSONValueType::SIGNED_INTEGER);
	}
	simdjson::error_code on_uint64(uint64_t, const char *) {
		return Set(JSONValueType::UNSIGNED_INTEGER);
	}
	simdjson::error_code on_double(double, const char *) {
		return Set(JSONValueType::DOUBLE);
	}
	simdjson::error_code on_bool(bool) {
		return Set(JSONValueType::BOOLEAN);
	}
	simdjson::error_code on_null() {
		return Set(JSONValueType::JSON_NULL);
	}
	simdjson::error_code Set(JSONValueType value) {
		if (type == JSONValueType::INVALID) {
			type = value;
		}
		return simdjson::SUCCESS;
	}

	JSONValueType type = JSONValueType::INVALID;
};

template <JSONPathCheck CHECK>
struct JSONPathCapture<JSONPathOutput::TYPE, CHECK> {
	template <class VALUE>
	simdjson::error_code Read(VALUE &value, ondemand::json_type json_type, bool past, const JSONPathTrieNode &node,
	                          bool &consumed) {
		JSONValueType type = JSONValueType::INVALID;
		if (CHECK == JSONPathCheck::NONE && json_type == ondemand::json_type::object) {
			type = JSONValueType::OBJECT;
		} else if (CHECK == JSONPathCheck::NONE && json_type == ondemand::json_type::array) {
			type = JSONValueType::ARRAY;
		} else if (ctx.visit) {
			JSONTypeVisitor typing;
			if (!ctx.Visit(value, typing, past)) {
				type = typing.type;
			}
		}
		if (type == JSONValueType::INVALID) {
			const JSONNode *built;
			if (auto error = ctx.Node(value, consumed, built)) {
				return error;
			}
			type = built->type;
		}
		const std::string_view name = JSONTypeName(type);
		const idx_t start = ctx.writer.Size();
		ctx.writer.Raw(name);
		ctx.Set(node, start, name.size());
		return simdjson::SUCCESS;
	}

	JSONPathContext &ctx;
};

template <JSONPathCheck CHECK>
struct JSONPathCapture<JSONPathOutput::KEYS, CHECK> {
	template <class VALUE>
	simdjson::error_code Read(VALUE &value, ondemand::json_type type, bool past, const JSONPathTrieNode &node,
	                          bool &consumed) {
		auto &matches = ctx.matches;
		auto &list = *matches.key_list;
		const idx_t first = ListVector::GetListSize(list);
		idx_t size = first;
		if (type == ondemand::json_type::object) {
			ondemand::object object;
			if (auto error = value.get_object().get(object)) {
				return error;
			}
			auto &child = ListVector::GetChildMutable(list);
			idx_t capacity = ListVector::GetListCapacity(list);
			auto keys = FlatVector::GetDataMutable<string_t>(child);
			for (auto member : object) {
				ondemand::field field;
				if (auto error = std::move(member).get(field)) {
					return error;
				}
				auto key = field.escaped_key();
				if (memchr(key.data(), '\\', key.size())) {
					if (auto error = field.unescaped_key(ctx.replace).get(key)) {
						return error;
					}
				}
				if (size == capacity) {
					ListVector::SetListSize(list, size);
					ListVector::Reserve(list, MaxValue(size + 1, (size + 1) * matches.key_expected / matches.key_rows));
					capacity = ListVector::GetListCapacity(list);
					keys = FlatVector::GetDataMutable<string_t>(child);
				}
				keys[size++] = KeyString(*matches.key_arena, key);
				if constexpr (CHECK == JSONPathCheck::ALL) {
					bool skipped = false;
					if (auto error = ctx.Check(field.value(), true, skipped)) {
						return error;
					}
				}
			}
			ListVector::SetListSize(list, size);
			consumed = true;
		} else if (CHECK == JSONPathCheck::ALL) {
			if (auto error = ctx.Check(value, past, consumed)) {
				return error;
			}
		}
		ctx.Set(node, first, size - first);
		return simdjson::SUCCESS;
	}

	static string_t KeyString(ArenaAllocator &arena, std::string_view key) {
		if (key.size() <= string_t::INLINE_LENGTH) {
			return string_t(key.data(), UnsafeNumericCast<uint32_t>(key.size()));
		}
		auto copy = arena.Allocate(key.size());
		memcpy(copy, key.data(), key.size());
		return string_t(const_char_ptr_cast(copy), UnsafeNumericCast<uint32_t>(key.size()));
	}

	JSONPathContext &ctx;
};

template <class CAPTURE, bool VALIDATING>
struct JSONPathPolicy {
	static constexpr bool EXHAUSTIVE = false;
	static constexpr bool VALIDATE = VALIDATING;

	template <class VALUE>
	simdjson::error_code Skip(VALUE &value) {
		bool consumed = false;
		return capture.ctx.Check(value, true, consumed);
	}
	simdjson::error_code Finish(ondemand::document &document) {
		return capture.ctx.whole || document.at_end() ? simdjson::SUCCESS : simdjson::TRAILING_CONTENT;
	}

	simdjson::error_code Capture(ondemand::value &value, ondemand::json_type type, const JSONPathTrieNode &node,
	                             bool &consumed) {
		const bool container = type == ondemand::json_type::object || type == ondemand::json_type::array;
		return capture.Read(value, type, container && node.children.empty(), node, consumed);
	}
	simdjson::error_code Capture(ondemand::document &document, const JSONPathTrieNode &node) {
		ondemand::json_type type;
		if (auto error = document.type().get(type)) {
			return error;
		}
		bool consumed = false;
		return capture.Read(document, type, false, node, consumed);
	}

	CAPTURE &capture;
};

template <JSONPathOutput OUTPUT, bool VALIDATE>
bool JSONTreeParser::MatchPaths(const char *data, idx_t len, const JSONPathTrie &trie, JSONPathTrieState &walk,
                                JSONStringWriter &writer, JSONPathMatches &matches, JSONParseError &error) {
	static constexpr bool UPFRONT = VALIDATE && JSON_STRICT_UPFRONT;
	static constexpr bool IN_WALK = VALIDATE && !JSON_STRICT_UPFRONT;
	static constexpr auto CHECK = UPFRONT ? JSONPathCheck::NONE : IN_WALK ? JSONPathCheck::ALL : JSONPathCheck::VALUE;
	auto &st = *state;
	if (matches.items.size() < trie.PathCount()) {
		matches.items.resize(trie.PathCount());
	}
	const bool visit = !HasFlag(flags, JSONReadFlags::NUMBER_AS_RAW);
	const bool replace = HasFlag(flags, JSONReadFlags::ALLOW_INVALID_UNICODE);
	const idx_t base = writer.Size();
	idx_t key_base = 0;
	if constexpr (OUTPUT == JSONPathOutput::KEYS) {
		key_base = ListVector::GetListSize(*matches.key_list);
		matches.key_rows++;
	}
	auto read = [&](ondemand::document &document, JSONPathInput &in) {
		writer.Rewind(base);
		if constexpr (OUTPUT == JSONPathOutput::KEYS) {
			ListVector::SetListSize(*matches.key_list, key_base);
		}
		JSONBuildContext build {flags, st.nodes, st.frames, nullptr, in.input, in.input + in.len, true, in.original};
		JSONPathContext ctx {st, build, writer, matches, walk, in.input, in.len, visit, replace};
		JSONPathCapture<OUTPUT, CHECK> capture {ctx};
		JSONPathPolicy<JSONPathCapture<OUTPUT, CHECK>, IN_WALK> policy {capture};
		const auto code = trie.Walk(document, policy, walk);
		matches.generation = walk.row;
		return code;
	};
	return WalkJSONPathsOrFail(*this, st, flags, data, len, UPFRONT, error, read);
}

template bool JSONTreeParser::MatchPaths<JSONPathOutput::JSON, false>(const char *, idx_t, const JSONPathTrie &,
                                                                      JSONPathTrieState &, JSONStringWriter &,
                                                                      JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::JSON, true>(const char *, idx_t, const JSONPathTrie &,
                                                                     JSONPathTrieState &, JSONStringWriter &,
                                                                     JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::TEXT, false>(const char *, idx_t, const JSONPathTrie &,
                                                                      JSONPathTrieState &, JSONStringWriter &,
                                                                      JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::TEXT, true>(const char *, idx_t, const JSONPathTrie &,
                                                                     JSONPathTrieState &, JSONStringWriter &,
                                                                     JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::SCALAR, false>(const char *, idx_t, const JSONPathTrie &,
                                                                        JSONPathTrieState &, JSONStringWriter &,
                                                                        JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::SCALAR, true>(const char *, idx_t, const JSONPathTrie &,
                                                                       JSONPathTrieState &, JSONStringWriter &,
                                                                       JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::EXISTS, false>(const char *, idx_t, const JSONPathTrie &,
                                                                        JSONPathTrieState &, JSONStringWriter &,
                                                                        JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::EXISTS, true>(const char *, idx_t, const JSONPathTrie &,
                                                                       JSONPathTrieState &, JSONStringWriter &,
                                                                       JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::LENGTH, false>(const char *, idx_t, const JSONPathTrie &,
                                                                        JSONPathTrieState &, JSONStringWriter &,
                                                                        JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::LENGTH, true>(const char *, idx_t, const JSONPathTrie &,
                                                                       JSONPathTrieState &, JSONStringWriter &,
                                                                       JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::TYPE, false>(const char *, idx_t, const JSONPathTrie &,
                                                                      JSONPathTrieState &, JSONStringWriter &,
                                                                      JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::TYPE, true>(const char *, idx_t, const JSONPathTrie &,
                                                                     JSONPathTrieState &, JSONStringWriter &,
                                                                     JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::KEYS, false>(const char *, idx_t, const JSONPathTrie &,
                                                                      JSONPathTrieState &, JSONStringWriter &,
                                                                      JSONPathMatches &, JSONParseError &);
template bool JSONTreeParser::MatchPaths<JSONPathOutput::KEYS, true>(const char *, idx_t, const JSONPathTrie &,
                                                                     JSONPathTrieState &, JSONStringWriter &,
                                                                     JSONPathMatches &, JSONParseError &);

bool JSONTreeParser::IsValid(const char *data, idx_t len, JSONParseError &error) {
	if (IsPlain(state->lenient ? StrictJSONCopy(*state, flags, data, len) : data, len)) {
		return true;
	}
	if (Parse(data, len, error) == nullptr) {
		return false;
	}
	state->lenient = state->lenient || HasFlag(flags, JSONReadFlags::ALLOW_INF_AND_NAN) ||
	                 HasFlag(flags, JSONReadFlags::ALLOW_TRAILING_COMMAS);
	return true;
}

bool JSONTreeParser::Lenient() const {
	return state->lenient;
}

bool JSONTreeParser::IsPlain(const char *data, idx_t len) {
	auto &st = *state;
	return JSONVisitable(flags, data, len) && !ValidateJSON(st, ReadableJSONInput(st, data, len), len);
}

bool JSONTreeParser::IsPlain(const char *data, idx_t len, optional_idx &root_size) {
	auto &st = *state;
	root_size = optional_idx();
	return JSONVisitable(flags, data, len) && !ValidateJSON(st, ReadableJSONInput(st, data, len), len, &root_size);
}

bool JSONTreeParser::Validate(const char *data, idx_t len, idx_t readable, JSONParseError &error) {
	constexpr auto rewritten = static_cast<uint32_t>(JSONReadFlags::ALLOW_INVALID_UNICODE);
	const bool plain = (static_cast<uint32_t>(flags) & rewritten) == 0 && readable >= len + PADDING &&
	                   !HasJSONByteOrderMark(data, len);
	if (plain && !ValidateJSON(*state, data, len)) {
		return true;
	}
	const idx_t mark = state->nodes.size();
	const auto root = ParseInto(*state, flags, data, len, readable, false, false, error);
	state->nodes.resize(mark);
	return root.IsValid();
}

const JSONNode *JSONTreeParser::Parse(const char *data, idx_t len) {
	JSONParseError error;
	auto root = Parse(data, len, error);
	if (!root) {
		throw InvalidInputException("Malformed JSON at byte %llu of input: %s", error.position, error.message);
	}
	return root;
}

JSONStringWriter::JSONStringWriter(JSONWriteFlags flags_p)
    : flags(flags_p), pretty(HasFlag(flags_p, JSONWriteFlags::PRETTY)) {
}

void JSONStringWriter::Rewind(idx_t size) {
	used = size;
	counts.clear();
	node_frames.clear();
	build_frames.clear();
	after_key = false;
}

void JSONStringWriter::Grow(idx_t n) {
	const idx_t size = MaxValue<idx_t>(MaxValue<idx_t>(Capacity() * 2, used + n), 1024);
	if (!target) {
		buffer.resize_and_overwrite(size, [](char *, size_t new_size) { return new_size; });
		return;
	}
	if (target_arena) {
		target = char_ptr_cast(target_arena->Reallocate(data_ptr_cast(target), target_capacity, size));
		target_capacity = size;
		return;
	}
	buffer.resize_and_overwrite(MaxValue<idx_t>(buffer.size(), size), [&](char *out, size_t new_size) {
		memcpy(out, target, used);
		return new_size;
	});
	target = nullptr;
}

void JSONStringWriter::Indent(idx_t depth) {
	const idx_t spaces = depth * 4;
	auto out = Reserve(1 + spaces);
	*out = '\n';
	memset(out + 1, ' ', spaces);
	used += 1 + spaces;
}

void JSONStringWriter::BeforeValue() {
	if (after_key) {
		after_key = false;
		return;
	}
	if (counts.empty()) {
		return;
	}
	if (counts.back()++ > 0) {
		Put(',');
	}
	if (pretty) {
		Indent(counts.size());
	}
}

char *JSONStringWriter::WriteSignedInteger(char *out, int64_t value) {
	return NumberText::WriteSigned(value, out);
}

char *JSONStringWriter::WriteUnsignedInteger(char *out, uint64_t value) {
	return NumberText::WriteUnsigned(value, out);
}

char *JSONStringWriter::WriteCheckedDouble(char *out, double value, JSONWriteFlags flags) {
	auto end = WriteDouble(out, value, flags);
	if (!end) {
		throw SerializationException("Failed to write JSON: NaN and Infinity are not allowed");
	}
	return end;
}

char *JSONStringWriter::WriteCheckedString(char *out, std::string_view value, JSONWriteFlags flags) {
	auto end = WriteString(out, value, flags);
	if (!end) {
		throw SerializationException("Failed to write JSON: a string is not valid UTF-8");
	}
	return end;
}

char *JSONStringWriter::WriteCheckedKey(char *out, std::string_view key, JSONWriteFlags flags) {
	auto end = WriteString(out, key, flags);
	if (!end) {
		throw SerializationException("Failed to write JSON: a key is not valid UTF-8");
	}
	*end++ = ':';
	return end;
}

void JSONStringWriter::PutUnsignedInteger(uint64_t value) {
	auto out = Reserve(NumberText::SLACK);
	used += NumericCast<idx_t>(WriteUnsignedInteger(out, value) - out);
}

void JSONStringWriter::PutSignedInteger(int64_t value) {
	auto out = Reserve(NumberText::SLACK);
	used += NumericCast<idx_t>(WriteSignedInteger(out, value) - out);
}

void JSONStringWriter::PutDouble(double value) {
	auto out = Reserve(MAX_DOUBLE_LENGTH);
	used += NumericCast<idx_t>(WriteCheckedDouble(out, value, flags) - out);
}

void JSONStringWriter::PutString(std::string_view value, bool verbatim) {
	if (verbatim) {
		PutQuoted(value);
		return;
	}
	auto out = Reserve(StringReserve(value));
	used += NumericCast<idx_t>(WriteCheckedString(out, value, flags) - out);
}

void JSONStringWriter::PutKey(std::string_view key, bool verbatim) {
	auto out = Reserve((verbatim ? key.size() + 2 : StringReserve(key)) + 2);
	char *end;
	if (verbatim) {
		end = WriteQuoted(out, key);
		*end++ = ':';
	} else {
		end = WriteCheckedKey(out, key, flags);
	}
	if (pretty) {
		*end++ = ' ';
	}
	used += NumericCast<idx_t>(end - out);
}

void JSONStringWriter::PutSeparator(bool first, idx_t depth) {
	if (!first) {
		Put(',');
	}
	if (pretty) {
		Indent(counts.size() + depth);
	}
}

void JSONStringWriter::PutClose(bool object, bool empty, idx_t depth) {
	if (pretty && !empty) {
		Indent(counts.size() + depth);
	}
	Put(object ? '}' : ']');
}

void JSONStringWriter::Null() {
	BeforeValue();
	Put(NULL_TEXT.data(), NULL_TEXT.size());
}

void JSONStringWriter::Boolean(bool value) {
	BeforeValue();
	if (value) {
		Put("true", 4);
	} else {
		Put("false", 5);
	}
}

void JSONStringWriter::UnsignedInteger(uint64_t value) {
	BeforeValue();
	PutUnsignedInteger(value);
}

void JSONStringWriter::SignedInteger(int64_t value) {
	BeforeValue();
	PutSignedInteger(value);
}

void JSONStringWriter::Double(double value) {
	BeforeValue();
	PutDouble(value);
}

void JSONStringWriter::Raw(std::string_view value) {
	BeforeValue();
	Put(value.data(), value.size());
}

void JSONStringWriter::String(std::string_view value) {
	BeforeValue();
	PutString(value, false);
}

void JSONStringWriter::VerbatimString(std::string_view value) {
	BeforeValue();
	PutQuoted(value);
}

void JSONStringWriter::StartObject() {
	BeforeValue();
	Put('{');
	counts.push_back(0);
}

void JSONStringWriter::Key(std::string_view key, bool verbatim) {
	if (counts.back()++ > 0) {
		Put(',');
	}
	if (pretty) {
		Indent(counts.size());
	}
	PutKey(key, verbatim);
	after_key = true;
}

void JSONStringWriter::EndObject() {
	const auto count = counts.back();
	counts.pop_back();
	if (pretty && count > 0) {
		Indent(counts.size());
	}
	Put('}');
}

void JSONStringWriter::StartArray() {
	BeforeValue();
	Put('[');
	counts.push_back(0);
}

void JSONStringWriter::EndArray() {
	const auto count = counts.back();
	counts.pop_back();
	if (pretty && count > 0) {
		Indent(counts.size());
	}
	Put(']');
}

struct JSONNodeTree {
	static bool VerbatimString(const JSONNode &value) {
		return value.boolean;
	}
	static const JSONNode *FirstChild(const JSONNode &value) {
		return value.First();
	}
	static const JSONNode *NextChild(const JSONNode *&next, bool object, std::string_view &key, bool &verbatim) {
		auto child = next;
		if (object) {
			key = child->GetString();
			verbatim = child->boolean;
			child++;
		}
		next = child->Next();
		return child;
	}
};

struct JSONBuildTree {
	static bool VerbatimString(const JSONBuildValue &) {
		return false;
	}
	static const JSONBuildValue *FirstChild(const JSONBuildValue &value) {
		return value.last ? value.last->next : nullptr;
	}
	static const JSONBuildValue *NextChild(const JSONBuildValue *&next, bool, std::string_view &key, bool &verbatim) {
		auto child = next;
		key = std::string_view(child->key, child->key_size);
		verbatim = child->key_verbatim;
		next = child->next;
		return child;
	}
};

template <class TREE, class T>
void JSONStringWriter::WriteTree(const T &root, vector<TreeFrame<T>> &frames) {
	BeforeValue();
	const auto base = frames.size();
	auto value = &root;
	while (true) {
		switch (value->type) {
		case JSONValueType::JSON_NULL:
			Put(NULL_TEXT.data(), NULL_TEXT.size());
			break;
		case JSONValueType::BOOLEAN:
			if (value->boolean) {
				Put("true", 4);
			} else {
				Put("false", 5);
			}
			break;
		case JSONValueType::UNSIGNED_INTEGER:
			PutUnsignedInteger(value->unsigned_integer);
			break;
		case JSONValueType::SIGNED_INTEGER:
			PutSignedInteger(value->signed_integer);
			break;
		case JSONValueType::DOUBLE:
			PutDouble(value->real);
			break;
		case JSONValueType::RAW:
			Put(value->str, value->size);
			break;
		case JSONValueType::STRING:
			PutString(std::string_view(value->str, value->size), TREE::VerbatimString(*value));
			break;
		case JSONValueType::ARRAY:
		case JSONValueType::OBJECT: {
			const bool object = value->type == JSONValueType::OBJECT;
			Put(object ? '{' : '[');
			frames.push_back({object, true, value->size, TREE::FirstChild(*value)});
			break;
		}
		default:
			throw InternalException("Cannot write an invalid JSON value");
		}
		while (true) {
			if (frames.size() == base) {
				return;
			}
			auto &frame = frames.back();
			if (frame.remaining == 0) {
				const bool object = frame.object;
				const bool empty = frame.first;
				frames.pop_back();
				PutClose(object, empty, frames.size() - base);
				continue;
			}
			frame.remaining--;
			PutSeparator(frame.first, frames.size() - base);
			frame.first = false;
			std::string_view key;
			bool verbatim = false;
			value = TREE::NextChild(frame.next, frame.object, key, verbatim);
			if (frame.object) {
				PutKey(key, verbatim);
			}
			break;
		}
	}
}

void JSONStringWriter::Value(const JSONNode &root) {
	WriteTree<JSONNodeTree>(root, node_frames);
}

void JSONStringWriter::Value(const JSONBuildValue &root) {
	WriteTree<JSONBuildTree>(root, build_frames);
}

char *JSONStringWriter::WriteDouble(char *out, double value, JSONWriteFlags flags) {
	if (!std::isfinite(value) && !HasFlag(flags, JSONWriteFlags::ALLOW_INF_AND_NAN)) {
		return nullptr;
	}
	return NumberText::WriteFloat<NumberText::Json>(value, out);
}

idx_t JSONStringWriter::StringLength(std::string_view value) {
	return 2 + EscapedSize(value, JSON_QUOTED_BYTES, JsonEscapeExtra);
}

static bool JSONStringValid(std::string_view value, JSONWriteFlags flags) {
	return HasFlag(flags, JSONWriteFlags::ALLOW_INVALID_UNICODE) || simdutf::validate_utf8(value.data(), value.size());
}

idx_t JSONStringWriter::CheckedStringLength(std::string_view value, JSONWriteFlags flags) {
	if (!JSON_WRITTEN_BYTES.In(value)) {
		return value.size() + 2;
	}
	if (!JSONStringValid(value, flags)) {
		throw SerializationException("Failed to write JSON: a string is not valid UTF-8");
	}
	return StringLength(value);
}

static char *WriteEscapedContent(char *out, std::string_view value) {
	return WriteEscaped(out, value, JSON_QUOTED_BYTES, [](char *cursor, char byte) {
		simdjson::internal::escape_json_char(byte, cursor);
		return cursor;
	});
}

char *JSONStringWriter::WriteEscapedString(char *out, std::string_view value) {
	*out++ = '"';
	out = WriteEscapedContent(out, value);
	*out++ = '"';
	return out;
}

string JSONStringWriter::EscapedString(std::string_view value, bool quoted) {
	string result;
	const auto length = StringLength(value) - (quoted ? 0 : 2);
	result.resize_and_overwrite(length, [&](char *out, size_t) {
		if (quoted) {
			WriteEscapedString(out, value);
		} else {
			WriteEscapedContent(out, value);
		}
		return length;
	});
	return result;
}

char *JSONStringWriter::WriteString(char *out, std::string_view value, JSONWriteFlags flags) {
	if (!JSON_WRITTEN_BYTES.In(value)) {
		return WriteQuoted(out, value);
	}
	if (!JSONStringValid(value, flags)) {
		return nullptr;
	}
	return WriteEscapedString(out, value);
}

JSONBuilder::JSONBuilder(ArenaAllocator &arena_p) : arena(arena_p) {
}

JSONBuildValue *JSONBuilder::Make(JSONValueType type) {
	auto value = reinterpret_cast<JSONBuildValue *>(arena.AllocateAligned(sizeof(JSONBuildValue)));
	value->type = type;
	value->boolean = false;
	value->key_verbatim = false;
	value->size = 0;
	value->key_size = 0;
	value->unsigned_integer = 0;
	value->next = nullptr;
	value->key = nullptr;
	return value;
}

const char *JSONBuilder::CopyString(std::string_view value) {
	if (value.empty()) {
		return "";
	}
	auto copy = arena.Allocate(value.size());
	memcpy(copy, value.data(), value.size());
	return const_char_ptr_cast(copy);
}

JSONBuildValue *JSONBuilder::Null() {
	return Make(JSONValueType::JSON_NULL);
}

JSONBuildValue *JSONBuilder::Boolean(bool value) {
	auto result = Make(JSONValueType::BOOLEAN);
	result->boolean = value;
	return result;
}

JSONBuildValue *JSONBuilder::UnsignedInteger(uint64_t value) {
	auto result = Make(JSONValueType::UNSIGNED_INTEGER);
	result->unsigned_integer = value;
	return result;
}

JSONBuildValue *JSONBuilder::SignedInteger(int64_t value) {
	auto result = Make(JSONValueType::SIGNED_INTEGER);
	result->signed_integer = value;
	return result;
}

JSONBuildValue *JSONBuilder::Double(double value) {
	auto result = Make(JSONValueType::DOUBLE);
	result->real = value;
	return result;
}

JSONBuildValue *JSONBuilder::String(std::string_view value) {
	auto result = Make(JSONValueType::STRING);
	result->size = NumericCast<uint32_t>(value.size());
	result->str = CopyString(value);
	return result;
}

JSONBuildValue *JSONBuilder::Raw(std::string_view value) {
	auto result = Make(JSONValueType::RAW);
	result->size = NumericCast<uint32_t>(value.size());
	result->str = CopyString(value);
	return result;
}

JSONBuildValue *JSONBuilder::Object() {
	auto result = Make(JSONValueType::OBJECT);
	result->last = nullptr;
	return result;
}

JSONBuildValue *JSONBuilder::Array() {
	auto result = Make(JSONValueType::ARRAY);
	result->last = nullptr;
	return result;
}

static void AppendJSONChild(JSONBuildValue &container, JSONBuildValue *value) {
	if (container.last) {
		value->next = container.last->next;
		container.last->next = value;
	} else {
		value->next = value;
	}
	container.last = value;
	container.size++;
}

void JSONBuilder::Add(JSONBuildValue &object, std::string_view key, JSONBuildValue *value, bool verbatim) {
	D_ASSERT(object.type == JSONValueType::OBJECT);
	value->key = key.data();
	value->key_size = NumericCast<uint32_t>(key.size());
	value->key_verbatim = verbatim;
	AppendJSONChild(object, value);
}

void JSONBuilder::Append(JSONBuildValue &array, JSONBuildValue *value) {
	D_ASSERT(array.type == JSONValueType::ARRAY);
	AppendJSONChild(array, value);
}

std::string_view JSONBuilder::Key(std::string_view key) {
	return std::string_view(CopyString(key), key.size());
}

JSONBuildValue *JSONBuilder::Copy(const JSONNode &node) {
	switch (node.type) {
	case JSONValueType::JSON_NULL:
		return Null();
	case JSONValueType::BOOLEAN:
		return Boolean(node.boolean);
	case JSONValueType::UNSIGNED_INTEGER:
		return UnsignedInteger(node.unsigned_integer);
	case JSONValueType::SIGNED_INTEGER:
		return SignedInteger(node.signed_integer);
	case JSONValueType::DOUBLE:
		return Double(node.real);
	case JSONValueType::STRING:
		return String(node.GetString());
	case JSONValueType::RAW:
		return Raw(node.GetString());
	case JSONValueType::ARRAY: {
		auto result = Array();
		auto element = node.First();
		for (uint32_t i = 0; i < node.size; i++) {
			Append(*result, Copy(*element));
			element = element->Next();
		}
		return result;
	}
	case JSONValueType::OBJECT: {
		auto result = Object();
		auto member = node.First();
		for (uint32_t i = 0; i < node.size; i++) {
			Add(*result, Key(member->GetString()), Copy(*(member + 1)));
			member = (member + 1)->Next();
		}
		return result;
	}
	default:
		throw InternalException("Cannot copy an invalid JSON value");
	}
}

JSONBuildValue *JSONBuilder::Copy(const JSONBuildValue &value) {
	switch (value.type) {
	case JSONValueType::JSON_NULL:
		return Null();
	case JSONValueType::BOOLEAN:
		return Boolean(value.boolean);
	case JSONValueType::UNSIGNED_INTEGER:
		return UnsignedInteger(value.unsigned_integer);
	case JSONValueType::SIGNED_INTEGER:
		return SignedInteger(value.signed_integer);
	case JSONValueType::DOUBLE:
		return Double(value.real);
	case JSONValueType::STRING:
		return String(std::string_view(value.str, value.size));
	case JSONValueType::RAW:
		return Raw(std::string_view(value.str, value.size));
	case JSONValueType::ARRAY:
	case JSONValueType::OBJECT: {
		const bool object = value.type == JSONValueType::OBJECT;
		auto result = object ? Object() : Array();
		auto child = value.last ? value.last->next : nullptr;
		for (uint32_t i = 0; i < value.size; i++) {
			auto copy = Copy(*child);
			if (object) {
				Add(*result, std::string_view(child->key, child->key_size), copy, child->key_verbatim);
			} else {
				Append(*result, copy);
			}
			child = child->next;
		}
		return result;
	}
	default:
		throw InternalException("Cannot copy an invalid JSON value");
	}
}

JSONValue::JSONValue() : node(nullptr) {
}

JSONValue::JSONValue(const JSONNode *node_p) : node(node_p) {
}

bool JSONValue::IsValid() const {
	return node != nullptr;
}

JSONValueType JSONValue::GetType() const {
	return node ? node->type : JSONValueType::INVALID;
}

bool JSONValue::IsNull() const {
	return node && node->type == JSONValueType::JSON_NULL;
}

bool JSONValue::IsString() const {
	return node && node->type == JSONValueType::STRING;
}

bool JSONValue::IsArray() const {
	return node && node->type == JSONValueType::ARRAY;
}

bool JSONValue::IsObject() const {
	return node && node->type == JSONValueType::OBJECT;
}

bool JSONValue::IsInteger() const {
	return node && node->IsInteger();
}

bool JSONValue::IsNumber() const {
	return node && node->IsNumber();
}

string JSONValue::GetString() const {
	if (!node || (node->type != JSONValueType::STRING && node->type != JSONValueType::RAW)) {
		return string();
	}
	return string(node->GetString());
}

bool JSONValue::GetBoolean() const {
	return node && node->type == JSONValueType::BOOLEAN && node->boolean;
}

uint64_t JSONValue::GetUnsignedInteger() const {
	return node->unsigned_integer;
}

int64_t JSONValue::GetSignedInteger() const {
	return node->signed_integer;
}

double JSONValue::GetDouble() const {
	return node->real;
}

double JSONValue::GetNumber() const {
	return node ? node->GetNumber() : 0;
}

JSONValue JSONValue::GetMember(std::string_view key) const {
	return JSONValue(node ? node->Get(key) : nullptr);
}

void JSONValue::IterateArray(const std::function<void(JSONValue)> &callback) const {
	if (!IsArray()) {
		return;
	}
	auto element = node->First();
	for (uint32_t i = 0; i < node->size; i++) {
		callback(JSONValue(element));
		element = element->Next();
	}
}

void JSONValue::IterateObject(const std::function<void(const string &, JSONValue)> &callback) const {
	if (!IsObject()) {
		return;
	}
	auto member = node->First();
	for (uint32_t i = 0; i < node->size; i++) {
		callback(string(member->GetString()), JSONValue(member + 1));
		member = (member + 1)->Next();
	}
}

string JSONValue::ToString(JSONWriteFlags flags) const {
	if (!node) {
		throw SerializationException("Failed to write JSON string");
	}
	JSONStringWriter writer(flags);
	writer.Value(*node);
	return writer.ToString();
}

JSONDocument::JSONDocument() = default;
JSONDocument::~JSONDocument() = default;
JSONDocument::JSONDocument(JSONDocument &&other) noexcept = default;
JSONDocument &JSONDocument::operator=(JSONDocument &&other) noexcept = default;

unique_ptr<JSONDocument> JSONDocument::TryParse(const char *data, idx_t len, JSONParseError &error,
                                                JSONReadFlags flags) {
	auto parser = make_uniq<JSONTreeParser>(flags);
	auto root = parser->Parse(data, len, error);
	if (!root) {
		return nullptr;
	}
	auto result = make_uniq<JSONDocument>();
	result->parser = std::move(parser);
	result->root = root;
	return result;
}

unique_ptr<JSONDocument> JSONDocument::Parse(const char *data, idx_t len, JSONReadFlags flags) {
	JSONParseError error;
	auto result = TryParse(data, len, error, flags);
	if (!result) {
		throw InvalidInputException("Failed to parse JSON at byte %llu of input: %s", error.position, error.message);
	}
	return result;
}

JSONValue JSONDocument::GetRoot() const {
	return JSONValue(root);
}

string JSONDocument::ToString(JSONWriteFlags flags) const {
	return GetRoot().ToString(flags);
}

JSONMutableValue::JSONMutableValue() : builder(nullptr), value(nullptr) {
}

JSONMutableValue::JSONMutableValue(JSONBuilder *builder_p, JSONBuildValue *value_p)
    : builder(builder_p), value(value_p) {
}

bool JSONMutableValue::IsValid() const {
	return value != nullptr;
}

static JSONBuildValue *Unattached(JSONBuilder &builder, JSONBuildValue *value) {
	return value->next ? builder.Copy(*value) : value;
}

void JSONMutableValue::Add(std::string_view key, JSONMutableValue child) {
	JSONBuilder::Add(*value, builder->Key(key), Unattached(*builder, child.value));
}

void JSONMutableValue::AddString(std::string_view key, std::string_view text) {
	JSONBuilder::Add(*value, builder->Key(key), builder->String(text));
}

void JSONMutableValue::Append(JSONMutableValue child) {
	JSONBuilder::Append(*value, Unattached(*builder, child.value));
}

void JSONMutableValue::AppendString(std::string_view text) {
	JSONBuilder::Append(*value, builder->String(text));
}

struct JSONWriter::State {
	State() : arena(Allocator::DefaultAllocator()), builder(arena) {
	}

	ArenaAllocator arena;
	JSONBuilder builder;
	JSONBuildValue *root = nullptr;
};

JSONWriter::JSONWriter() : state(make_uniq<State>()) {
}

JSONWriter::~JSONWriter() = default;
JSONWriter::JSONWriter(JSONWriter &&other) noexcept = default;
JSONWriter &JSONWriter::operator=(JSONWriter &&other) noexcept = default;

JSONMutableValue JSONWriter::Wrap(JSONBuildValue *value) {
	return JSONMutableValue(&state->builder, value);
}

JSONMutableValue JSONWriter::CreateObject() {
	return Wrap(state->builder.Object());
}

JSONMutableValue JSONWriter::CreateArray() {
	return Wrap(state->builder.Array());
}

JSONMutableValue JSONWriter::CreateString(std::string_view value) {
	return Wrap(state->builder.String(value));
}

JSONMutableValue JSONWriter::CreateNull() {
	return Wrap(state->builder.Null());
}

JSONMutableValue JSONWriter::CreateBoolean(bool value) {
	return Wrap(state->builder.Boolean(value));
}

JSONMutableValue JSONWriter::CreateUnsignedInteger(uint64_t value) {
	return Wrap(state->builder.UnsignedInteger(value));
}

JSONMutableValue JSONWriter::CreateSignedInteger(int64_t value) {
	return Wrap(state->builder.SignedInteger(value));
}

JSONMutableValue JSONWriter::CreateDouble(double value) {
	return Wrap(state->builder.Double(value));
}

JSONMutableValue JSONWriter::CreateCopy(const JSONValue &value) {
	if (!value.IsValid()) {
		return CreateNull();
	}
	return Wrap(state->builder.Copy(*value.GetNode()));
}

void JSONWriter::SetRoot(JSONMutableValue value) {
	state->root = value.value;
}

string JSONWriter::ToString(JSONWriteFlags flags) const {
	if (!state->root) {
		throw SerializationException("Failed to write JSON string");
	}
	JSONStringWriter out(flags);
	out.Value(*state->root);
	return out.ToString();
}

} // namespace duckdb
