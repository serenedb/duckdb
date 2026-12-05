#include "catch.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/primitive_dictionary.hpp"
#include "duckdb/common/to_string.hpp"

using namespace duckdb;

namespace {

struct LengthPrefixedOperator {
	template <class SRC, class TGT>
	static TGT Operation(SRC input) {
		return input;
	}
	template <class SRC, class TGT>
	static idx_t WriteSize(const TGT &input) {
		return sizeof(uint32_t) + input.GetSize();
	}
	template <class SRC, class TGT>
	static void WriteToStream(const TGT &input, WriteStream &ser) {
		ser.Write<uint32_t>(UnsafeNumericCast<uint32_t>(input.GetSize()));
		ser.WriteData(const_data_ptr_cast(input.GetData()), input.GetSize());
	}
};

} // namespace

TEST_CASE("A primitive dictionary grows, is cleared and is filled again", "[formats]") {
	constexpr uint32_t LARGE = 5000;
	constexpr uint32_t SMALL = 10;
	PrimitiveDictionary<int64_t> dictionary(Allocator::DefaultAllocator(), LARGE, 1);
	for (const auto count : {LARGE, SMALL, LARGE}) {
		const auto value = [&](uint32_t index) {
			return int64_t(index) * 7919 + count;
		};
		for (uint32_t index = 0; index < count; index++) {
			REQUIRE(dictionary.Insert(value(index)) == index);
			REQUIRE(dictionary.Insert(value(index)) == index);
		}
		REQUIRE(dictionary.GetSize() == count);
		REQUIRE_FALSE(dictionary.IsFull());
		for (uint32_t index = 0; index < count; index++) {
			REQUIRE(dictionary.GetIndex(value(index)) == index);
		}
		dictionary.Clear();
		REQUIRE(dictionary.GetSize() == 0);
		for (uint32_t index = 0; index < count; index++) {
			REQUIRE(dictionary.Lookup(value(index)).IsEmpty());
		}
	}
}

TEST_CASE("A full primitive dictionary refuses new values until it is cleared", "[formats]") {
	PrimitiveDictionary<int64_t> dictionary(Allocator::DefaultAllocator(), 3, 1);
	for (uint32_t index = 0; index < 3; index++) {
		REQUIRE(dictionary.Insert(int64_t(index)) == index);
	}
	REQUIRE(dictionary.Insert(3) == NumericLimits<uint32_t>::Maximum());
	REQUIRE(dictionary.IsFull());
	REQUIRE(dictionary.GetIndex(2) == 2);
	dictionary.Clear();
	REQUIRE(dictionary.Insert(3) == 0);
	REQUIRE_FALSE(dictionary.IsFull());
}

TEST_CASE("The target of a primitive dictionary of numbers grows with its values", "[formats]") {
	constexpr uint32_t COUNT = 50000;
	PrimitiveDictionary<int64_t> dictionary(Allocator::DefaultAllocator(), COUNT, 1);
	const auto value = [](uint32_t index) {
		return int64_t(index) * 7919;
	};
	for (uint32_t index = 0; index < COUNT; index++) {
		REQUIRE(dictionary.Insert<true>(value(index)) == index);
	}
	REQUIRE_FALSE(dictionary.IsFull());
	uint32_t next = 0;
	bool in_order = true;
	dictionary.IterateTargetValues([&](const int64_t &target) { in_order = in_order && target == value(next++); });
	REQUIRE(in_order);
	REQUIRE(next == COUNT);
	const auto target = dictionary.TakeTargetData();
	REQUIRE(target.size == COUNT * sizeof(int64_t));
}

TEST_CASE("The target of a primitive dictionary of strings grows up to its maximum", "[formats]") {
	constexpr uint32_t COUNT = 20000;
	constexpr idx_t ENTRY_SIZE = sizeof(uint32_t) + 24;
	PrimitiveDictionary<string_t, string_t, LengthPrefixedOperator> dictionary(Allocator::DefaultAllocator(), COUNT,
	                                                                           (COUNT - 1) * ENTRY_SIZE);
	const auto value = [](uint32_t index) {
		return "a string of length " + to_string(10000 + index);
	};
	for (uint32_t index = 0; index + 1 < COUNT; index++) {
		REQUIRE(dictionary.Insert<true>(string_t(value(index))) == index);
	}
	REQUIRE_FALSE(dictionary.IsFull());
	for (uint32_t index = 0; index + 1 < COUNT; index++) {
		REQUIRE(dictionary.GetIndex(string_t(value(index))) == index);
	}
	uint32_t next = 0;
	bool in_order = true;
	dictionary.IterateTargetValues(
	    [&](const string_t &target) { in_order = in_order && target.GetString() == value(next++); });
	REQUIRE(in_order);
	REQUIRE(next == COUNT - 1);
	REQUIRE(dictionary.Insert<true>(string_t(value(COUNT - 1))) == NumericLimits<uint32_t>::Maximum());
	REQUIRE(dictionary.IsFull());
}
