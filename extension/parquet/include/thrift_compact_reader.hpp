//===----------------------------------------------------------------------===//
//                         DuckDB
//
// thrift_compact_reader.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/serializer/encoding_util.hpp"
#include "duckdb/common/typedefs.hpp"

#include <cstring>
#include <string>
#include <string_view>

namespace duckdb {

//! Thrift's compact protocol read from bytes in memory, without virtual calls: the parquet structs are decoded by
//! parquet_thrift_reader.cpp, which third_party/parquet/generate_reader.py writes from parquet.thrift
class ThriftCompactReader {
public:
	enum Type : uint8_t {
		STOP = 0x00,
		BOOLEAN_TRUE = 0x01,
		BOOLEAN_FALSE = 0x02,
		BYTE = 0x03,
		I16 = 0x04,
		I32 = 0x05,
		I64 = 0x06,
		DOUBLE = 0x07,
		BINARY = 0x08,
		LIST = 0x09,
		SET = 0x0A,
		MAP = 0x0B,
		STRUCT = 0x0C
	};

	struct Field {
		int16_t id;
		uint8_t type;
	};

	struct List {
		uint32_t size;
		uint8_t type;
	};

	static constexpr idx_t MAX_DEPTH = 64;

	ThriftCompactReader(const_data_ptr_t data, idx_t size) : start(data), pos(data), end(data + size) {
	}

	idx_t Position() const {
		return UnsafeNumericCast<idx_t>(pos - start);
	}

	//! Whether a read failed for lack of bytes, as it does where a value continues past them
	bool RanOut() const {
		return ran_out;
	}

	void BeginStruct() {
		if (depth == MAX_DEPTH) {
			Throw("structs nest too deeply");
		}
		depth++;
	}

	void EndStruct() {
		depth--;
	}

	//! The next field of the struct whose last field was last_id; its type is STOP after the last one
	[[gnu::always_inline]] Field ReadField(int16_t last_id) {
		const auto header = ReadByte();
		Field field;
		field.type = header & 0x0f;
		if (field.type == STOP) {
			field.id = 0;
			return field;
		}
		const auto delta = header >> 4;
		field.id = delta ? static_cast<int16_t>(last_id + delta) : ReadI16();
		return field;
	}

	[[gnu::always_inline]] static bool IsBool(uint8_t type) {
		return type == BOOLEAN_TRUE || type == BOOLEAN_FALSE;
	}

	[[gnu::always_inline]] List ReadList() {
		const auto header = ReadByte();
		List list;
		list.type = header & 0x0f;
		uint64_t size = header >> 4;
		if (size == 15) {
			size = ReadVarint();
		}
		if (size > Remaining()) {
			RunOut("a list claims more elements than its bytes hold");
		}
		list.size = UnsafeNumericCast<uint32_t>(size);
		return list;
	}

	[[gnu::always_inline]] bool ReadListBool() {
		return ReadByte() == BOOLEAN_TRUE;
	}

	[[gnu::always_inline]] int8_t ReadI8() {
		return static_cast<int8_t>(ReadByte());
	}

	[[gnu::always_inline]] int16_t ReadI16() {
		return static_cast<int16_t>(EncodingUtil::ZigZagDecode(static_cast<uint32_t>(ReadVarint())));
	}

	[[gnu::always_inline]] int32_t ReadI32() {
		return EncodingUtil::ZigZagDecode(static_cast<uint32_t>(ReadVarint()));
	}

	[[gnu::always_inline]] int64_t ReadI64() {
		return EncodingUtil::ZigZagDecode(ReadVarint());
	}

	double ReadDouble() {
		Require(sizeof(double));
		double value;
		memcpy(&value, pos, sizeof(value));
		pos += sizeof(value);
		return value;
	}

	[[gnu::always_inline]] std::string_view ReadBinaryView() {
		const auto size = ReadVarint();
		if (size > Remaining()) {
			RunOut("a string is longer than the bytes left");
		}
		std::string_view result(const_char_ptr_cast(pos), size);
		pos += size;
		return result;
	}

	[[gnu::always_inline]] void ReadBinary(std::string &value) {
		const auto view = ReadBinaryView();
		value.assign(view.data(), view.size());
	}

	//! Skips a value of a type, as a reader does with the fields it does not know
	void Skip(uint8_t type) {
		switch (type) {
		case BOOLEAN_TRUE:
		case BOOLEAN_FALSE:
			return;
		case BYTE:
			ReadByte();
			return;
		case I16:
		case I32:
		case I64:
			ReadVarint();
			return;
		case DOUBLE:
			Require(sizeof(double));
			pos += sizeof(double);
			return;
		case BINARY:
			ReadBinaryView();
			return;
		case LIST:
		case SET: {
			const auto list = ReadList();
			for (uint32_t i = 0; i < list.size; i++) {
				SkipElement(list.type);
			}
			return;
		}
		case MAP: {
			const auto size = ReadVarint();
			if (size == 0) {
				return;
			}
			const auto types = ReadByte();
			if (size > Remaining()) {
				RunOut("a map claims more entries than its bytes hold");
			}
			for (uint64_t i = 0; i < size; i++) {
				SkipElement(types >> 4);
				SkipElement(types & 0x0f);
			}
			return;
		}
		case STRUCT: {
			BeginStruct();
			int16_t last_id = 0;
			while (true) {
				const auto field = ReadField(last_id);
				if (field.type == STOP) {
					break;
				}
				Skip(field.type);
				last_id = field.id;
			}
			EndStruct();
			return;
		}
		default:
			Throw("unknown type " + std::to_string(type));
		}
	}

	[[noreturn]] [[gnu::noinline]] [[gnu::cold]] static void Throw(const std::string &what) {
		throw IOException("Invalid Thrift: %s", what);
	}

	[[noreturn]] [[gnu::noinline]] [[gnu::cold]] static void ThrowMissing(const char *structure, const char *field) {
		throw IOException("Invalid Thrift: %s lacks its required field %s", structure, field);
	}

	[[noreturn]] [[gnu::noinline]] [[gnu::cold]] static void ThrowEnum(const char *enumeration, int32_t value) {
		throw IOException("Invalid Thrift: %d is not a %s", value, enumeration);
	}

private:
	//! A boolean element of a list or map is a byte, where a boolean field is its header
	void SkipElement(uint8_t type) {
		if (IsBool(type)) {
			ReadByte();
			return;
		}
		Skip(type);
	}

	[[gnu::always_inline]] idx_t Remaining() const {
		return UnsafeNumericCast<idx_t>(end - pos);
	}

	[[gnu::always_inline]] void Require(idx_t size) {
		if (size > Remaining()) {
			RunOut("it ends early");
		}
	}

	[[noreturn]] [[gnu::noinline]] [[gnu::cold]] void RunOut(const char *what) {
		ran_out = true;
		Throw(what);
	}

	[[gnu::always_inline]] uint8_t ReadByte() {
		Require(1);
		return *pos++;
	}

	[[gnu::always_inline]] uint64_t ReadVarint() {
		Require(1);
		if (!(*pos & 0x80)) {
			return *pos++;
		}
		uint64_t result;
		const auto size = EncodingUtil::TryDecodeUnsignedLEB128(pos, Remaining(), result);
		if (size == 0) {
			if (Remaining() < EncodingUtil::MaxLEB128Size<uint64_t>()) {
				RunOut("it ends early");
			}
			Throw("a varint is longer than ten bytes");
		}
		pos += size;
		return result;
	}

	const_data_ptr_t start;
	const_data_ptr_t pos;
	const_data_ptr_t end;
	idx_t depth = 0;
	bool ran_out = false;
};

} // namespace duckdb
