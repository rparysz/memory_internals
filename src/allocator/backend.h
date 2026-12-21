/**
 * File: backend.h
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief Internal backend interface: the vtable every allocator strategy
 *        implements, the stats it reports, shared alignment macros, and the
 *        OS wrappers. The orchestrator (allocator.c) talks to backends only
 *        through this; the public API is in mem/allocator.h.
 */

#ifndef BACKEND_H
#define BACKEND_H

#include "mem/allocator.h"
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

// ------------------------------------------------------------------------------------------------
// Common constants and macro helpers
// ------------------------------------------------------------------------------------------------

/** @brief Fundamental alignment every allocation must satisfy (16 on x86-64). */
#define MEM_ALIGN alignof(max_align_t)
/** @brief Round @p x up to a multiple of @p a (a must be a power of two). */
#define MEM_ALIGN_UP(x, a) (((x) + (a) - 1) & ~((a) - 1))
/** @brief Secret XOR'd into the address-derived block magic. */
#define BLOCK_SECRET 0xFEDCBA99u
/** @brief A block's expected magic: its own address XOR BLOCK_SECRET.*/
#define BLOCK_MAGIC(b) ((uint32_t) ((uintptr_t) (b) ^ BLOCK_SECRET))
/** @brief */
#define HUGE_PAGE_SIZE (2u * 1024 * 1024)
// ------------------------------------------------------------------------------------------------
// Typedefs
// ------------------------------------------------------------------------------------------------

/**
 * @brief Backend-reported statistics. The orchestrator copies these into the
 *        public mem_stats_t and adds its own fields (e.g. live_allocations).
 */
typedef struct
{
  size_t bytes_mapped;     ///< bytes the backend holds from the OS
  size_t free_blocks;      ///< free blocks on the free list (0 for backends without one)
  size_t largest_free;     ///< largest single free block (bytes)
  size_t total_free;       ///< total free bytes across all free blocks
  bool ext_frag_applicable; ///< false for size-class backends (slab, tcache), where largest_free is not a meaningful metric
  size_t bytes_in_use;     ///< live block bytes served (header + payload per live alloc)
  size_t live_allocations; ///< live allocation count -- only set by self-accounting backends
  size_t bytes_requested;  ///< sum of live requested sizes -- only set by self-accounting backends
} backend_stats_t;

/**
 * @brief Vtable implemented by each backend (poor-man's polymorphism in C).
 *        Every op takes the backend's opaque @c impl; none sees the handle.
 */
typedef struct
{
  void* (*create)(mem_backend_id_t id);                ///< build impl (self-configures from the id); NULL on failure
  void (*destroy)(void* impl);                         ///< release impl and its memory
  void* (*alloc)(void* impl, size_t size);             ///< allocate; returns user ptr or NULL
  void (*free)(void* impl, void* ptr);                 ///< free; NULL/invalid ptr is a no-op
  size_t (*get_bytes_mapped)(const void*);             ///< O(1) bytes held from the OS
  void (*get_stats)(void* impl, backend_stats_t* out); ///< fill a stats snapshot (may be O(n))
} mem_backend_api_t;

// ------------------------------------------------------------------------------------------------
// Backend getters
// ------------------------------------------------------------------------------------------------

/**
 * @brief Get the mmap backend's vtable.
 */
const mem_backend_api_t* backend_get_mmap_api(void);

/**
 * @brief Get the free-list backend's vtable; serves all FREELIST_* policies.
 */
const mem_backend_api_t* backend_get_freelist_api(void);

/**
 * @brief Get the buddy backend's vtable.
 */
const mem_backend_api_t* backend_get_buddy_api(void);

/**
 * @brief Get the slab backend's vtable.
 */
const mem_backend_api_t* backend_get_slab_api(void);

/**
 * @brief Get the tcache backend's vtable.
 */
const mem_backend_api_t* backend_get_tcache_api();

// ------------------------------------------------------------------------------------------------
// Common inline helper functions
// ------------------------------------------------------------------------------------------------

/**
 * @brief System page size in bytes.
 */
static inline size_t os_get_page_size(void)
{
  return (size_t) sysconf(_SC_PAGESIZE);
}

/**
 * @brief Map @p size anonymous read/write bytes from the kernel.
 * @return the mapping, or NULL on failure (MAP_FAILED translated to NULL).
 */
static inline void* os_mmap(size_t size)
{
  void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  return (p == MAP_FAILED) ? NULL : p;
}

/**
 * @brief Map @p size bytes backed by TRANSPARENT huge pages (THP): an ordinary 4 KiB anonymous
 *        mapping (length rounded up to a 2 MiB multiple) with madvise(MADV_HUGEPAGE) asking the
 *        kernel to collapse it to 2 MiB pages. Best-effort and lazy -- collapse happens on fault,
 *        only across 2 MiB-aligned spans, and the kernel may split back under pressure; the VMA
 *        still reports a 4 KiB KernelPageSize. No privilege or pre-reservation needed.
 * @return the mapping, or NULL on failure (MAP_FAILED translated to NULL).
 */
static inline void* os_mmap_huge(size_t size)
{
  size_t rounded = MEM_ALIGN_UP(size, HUGE_PAGE_SIZE);
  void* p = mmap(NULL, rounded, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  if (p == MAP_FAILED)
  {
    return NULL;
  }
  madvise(p, rounded, MADV_HUGEPAGE);
  return p;
}

/* MAP_HUGE_2MB may be absent from older <sys/mman.h>; derive it from the kernel's encoding. */
#ifndef MAP_HUGE_SHIFT
#define MAP_HUGE_SHIFT 26
#endif
#ifndef MAP_HUGE_2MB
#define MAP_HUGE_2MB (21 << MAP_HUGE_SHIFT)
#endif

/**
 * @brief Map @p size bytes backed by EXPLICIT 2 MiB huge pages from the hugetlb pool
 *        (MAP_HUGETLB | MAP_HUGE_2MB). Unlike THP this is guaranteed, not best-effort: the pages
 *        come from the pre-reserved pool (sysctl vm.nr_hugepages), can't be split to 4 KiB or
 *        swapped, and the VMA reports a 2 MiB KernelPageSize (no AnonHugePages). The mapping FAILS
 *        (returns NULL) if the pool can't satisfy @p size -- the caller must have reserved enough.
 * @return the mapping, or NULL on failure (pool exhausted, or hugetlb unavailable).
 */
static inline void* os_mmap_hugetlb(size_t size)
{
  size_t rounded = MEM_ALIGN_UP(size, HUGE_PAGE_SIZE);
  void* p = mmap(NULL, rounded, PROT_READ | PROT_WRITE,
                 MAP_ANON | MAP_PRIVATE | MAP_HUGETLB | MAP_HUGE_2MB, -1, 0);
  return (p == MAP_FAILED) ? NULL : p;
}

/**
 * @brief Unmap a region from os_mmap (NULL is a no-op).
 */
static inline void os_unmap(void* p, size_t size)
{
  if (p)
  {
    munmap(p, size);
  }
}

static inline void os_discard(void* p, size_t size)
{
  if (p)
  {
    madvise(p, size, MADV_DONTNEED);
  }
}

#endif /* BACKEND_H */
