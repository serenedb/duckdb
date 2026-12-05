#include "catch.hpp"
#include "duckdb/formats/arena_span.hpp"
#include "test_exception_matcher.hpp"

#include <string_view>

using namespace duckdb;

TEST_CASE("Arena spans hold default elements and join their strings", "[formats]") {
	ArenaAllocator arena(Allocator::DefaultAllocator());
	REQUIRE(ArenaSpan<int64_t>::Allocate(arena, 0).empty());

	auto numbers = ArenaSpan<int64_t>::Allocate(arena, 3);
	REQUIRE(numbers.size() == 3);
	REQUIRE(numbers[0] == 0);
	numbers[2] = 7;
	REQUIRE(numbers.back() == 7);
	int64_t sum = 0;
	for (auto number : numbers) {
		sum += number;
	}
	REQUIRE(sum == 7);
	REQUIRE_THROWS_MATCHES(
	    numbers[3], std::exception,
	    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("index 3 within vector of size 3")));
	REQUIRE_THROWS_MATCHES(ArenaSpan<int64_t>().back(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("within vector of size 0")));

	auto parts = ArenaSpan<std::string_view>::Allocate(arena, 3);
	parts[0] = "a";
	parts[1] = "bc";
	parts[2] = "d";
	REQUIRE(JoinArenaStrings(parts, ".") == "a.bc.d");
	REQUIRE(JoinArenaStrings(ArenaSpan<std::string_view>(), ".").empty());
}

TEST_CASE("Arena lists keep their elements as they grow and do not move once reserved", "[formats]") {
	ArenaAllocator arena(Allocator::DefaultAllocator());
	ArenaSpan<int64_t> list;
	REQUIRE(list.empty());
	for (int64_t i = 0; i < 100; i++) {
		list.Append(arena) = i;
	}
	REQUIRE(list.size() == 100);
	int64_t expected = 0;
	for (auto value : list) {
		REQUIRE(value == expected++);
	}

	ArenaSpan<int64_t> reserved;
	reserved.Reserve(arena, 10);
	const int64_t *first = &reserved.Append(arena);
	for (int64_t i = 1; i < 10; i++) {
		reserved.Append(arena) = i;
	}
	REQUIRE(&reserved[0] == first);
	REQUIRE(reserved[9] == 9);
	const auto &read_only = reserved;
	REQUIRE(read_only[9] == 9);
	REQUIRE(read_only.end() - read_only.begin() == 10);
	reserved.Reserve(arena, 0);
	REQUIRE(&reserved[0] == first);

	auto fixed = ArenaSpan<int64_t>::Allocate(arena, 2);
	fixed[0] = 7;
	fixed.push_back(arena, 8);
	REQUIRE(fixed.size() == 3);
	REQUIRE(fixed[0] == 7);
	REQUIRE(fixed[1] == 0);
	REQUIRE(fixed.back() == 8);

	auto copied = ArenaSpan<int64_t>::Copy(arena, duckdb::vector<int64_t> {3, 1, 2});
	REQUIRE(copied.size() == 3);
	REQUIRE(copied[0] == 3);
	REQUIRE(copied.back() == 2);
	REQUIRE(ArenaSpan<int64_t>::Copy(arena, duckdb::vector<int64_t>()).empty());
}

TEST_CASE("Arena strings copy their bytes into the arena", "[formats]") {
	ArenaAllocator arena(Allocator::DefaultAllocator());
	string source = "pudge";
	const auto copy = ArenaString(arena, source);
	source[0] = 'x';
	REQUIRE(copy == "pudge");
	REQUIRE(ArenaString(arena, std::string_view()).empty());
}
