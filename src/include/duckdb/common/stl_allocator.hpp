//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/stl_allocator.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

template <class T>
class stl_allocator { // NOLINT: match stl case
public:
	//! Typedefs
	typedef T value_type;
	typedef std::size_t size_type;
	typedef std::ptrdiff_t difference_type;
	typedef value_type &reference;
	typedef value_type const &const_reference;
	typedef value_type *pointer;
	typedef value_type const *const_pointer;

	//! Propagation traits
	using propagate_on_container_copy_assignment = std::true_type;
	using propagate_on_container_move_assignment = std::true_type;
	using propagate_on_container_swap = std::true_type;
	using is_always_equal = std::false_type;

	//! Rebind
	template <class U>
	struct rebind {
		using other = stl_allocator<U>;
	};

public:
	stl_allocator(Allocator &allocator_p) noexcept // NOLINT: allow implicit conversion
	    : allocator(allocator_p) {
	}
	template <class U>
	stl_allocator(const stl_allocator<U> &other) noexcept // NOLINT: allow implicit conversion
	    : allocator(other.GetAllocator()) {
	}

public:
	pointer allocate(size_type n) { // NOLINT: match stl case
		return reinterpret_cast<pointer>(allocator.get().AllocateData(n * sizeof(T)));
	}

	void deallocate(pointer p, size_type n) noexcept { // NOLINT: match stl case
		allocator.get().FreeData(data_ptr_cast(p), n * sizeof(T));
	}

	template <class U, class... Args>
	void construct(U *p, Args &&...args) { // NOLINT: match stl case
		::new (p) U(std::forward<Args>(args)...);
	}

	template <class U>
	void destroy(U *p) noexcept { // NOLINT: match stl case
		p->~U();
	}

	pointer address(reference x) const { // NOLINT: match stl case
		return &x;
	}

	const_pointer address(const_reference x) const { // NOLINT: match stl case
		return &x;
	}

	Allocator &GetAllocator() const {
		return allocator.get();
	}

public:
	bool operator==(const stl_allocator &other) const noexcept {
		return &allocator.get() == &other.allocator.get();
	}
	bool operator!=(const stl_allocator &other) const noexcept {
		return !(*this == other);
	}

private:
	//! Need to use std::reference_wrapper because "reference" is already a typedef
	std::reference_wrapper<Allocator> allocator;
};

template <class T>
using allocator_vector = vector<T, false, stl_allocator<T>>;

} // namespace duckdb
