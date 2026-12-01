#include "catch.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/formats/protobuf.hpp"

#include <string>
#include <vector>

using namespace duckdb;

namespace {

template <class BUFFER>
BUFFER WriteAll() {
	BUFFER buffer;
	ProtobufWriter<BUFFER> writer(buffer);
	writer.AddUint64(1, 300);
	writer.AddUint32(2, 7);
	writer.AddInt64(3, -5);
	writer.AddInt32(4, -6);
	writer.AddBool(5, true);
	writer.AddSint64(6, -1234567);
	writer.AddFloat(7, 1.5f);
	writer.AddDouble(8, -2.25);
	writer.AddString(9, "hello");
	{
		ProtobufWriter<BUFFER> nested(writer, 10);
		nested.AddString(1, "inner");
	}
	{
		ProtobufWriter<BUFFER> nested(writer, 11);
		nested.AddString(1, std::string(300, 'x'));
	}
	const duckdb::vector<uint32_t> values {1, 200, 70000};
	writer.AddPackedUint32(12, values.begin(), values.end());
	writer.AddPackedUint32(13, values.end(), values.end());
	{
		ProtobufWriter<BUFFER> packed(writer, 14);
		packed.AddElement(EncodingUtil::ZigZagEncode(int64_t(-3)));
		packed.AddElement(EncodingUtil::ZigZagEncode(int64_t(4)));
	}
	{ ProtobufWriter<BUFFER> empty(writer, 15); }
	return buffer;
}

template <class BUFFER>
void CheckAll(const BUFFER &buffer) {
	ProtobufReader reader(buffer.data(), buffer.size());
	REQUIRE(reader.Next());
	REQUIRE(reader.Tag() == 1);
	REQUIRE(reader.WireType() == ProtobufWireType::VARINT);
	REQUIRE(reader.ReadUint64() == 300);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadUint32() == 7);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadInt64() == -5);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadInt32() == -6);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadBool());
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadSint64() == -1234567);
	REQUIRE(reader.Next());
	REQUIRE(reader.WireType() == ProtobufWireType::FIXED32);
	REQUIRE(reader.ReadFloat() == 1.5f);
	REQUIRE(reader.Next());
	REQUIRE(reader.WireType() == ProtobufWireType::FIXED64);
	REQUIRE(reader.ReadDouble() == -2.25);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadView() == "hello");
	REQUIRE(reader.Next());
	auto inner = reader.ReadMessage();
	REQUIRE(inner.Next());
	REQUIRE(inner.ReadView() == "inner");
	REQUIRE(!inner.Next());
	REQUIRE(reader.Next());
	auto long_inner = reader.ReadMessage();
	REQUIRE(long_inner.Next());
	REQUIRE(long_inner.ReadView() == std::string(300, 'x'));
	REQUIRE(reader.Next());
	REQUIRE(reader.Tag() == 12);
	duckdb::vector<uint32_t> values;
	const auto packed_uint32 = reader.ReadPackedUint32();
	REQUIRE(packed_uint32.size() == 3);
	for (auto value : packed_uint32) {
		values.push_back(value);
	}
	REQUIRE(values == duckdb::vector<uint32_t> {1, 200, 70000});
	REQUIRE(reader.Next());
	REQUIRE(reader.Tag() == 14);
	duckdb::vector<int64_t> signed_values;
	for (auto value : reader.ReadPackedSint64()) {
		signed_values.push_back(value);
	}
	REQUIRE(signed_values == duckdb::vector<int64_t> {-3, 4});
	REQUIRE(!reader.Next());
}

std::string Fixed(uint32_t tag, ProtobufWireType type, const std::string &bytes) {
	std::string buffer;
	buffer.push_back(static_cast<char>((tag << 3) | static_cast<uint8_t>(type)));
	return buffer + bytes;
}

std::string LengthDelimited(uint32_t tag, const std::string &bytes) {
	return Fixed(tag, ProtobufWireType::LENGTH_DELIMITED, std::string(1, static_cast<char>(bytes.size())) + bytes);
}

std::string Error(const std::string &bytes, void (*read)(ProtobufReader &)) {
	ProtobufReader reader(bytes);
	try {
		read(reader);
	} catch (InvalidInputException &error) {
		return ErrorData(error).RawMessage();
	}
	return "no error";
}

void NextAndSkip(ProtobufReader &reader) {
	while (reader.Next()) {
		reader.Skip();
	}
}

} // namespace

TEST_CASE("Protobuf messages are read as they were written, into strings and vectors", "[protobuf]") {
	CheckAll(WriteAll<std::string>());
	CheckAll(WriteAll<std::vector<char>>());
}

TEST_CASE("Protobuf fields of every wire type are skipped", "[protobuf]") {
	const auto buffer = WriteAll<std::string>();
	ProtobufReader reader(buffer);
	idx_t fields = 0;
	while (reader.Next()) {
		reader.Skip();
		fields++;
	}
	REQUIRE(fields == 13);
}

TEST_CASE("Protobuf fixed and packed values of every width are read", "[protobuf]") {
	uint32_t fixed32 = 0xfffffffe;
	uint64_t fixed64 = 0xfffffffffffffffd;
	std::string bytes = Fixed(1, ProtobufWireType::FIXED32, std::string(reinterpret_cast<char *>(&fixed32), 4)) +
	                    Fixed(2, ProtobufWireType::FIXED64, std::string(reinterpret_cast<char *>(&fixed64), 8)) +
	                    Fixed(3, ProtobufWireType::FIXED32, std::string(reinterpret_cast<char *>(&fixed32), 4)) +
	                    Fixed(4, ProtobufWireType::FIXED64, std::string(reinterpret_cast<char *>(&fixed64), 8)) +
	                    Fixed(5, ProtobufWireType::VARINT, std::string(1, '\x03')) +
	                    Fixed(6, ProtobufWireType::VARINT, std::string(1, '\x02'));
	double doubles[2] = {0.5, -1};
	uint64_t fixeds[2] = {1, 2};
	bytes += LengthDelimited(7, std::string(reinterpret_cast<char *>(doubles), sizeof(doubles)));
	bytes += LengthDelimited(8, std::string(reinterpret_cast<char *>(fixeds), sizeof(fixeds)));
	bytes += LengthDelimited(9, std::string("\x01\x7f", 2));
	bytes += LengthDelimited(10, std::string("\x05\x80\x01", 3));
	ProtobufReader reader(bytes);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadFixed32() == fixed32);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadFixed64() == fixed64);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadSfixed32() == -2);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadSfixed64() == -3);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadSint32() == -2);
	REQUIRE(reader.Next());
	REQUIRE(reader.ReadEnum() == 2);
	REQUIRE(reader.Next());
	duckdb::vector<double> read_doubles;
	const auto packed_doubles = reader.ReadPackedDouble();
	REQUIRE(packed_doubles.size() == 2);
	for (auto value : packed_doubles) {
		read_doubles.push_back(value);
	}
	REQUIRE(read_doubles == duckdb::vector<double> {0.5, -1});
	REQUIRE(reader.Next());
	duckdb::vector<uint64_t> read_fixeds;
	for (auto value : reader.ReadPackedFixed64()) {
		read_fixeds.push_back(value);
	}
	REQUIRE(read_fixeds == duckdb::vector<uint64_t> {1, 2});
	REQUIRE(reader.Next());
	duckdb::vector<int32_t> ints;
	for (auto value : reader.ReadPackedInt32()) {
		ints.push_back(value);
	}
	REQUIRE(ints == duckdb::vector<int32_t> {1, 127});
	REQUIRE(reader.Next());
	duckdb::vector<uint64_t> varints;
	const auto packed_varints = reader.ReadPackedUint64();
	REQUIRE(packed_varints.size() == 2);
	for (auto value : packed_varints) {
		varints.push_back(value);
	}
	REQUIRE(varints == duckdb::vector<uint64_t> {5, 128});
	REQUIRE(!reader.Next());
}

TEST_CASE("Malformed Protobuf is refused within its bytes", "[protobuf]") {
	REQUIRE(Error(std::string("\x08\xff\xff", 3), NextAndSkip) ==
	        "Invalid Protobuf: a value runs past the end of its bytes");
	REQUIRE(Error(std::string("\x08") + std::string(11, '\xff'), NextAndSkip) ==
	        "Invalid Protobuf: a varint is longer than ten bytes");
	REQUIRE(Error(std::string("\x0b", 1), NextAndSkip) == "Invalid Protobuf: a field has an unknown wire type");
	REQUIRE(Error(std::string("\x00", 1), NextAndSkip) == "Invalid Protobuf: a field number is out of range");
	REQUIRE(Error(std::string("\x80\x80\x80\x80\x80\x01", 6), NextAndSkip) ==
	        "Invalid Protobuf: a field number is out of range");
	REQUIRE(Error(std::string("\x0a\x05xy", 4), NextAndSkip) ==
	        "Invalid Protobuf: a value is longer than the bytes left");
	REQUIRE(Error(std::string("\x09\x01\x02", 3), NextAndSkip) ==
	        "Invalid Protobuf: a value runs past the end of its bytes");
	REQUIRE(Error(std::string("\x0d\x01", 2), NextAndSkip) ==
	        "Invalid Protobuf: a value runs past the end of its bytes");
	REQUIRE(Error(std::string("\x08\x01", 2), [](ProtobufReader &reader) {
		        reader.Next();
		        reader.ReadView();
	        }) == "Invalid Protobuf: a field has another wire type than its value");
	REQUIRE(Error(LengthDelimited(1, std::string(5, '\0')), [](ProtobufReader &reader) {
		        reader.Next();
		        reader.ReadPackedDouble();
	        }) == "Invalid Protobuf: a packed field ends inside a value");
	REQUIRE(Error(LengthDelimited(1, std::string("\x80", 1)), [](ProtobufReader &reader) {
		        reader.Next();
		        for (auto value : reader.ReadPackedUint64()) {
			        (void)value;
		        }
	        }) == "Invalid Protobuf: a value runs past the end of its bytes");
	REQUIRE(Error(LengthDelimited(1, std::string(3, '\0')), [](ProtobufReader &reader) {
		        reader.Next();
		        uint64_t first = 1;
		        const auto bytes = reader.ReadView();
		        const char *pos = bytes.data();
		        first = ProtobufReader::DecodeFixed<uint64_t>(pos, bytes.data() + bytes.size());
		        (void)first;
	        }) == "Invalid Protobuf: a packed field ends inside a value");
}
