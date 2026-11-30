//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/formats/arena_span.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/storage/arena_allocator.hpp"

#include <new>
#include <string_view>
#include <type_traits>

namespace duckdb {

//! A list whose elements live in an ArenaAllocator: decoded wire formats keep their lists in one, so a decoded
//! message is a few arena blocks instead of a vector per list
template <class T>
class ArenaSpan {
	static_assert(std::is_trivially_destructible<T>::value, "arena elements are never destroyed");

public:
	ArenaSpan() = default;

	static ArenaSpan Allocate(ArenaAllocator &arena, idx_t count) {
		ArenaSpan result;
		if (count == 0) {
			return result;
		}
		auto memory = reinterpret_cast<T *>(arena.AllocateAligned(count * sizeof(T)));
		for (idx_t i = 0; i < count; i++) {
			new (memory + i) T();
		}
		result.elements = memory;
		result.count = UnsafeNumericCast<uint32_t>(count);
		return result;
	}

	idx_t size() const {
		return count;
	}
	bool empty() const {
		return count == 0;
	}
	T &operator[](idx_t i) {
		D_ASSERT(i < count);
		return elements[i];
	}
	const T &operator[](idx_t i) const {
		D_ASSERT(i < count);
		return elements[i];
	}
	T *begin() {
		return elements;
	}
	T *end() {
		return elements + count;
	}
	const T *begin() const {
		return elements;
	}
	const T *end() const {
		return elements + count;
	}
	const T &back() const {
		D_ASSERT(count > 0);
		return elements[count - 1];
	}

private:
	T *elements = nullptr;
	uint32_t count = 0;
};

//! The strings of a list, joined by a separator
inline string JoinArenaStrings(const ArenaSpan<std::string_view> &parts, const string &separator) {
	string result;
	for (idx_t i = 0; i < parts.size(); i++) {
		if (i) {
			result += separator;
		}
		result.append(parts[i].data(), parts[i].size());
	}
	return result;
}

} // namespace duckdb
