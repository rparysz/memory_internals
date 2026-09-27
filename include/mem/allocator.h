#ifndef MEM_ALLOCATOR_H
#define MEM_ALLOCATOR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct mem_allocator mem_allocator;

/* Create / destroy an allocator instance. destroy on a non-empty allocator
 * (live allocations remaining) is a leak the tests should catch. */
mem_allocator* mem_create(void);
void mem_destroy(mem_allocator* a);

/* Return >= size usable bytes, 16-byte aligned, or NULL on failure.
 * size == 0 returns NULL. */
void* mem_alloc(mem_allocator* a, size_t size);

/* Release a block from mem_alloc on the same allocator. NULL is a no-op. */
void mem_free(mem_allocator* a, void* ptr);

/* Introspection for tests and benchmarks. */
size_t mem_live_allocations(const mem_allocator* a);
size_t mem_bytes_mapped(const mem_allocator* a);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MEM_ALLOCATOR_H */
