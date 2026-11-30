//===----------------------------------------------------------------------===//
//                         DuckDB
//
// thrift_view.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/storage/arena_allocator.hpp"
#include "thrift_compact_reader.hpp"

#include <new>
#include <type_traits>

namespace duckdb {

//! The arena that holds the lists of decoded Thrift views; the views point into it and into the bytes they were
//! decoded from, so both live as long as the views
using ThriftArena = ArenaAllocator;

//! A list of a Thrift view: its elements live in a ThriftArena
template <class T>
class ThriftSpan {
	static_assert(std::is_trivially_destructible<T>::value, "arena elements are never destroyed");

public:
	ThriftSpan() = default;

	static ThriftSpan Allocate(ThriftArena &arena, idx_t count) {
		ThriftSpan result;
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
inline string ThriftJoin(const ThriftSpan<std::string_view> &parts, const string &separator) {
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
