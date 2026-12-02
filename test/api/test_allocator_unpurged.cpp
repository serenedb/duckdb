#include "catch.hpp"
#include "duckdb/common/allocator.hpp"

#include <cstring>

using namespace duckdb;

TEST_CASE("Freed memory counts toward the allocator's unpurged bytes until a flush", "[api][allocator]") {
	auto &allocator = Allocator::DefaultAllocator();
	if (!allocator.GetUnpurgedMemory().IsValid()) {
		return;
	}
	constexpr idx_t SIZE = 32ULL * 1024ULL * 1024ULL;
	Allocator::FlushAll();
	const auto before = allocator.GetUnpurgedMemory().GetIndex();
	auto data = allocator.AllocateData(SIZE);
	memset(data, 1, SIZE);
	allocator.FreeData(data, SIZE);
	const auto freed = allocator.GetUnpurgedMemory().GetIndex();
	REQUIRE(freed >= before + SIZE / 2);
	Allocator::FlushAll();
	REQUIRE(allocator.GetUnpurgedMemory().GetIndex() < freed);
}
