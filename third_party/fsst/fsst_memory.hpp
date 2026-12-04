#pragma once

#include "fsst_allocator.h"

#include <cstddef>
#include <cstdlib>
#include <memory>
#include <new>

namespace fsst_memory {

inline duckdb_fsst_allocator_t DefaultAllocator() {
   return {[](void *, size_t size) { return malloc(size); }, [](void *, void *ptr) { free(ptr); }, nullptr};
}

// an STL allocator over the caller's allocate/free pair, throwing std::bad_alloc when it returns NULL
template <class T>
struct Allocator {
   using value_type = T;

   explicit Allocator(const duckdb_fsst_allocator_t &pair) : pair(pair) {}
   template <class U>
   Allocator(const Allocator<U> &other) : pair(other.pair) {}

   T *allocate(size_t n) {
      void *p = pair.alloc(pair.opaque, n * sizeof(T));
      if (!p) {
         throw std::bad_alloc();
      }
      return static_cast<T *>(p);
   }
   void deallocate(T *p, size_t) noexcept { pair.free(pair.opaque, p); }

   friend bool operator==(const Allocator &lhs, const Allocator &rhs) {
      return lhs.pair.alloc == rhs.pair.alloc && lhs.pair.free == rhs.pair.free && lhs.pair.opaque == rhs.pair.opaque;
   }

   duckdb_fsst_allocator_t pair;
};

template <class T>
struct Destroy {
   void operator()(T *p) const noexcept {
      p->~T();
      Allocator<T>(pair).deallocate(p, 1);
   }

   duckdb_fsst_allocator_t pair;
};

// an object constructed in memory from the caller's allocator
template <class T>
using Owned = std::unique_ptr<T, Destroy<T>>;

template <class T>
Owned<T> MakeOwned(const duckdb_fsst_allocator_t &pair) {
   T *p = Allocator<T>(pair).allocate(1);
   return Owned<T>(new (p) T(), Destroy<T> {pair});
}

} // namespace fsst_memory
