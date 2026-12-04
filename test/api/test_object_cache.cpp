#include "catch.hpp"
#include "duckdb/common/lru_cache.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <thread>

using namespace duckdb; // NOLINT

namespace {

struct TestObject : public ObjectCacheEntry {
	int value;
	TestObject(int value) : value(value) {
	}
	~TestObject() override = default;
	string GetObjectType() override {
		return ObjectType();
	}
	static string ObjectType() {
		return "TestObject";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}
};

struct AnotherTestObject : public ObjectCacheEntry {
	int value;
	AnotherTestObject(int value) : value(value) {
	}
	~AnotherTestObject() override = default;
	string GetObjectType() override {
		return ObjectType();
	}
	static string ObjectType() {
		return "AnotherTestObject";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}
};

struct EvictableTestObject : public ObjectCacheEntry {
	int value;
	idx_t size;
	EvictableTestObject(int value, idx_t size) : value(value), size(size) {
	}
	~EvictableTestObject() override = default;
	string GetObjectType() override {
		return ObjectType();
	}
	static string ObjectType() {
		return "EvictableTestObject";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(size);
	}
};

struct CountedTestObject : public ObjectCacheEntry {
	CountedTestObject(Allocator &allocator, idx_t size) : data(allocator.Allocate(size)) {
	}
	string GetObjectType() override {
		return ObjectType();
	}
	static string ObjectType() {
		return "CountedTestObject";
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(data.GetSize());
	}
	bool IsMemoryCounted() const override {
		return true;
	}
	AllocatedData data;
};

} // namespace

TEST_CASE("Test ObjectCache", "[api][object_cache]") {
	DuckDB db;
	Connection con(db);
	auto &context = *con.context;

	auto &cache = ObjectCache::GetObjectCache(context);

	REQUIRE(cache.GetObject("test") == nullptr);
	cache.Put("test", make_shared_ptr<TestObject>(42));

	REQUIRE(cache.GetObject("test") != nullptr);

	cache.Delete("test");
	REQUIRE(cache.GetObject("test") == nullptr);

	REQUIRE(cache.GetOrCreate<TestObject>("test", 42) != nullptr);
	REQUIRE(cache.Get<TestObject>("test") != nullptr);
	REQUIRE(cache.GetOrCreate<TestObject>("test", 1337)->value == 42);
	REQUIRE(cache.Get<TestObject>("test")->value == 42);

	REQUIRE(cache.GetOrCreate<AnotherTestObject>("test", 13) == nullptr);
}

TEST_CASE("Test ObjectCache memory accounting", "[api][object_cache]") {
	DuckDB db;
	Connection con(db);
	auto &context = *con.context;
	auto &cache = ObjectCache::GetObjectCache(context);
	auto &buffer_pool = DatabaseInstance::GetDatabase(context).GetBufferPool();
	const idx_t initial_memory = buffer_pool.GetUsedMemory();

	// Put and check accountable memory for buffer pool.
	constexpr idx_t obj_size = 1024 * 1024;
	cache.Put("evictable1", make_shared_ptr<EvictableTestObject>(1, obj_size));
	const idx_t after_put_memory = buffer_pool.GetUsedMemory();
	REQUIRE(after_put_memory == initial_memory + obj_size);

	// Delete and check accountable memory for buffer pool.
	cache.Delete("evictable1");
	const idx_t after_delete_memory = buffer_pool.GetUsedMemory();
	REQUIRE(after_delete_memory == initial_memory);
}

TEST_CASE("Test ObjectCache entries counted by their allocator", "[api][object_cache]") {
	DuckDB db;
	Connection con(db);
	auto &context = *con.context;
	auto &cache = ObjectCache::GetObjectCache(context);
	auto &buffer_pool = DatabaseInstance::GetDatabase(context).GetBufferPool();
	auto &allocator = BufferAllocator::Get(context);
	const idx_t initial_memory = buffer_pool.GetUsedMemory();

	constexpr idx_t obj_size = 1024 * 1024;
	cache.Put("counted0", make_shared_ptr<CountedTestObject>(allocator, obj_size));
	cache.Put("counted1", make_shared_ptr<CountedTestObject>(allocator, obj_size));
	REQUIRE(buffer_pool.GetUsedMemory() == initial_memory + 2 * obj_size);
	REQUIRE(cache.GetCurrentMemory() == 2 * obj_size);

	auto held = cache.Get<CountedTestObject>("counted0");
	REQUIRE(cache.EvictToReduceMemory(2 * obj_size) == 2 * obj_size);
	REQUIRE(cache.IsEmpty());
	REQUIRE(buffer_pool.GetUsedMemory() == initial_memory + obj_size);
	held.reset();
	REQUIRE(buffer_pool.GetUsedMemory() == initial_memory);

	cache.Put("counted2", make_shared_ptr<CountedTestObject>(allocator, obj_size));
	REQUIRE(buffer_pool.GetUsedMemory() == initial_memory + obj_size);
	cache.Delete("counted2");
	REQUIRE(buffer_pool.GetUsedMemory() == initial_memory);
}

TEST_CASE("Test the buffer pool evicts ObjectCache entries counted by their allocator", "[api][object_cache]") {
	DuckDB db;
	Connection con(db);
	auto &context = *con.context;
	auto &cache = ObjectCache::GetObjectCache(context);
	auto &buffer_pool = DatabaseInstance::GetDatabase(context).GetBufferPool();
	auto &allocator = BufferAllocator::Get(context);
	const idx_t initial_memory = buffer_pool.GetUsedMemory();

	constexpr idx_t obj_size = 1024 * 1024;
	constexpr idx_t num_objects = 4;
	const idx_t memory_limit = initial_memory + num_objects * obj_size;
	buffer_pool.SetLimit(memory_limit);
	for (idx_t idx = 0; idx < num_objects; ++idx) {
		cache.Put(StringUtil::Format("counted%llu", idx), make_shared_ptr<CountedTestObject>(allocator, obj_size));
	}
	REQUIRE(cache.GetEntryCount() == num_objects);
	REQUIRE(buffer_pool.GetUsedMemory() == memory_limit);

	auto data = allocator.Allocate(2 * obj_size);
	REQUIRE(cache.GetEntryCount() == num_objects - 2);
	REQUIRE(cache.GetObject("counted0") == nullptr);
	REQUIRE(cache.GetObject("counted1") == nullptr);
	REQUIRE(cache.GetObject("counted2") != nullptr);
	REQUIRE(buffer_pool.GetUsedMemory() == memory_limit);
}

TEST_CASE("Test ObjectCache Manual Eviction", "[api][object_cache]") {
	DuckDB db;
	Connection con(db);
	auto &context = *con.context;
	auto &cache = ObjectCache::GetObjectCache(context);
	auto &buffer_pool = DatabaseInstance::GetDatabase(context).GetBufferPool();
	const idx_t initial_memory = buffer_pool.GetUsedMemory();
	REQUIRE(cache.IsEmpty());

	// Put and check accountable memory for buffer pool.
	constexpr idx_t obj_size = 1024 * 1024;
	constexpr idx_t obj_count = 10;
	for (idx_t idx = 0; idx < obj_count; ++idx) {
		cache.Put(StringUtil::Format("evictable%llu", idx), make_shared_ptr<EvictableTestObject>(idx, obj_size));
	}
	REQUIRE(cache.GetEntryCount() == 10);
	const idx_t after_put_memory = buffer_pool.GetUsedMemory();
	REQUIRE(after_put_memory == initial_memory + obj_size * obj_count);

	// Evict 5 objects, leaving 5 objects in cache
	const idx_t bytes_to_free = 5 * obj_size;
	idx_t freed = cache.EvictToReduceMemory(bytes_to_free);
	REQUIRE(freed >= bytes_to_free); // Should free at least the requested amount
	REQUIRE(cache.GetCurrentMemory() == 5 * obj_size);
	REQUIRE(cache.GetEntryCount() == 5);

	// First five items should be evicted.
	for (idx_t idx = 0; idx < 5; ++idx) {
		auto value = cache.GetObject(StringUtil::Format("evictable%llu", idx));
		REQUIRE(value == nullptr);
	}

	// Later five items should be kept.
	for (idx_t idx = 5; idx < 10; ++idx) {
		auto value = cache.GetObject(StringUtil::Format("evictable%llu", idx));
		REQUIRE(value != nullptr);
	}
	REQUIRE(!cache.IsEmpty());
}

TEST_CASE("Test ObjectCache memory reads without the lock", "[api][object_cache]") {
	DuckDB db;
	Connection con(db);
	auto &context = *con.context;
	auto &cache = ObjectCache::GetObjectCache(context);

	constexpr idx_t obj_size = 1024 * 1024;
	constexpr idx_t capacity = 4 * obj_size;
	cache.SetMaxMemory(capacity);
	REQUIRE(cache.GetMaxMemoryRacy() == capacity);
	REQUIRE(cache.GetCurrentMemoryRacy() == cache.GetCurrentMemory());

	for (idx_t idx = 0; idx < 6; ++idx) {
		cache.Put(StringUtil::Format("evictable%llu", idx), make_shared_ptr<EvictableTestObject>(idx, obj_size));
		REQUIRE(cache.GetCurrentMemoryRacy() == cache.GetCurrentMemory());
	}
	REQUIRE(cache.GetCurrentMemoryRacy() == capacity);

	cache.Delete("evictable5");
	REQUIRE(cache.GetCurrentMemoryRacy() == capacity - obj_size);

	std::atomic<bool> done {false};
	std::thread writer([&]() {
		for (idx_t idx = 0; idx < 1000; ++idx) {
			auto key = StringUtil::Format("churn%llu", idx % 8);
			cache.Put(key, make_shared_ptr<EvictableTestObject>(idx, obj_size));
			cache.Delete(key);
		}
		done = true;
	});
	while (!done) {
		REQUIRE(cache.GetCurrentMemoryRacy() <= cache.GetMaxMemoryRacy());
	}
	writer.join();
	REQUIRE(cache.GetCurrentMemoryRacy() == cache.GetCurrentMemory());
}

TEST_CASE("Test ObjectCache budget follows the memory limit until it is set", "[api][object_cache]") {
	DuckDB db;
	Connection con(db);
	auto &cache = ObjectCache::GetObjectCache(*con.context);
	constexpr idx_t GIB = 1024ULL * 1024 * 1024;

	REQUIRE_NO_FAIL(con.Query("SET memory_limit = '16GiB'"));
	REQUIRE(cache.GetMaxMemory() == 2 * GIB);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit = '1GiB'"));
	REQUIRE(cache.GetMaxMemory() == ObjectCache::MIN_AUTOMATIC_MAX_MEMORY);

	constexpr idx_t pinned = 64ULL * 1024 * 1024;
	cache.SetMaxMemory(pinned);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit = '16GiB'"));
	REQUIRE(cache.GetMaxMemory() == pinned);
	REQUIRE_NO_FAIL(con.Query("RESET memory_limit"));
	REQUIRE(cache.GetMaxMemory() == pinned);

	cache.SetAutomaticMaxMemory(8 * GIB);
	REQUIRE(cache.GetMaxMemory() == GIB);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit = '16GiB'"));
	REQUIRE(cache.GetMaxMemory() == 2 * GIB);
}
