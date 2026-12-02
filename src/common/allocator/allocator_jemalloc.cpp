#define DUCKDB_JEMALLOC_DECAY 1
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"

#include <cstdint>

#if defined(DUCKDB_ENABLE_JEMALLOC)
#if !defined(WIN32) && INTPTR_MAX == INT64_MAX

#include "jemalloc/jemalloc.h"

#else
#error "jemalloc support is only available on 64-bit Linux with DUCKDB_ENABLE_JEMALLOC enabled"
#endif

namespace duckdb {

static string PurgeArenaString(idx_t arena_idx) {
	return StringUtil::Format("arena.%llu.purge", arena_idx);
}

static void JemallocCTL(const char *name, void *old_ptr, size_t *old_len, void *new_ptr, size_t new_len) {
	if (mallctl(name, old_ptr, old_len, new_ptr, new_len) != 0) {
#ifdef DEBUG
		throw InternalException("mallctl failed for setting \"%s\"", name);
#endif
	}
}

template <class T>
static void SetJemallocCTL(const char *name, T &val) {
	JemallocCTL(name, nullptr, nullptr, &val, sizeof(T));
}

static void SetJemallocCTL(const char *name) {
	JemallocCTL(name, nullptr, nullptr, nullptr, 0);
}

template <class T>
static T GetJemallocCTL(const char *name) {
	T result;
	size_t len = sizeof(T);
	JemallocCTL(name, &result, &len, nullptr, 0);
	return result;
}

data_ptr_t Allocator::DefaultAllocate(PrivateAllocatorData *private_data, idx_t size) {
	return data_ptr_cast(malloc(size));
}

void Allocator::DefaultFree(PrivateAllocatorData *private_data, data_ptr_t pointer, idx_t size) {
	free(pointer);
}

data_ptr_t Allocator::DefaultReallocate(PrivateAllocatorData *private_data, data_ptr_t pointer, idx_t old_size,
                                        idx_t size) {
	return data_ptr_cast(realloc(pointer, size));
}

optional_idx Allocator::DecayDelay() {
	return NumericCast<idx_t>(DUCKDB_JEMALLOC_DECAY);
}

optional_idx Allocator::GetUnpurgedMemory() const {
	if (allocate_function != DefaultAllocate || free_function != DefaultFree ||
	    reallocate_function != DefaultReallocate) {
		return optional_idx();
	}
	uint64_t epoch = 1;
	if (mallctl("epoch", nullptr, nullptr, &epoch, sizeof(epoch)) != 0) {
		return optional_idx();
	}
	size_t page = 0;
	size_t page_size = sizeof(page);
	if (mallctl("arenas.page", &page, &page_size, nullptr, 0) != 0) {
		return optional_idx();
	}
	idx_t pages = 0;
	for (const auto stat : {"stats.arenas.0.pdirty", "stats.arenas.0.pmuzzy"}) {
		size_t mib[4];
		size_t mib_size = 4;
		if (mallctlnametomib(stat, mib, &mib_size) != 0) {
			return optional_idx();
		}
		mib[2] = MALLCTL_ARENAS_ALL;
		size_t value = 0;
		size_t value_size = sizeof(value);
		if (mallctlbymib(mib, mib_size, &value, &value_size, nullptr, 0) != 0) {
			return optional_idx();
		}
		pages += value;
	}
	return optional_idx(pages * page);
}

//! A thread runs without a tcache when jemalloc had no memory for one, and flushing it then fails
static void FlushThreadCache() {
	bool enabled = false;
	size_t enabled_size = sizeof(enabled);
	if (mallctl("thread.tcache.enabled", &enabled, &enabled_size, nullptr, 0) != 0 || !enabled) {
		return;
	}
	SetJemallocCTL("thread.tcache.flush");
}

bool Allocator::SupportsFlush() {
	return true;
}

void Allocator::ThreadFlush(bool allocator_background_threads, idx_t threshold, idx_t thread_count) {
	if (!allocator_background_threads) {
		// We flush after exceeding the threshold
		if (GetJemallocCTL<uint64_t>("thread.peak.read") <= threshold) {
			return;
		}

		// Flush thread-local cache
		FlushThreadCache();

		// Reset the peak after flushing
		SetJemallocCTL("thread.peak.reset");
	}
}

void Allocator::ThreadIdle() {
	// Indicate that this thread is idle
	SetJemallocCTL("thread.idle");

	// Reset the peak after resetting
	SetJemallocCTL("thread.peak.reset");
}

void Allocator::FlushAll() {
	// Flush thread-local cache
	FlushThreadCache();

	// Flush all arenas
	const auto purge_arena = PurgeArenaString(MALLCTL_ARENAS_ALL);
	SetJemallocCTL(purge_arena.c_str());

	// Reset the peak after resetting
	SetJemallocCTL("thread.peak.reset");
}

void Allocator::SetBackgroundThreads(bool enable) {
#ifndef __APPLE__
	SetJemallocCTL("background_thread", enable);
#endif
}

} // namespace duckdb

#endif
