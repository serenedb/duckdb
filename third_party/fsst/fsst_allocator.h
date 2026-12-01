#ifndef DUCKDB_FSST_ALLOCATOR_INCLUDED_H
#define DUCKDB_FSST_ALLOCATOR_INCLUDED_H

#include <stddef.h>

/* Memory for an encoder: alloc returns NULL when it can't (aligned like malloc), free releases what alloc returned. */
typedef struct {
   void *(*alloc)(void *opaque, size_t size);
   void (*free)(void *opaque, void *ptr);
   void *opaque;
} duckdb_fsst_allocator_t;

#endif /* DUCKDB_FSST_ALLOCATOR_INCLUDED_H */
