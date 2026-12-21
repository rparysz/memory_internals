/**
 *
 * File: allocator.h
 *
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief Interface for allocator
 */

#ifndef ALLOCATOR_H
#define ALLOCATOR_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief Opaque allocator handle. Created with mem_create(), released with
 *        mem_destroy(); the concrete layout is private to allocator.c.
 */
typedef struct mem_allocator_t mem_allocator_t;

/**
 * @brief Free-space statistics (see mem_get_stats). Fragmentation ratio can be
 *        derived as 1 - largest_free / total_free.
 */
typedef struct
{
  size_t free_blocks;
  size_t largest_free;
  size_t total_free;
  bool ext_frag_applicable; ///< external fragmentation is meaningful only for coalescing backends. false for size-class backends (slab, tcache), where largest_free predicts no allocation failure.
  size_t live_allocations;
  size_t bytes_mapped;
  size_t bytes_requested; ///< sum of live requested sizes (what callers asked for)
  size_t bytes_in_use;    ///< sum of live block sizes handed out (requested + header + internal waste)
} mem_stats_t;

/**
 * @brief Selects which backend strategy mem_create() instantiates.
 */
typedef enum
{
  MEM_BACKEND_ID_MMAP,
  MEM_BACKEND_ID_FREELIST_FIRSTFIT,
  MEM_BACKEND_ID_FREELIST_BESTFIT,
  MEM_BACKEND_ID_FREELIST_WORSTFIT,
  MEM_BACKEND_ID_FREELIST_NEXTFIT,
  MEM_BACKEND_ID_BUDDY,
  MEM_BACKEND_ID_SLAB,
  MEM_BACKEND_ID_SLAB_HUGE,    ///< slab arena backed by 2 MiB TRANSPARENT huge pages (THP, best-effort); else identical to SLAB
  MEM_BACKEND_ID_SLAB_HUGETLB, ///< slab arena backed by EXPLICIT 2 MiB hugetlb pages (needs vm.nr_hugepages reserved); else identical to SLAB
  MEM_BACKEND_ID_TCACHE,       ///< thread-local caches over a locked central pool; the only thread-safe backend
} mem_backend_id_t;

/**
 * @brief Create an allocator backed by the given strategy.
 *
 * @param id which backend to instantiate.
 * @return a new allocator handle, or NULL on failure.
 *
 * @note Thread safety: only MEM_BACKEND_ID_TCACHE is safe for concurrent use from
 *       multiple threads. Every other backend is single-thread-use by design -- the
 *       caller must serialize all alloc/free/stats access (or wrap it in a lock).
 *       mem_destroy must be called with no other thread still using the allocator.
 */
mem_allocator_t* mem_create(const mem_backend_id_t id);

/**
 * @brief Destroy an allocator and return all its memory to the OS.
 *
 * @param a the allocator (NULL is a no-op).
 */
void mem_destroy(mem_allocator_t* a);

/**
 * @brief Allocate at least @p size bytes, aligned for any fundamental type.
 *
 * @param a    the allocator.
 * @param size bytes requested (0 returns NULL).
 * @return pointer to the memory, or NULL on failure.
 */
void* mem_alloc(mem_allocator_t* a, size_t size);

/**
 * @brief Release a block previously returned by mem_alloc() on @p a.
 *
 * @param a   the allocator.
 * @param ptr the block to free (NULL is a no-op).
 */
void mem_free(mem_allocator_t* a, void* ptr);

/**
 * @brief Fill a full statistics snapshot for the allocator (live counts, mapped
 *        bytes, and free-list fragmentation). The free-list fields require an
 *        O(n) walk, so prefer mem_live_allocations()/mem_bytes_mapped() when you
 *        only need those single O(1) values.
 *
 * @param a         the allocator.
 * @param out_stats destination; filled on return (untouched if @p a is NULL).
 */
void mem_get_stats(mem_allocator_t* a, mem_stats_t* out_stats);

/**
 * @brief Number of allocations currently live (allocated but not yet freed).
 *
 * @param a the allocator.
 * @return the live allocation count.
 */
size_t mem_live_allocations(const mem_allocator_t* a);

/**
 * @brief Bytes currently held from the OS. Strategy-specific: the mmap backend
 *        tracks the page-rounded footprint per allocation; the freelist backend
 *        reports its fixed arena size.
 *
 * @param a the allocator.
 * @return mapped bytes.
 */
size_t mem_bytes_mapped(const mem_allocator_t* a);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ALLOCATOR_H */
