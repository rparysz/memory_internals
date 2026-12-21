/**
 * File: allocator.c
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief The orchestrator: the public mem_* API layer over a pluggable backend.
 *        It owns two things the backends never see — the allocator handle (carved
 *        from a private slab pool, not malloc'd) and the API-level accounting
 *        (live count + bytes requested). Everything strategy-specific (how memory
 *        is actually carved) is delegated through a vtable to the chosen backend.
 *
 *   caller
 *     |  mem_create(id) / mem_alloc / mem_free / mem_get_stats
 *     v
 *   +-----------------------------------------------------------+
 *   | allocator.c (this file)                                   |
 *   |   mem_allocator_t { backend_api, impl, counters }         |
 *   |   handle pool  (one mmap'd page, slab of handle slots)    |
 *   +-----------------------------------------------------------+
 *     |  backend_api->alloc(impl, size)   (vtable dispatch)
 *     v
 *   +-----------------------------------------------------------+
 *   | a backend: mmap_backend.c / freelist_backend.c            |
 *   |   owns `impl` (its own private state) + bytes_mapped       |
 *   +-----------------------------------------------------------+
 *
 * Ownership split: each backend owns ALL of its own statistics -- bytes_mapped,
 * bytes_in_use, live_allocations and bytes_requested -- and reports them through
 * get_stats (backend_stats_t). The orchestrator is a pure aggregator: it assembles
 * the public mem_stats_t from the backend's snapshot and keeps no hot counters of
 * its own (so a thread-safe backend like tcache can shard those counters per-thread
 * instead of contending on a shared one). Backends get only their opaque `impl`,
 * never this handle.
 */

#include "mem/allocator.h"
#include "backend.h"
#include "log.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

// ------------------------------------------------------------------------------------------------
// Types
// ------------------------------------------------------------------------------------------------

/** @brief The allocator handle (opaque to callers). Binds a backend vtable to its
 *         private state and carries the API-level counters. */
struct mem_allocator_t
{
  const mem_backend_api_t* backend_api;
  void* impl;
};

/**
 * @brief Free-slot link, overlaid on a handle's own storage while it is free.
 *
 * A free handle slot holds no live mem_allocator_t, so we reuse its bytes to
 * thread an intrusive free list — no separate metadata. The _Static_assert below
 * guarantees a slot is large enough to hold this link.
 */
typedef struct allocator_free_slot
{
  struct allocator_free_slot* next; ///< next free slot, or NULL at the tail
} allocator_free_slot_t;

/** @brief The handle pool: one mmap'd page sliced into handle-sized slots, with a
 *         LIFO free list threaded through the free ones (a tiny slab allocator). */
typedef struct
{
  void* page;                       ///< the mmap'd backing page (NULL until first use)
  allocator_free_slot_t* free_head; ///< head of the free-slot list
} allocator_pool_t;

// ------------------------------------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------------------------------------

/** @brief Reinterpret a raw slot address as a free-list link. */
#define SLOT_AT(ptr) ((allocator_free_slot_t*) (ptr))
/** @brief Alignment a handle slot must satisfy. */
#define ALLOCATOR_HANDLE_ALIGN _Alignof(mem_allocator_t)

/** @brief Per-slot stride: sizeof(handle) rounded up to the handle's alignment, so
 *         every slot in the page starts aligned. */
#define ALLOCATOR_HANDLE_SIZE MEM_ALIGN_UP(sizeof(mem_allocator_t), ALLOCATOR_HANDLE_ALIGN)
_Static_assert(ALLOCATOR_HANDLE_SIZE >= sizeof(allocator_free_slot_t), "ALLOCATOR_HANDLE_SIZE is too small");

// ------------------------------------------------------------------------------------------------
// Instances
// ------------------------------------------------------------------------------------------------

/** @brief Process-wide handle pool, lazily initialised on first mem_create. */
static allocator_pool_t g_allocator_pool = {0};

// ------------------------------------------------------------------------------------------------
// Backend dispatch
// ------------------------------------------------------------------------------------------------

/**
 * @brief Map a public backend id to its vtable. All FREELIST_* ids share one
 *        vtable (the freelist backend self-configures its policy from the id in
 *        create); MMAP has its own.
 * @return the backend's static vtable, or NULL for an unknown id.
 */
static const mem_backend_api_t* get_backend_for(const mem_backend_id_t id)
{
  switch (id)
  {
    case MEM_BACKEND_ID_MMAP:
      return backend_get_mmap_api();
    case MEM_BACKEND_ID_FREELIST_BESTFIT:
    case MEM_BACKEND_ID_FREELIST_WORSTFIT:
    case MEM_BACKEND_ID_FREELIST_FIRSTFIT:
    case MEM_BACKEND_ID_FREELIST_NEXTFIT:
      return backend_get_freelist_api();
    case MEM_BACKEND_ID_BUDDY:
      return backend_get_buddy_api();
    case MEM_BACKEND_ID_SLAB:
    case MEM_BACKEND_ID_SLAB_HUGE:
    case MEM_BACKEND_ID_SLAB_HUGETLB:
      return backend_get_slab_api();
    case MEM_BACKEND_ID_TCACHE:
      return backend_get_tcache_api();
  }

  return NULL;
}

// ------------------------------------------------------------------------------------------------
// Handle pool (slab allocator)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Map one page and carve it into handle slots, eagerly threading them all
 *        onto the free list (slot 0 -> slot 1 -> ... -> NULL).
 * @return true on success, false if the mmap failed.
 */
static bool allocator_pool_init(void)
{
  size_t page_size = os_get_page_size();
  size_t n = page_size / ALLOCATOR_HANDLE_SIZE;
  char *base, *last, *p;

  g_allocator_pool.page = os_mmap(page_size);
  if (g_allocator_pool.page == NULL)
  {
    return false;
  }

  base = (char*) g_allocator_pool.page;
  last = base + (n - 1) * ALLOCATOR_HANDLE_SIZE;

  // Link each slot to the next; the loop stops at the last slot so it can be
  // NULL-terminated below (writing past `last` would run off the page).
  for (p = base; p < last; p += ALLOCATOR_HANDLE_SIZE)
  {
    SLOT_AT(p)->next = SLOT_AT(p + ALLOCATOR_HANDLE_SIZE);
  }

  SLOT_AT(p)->next = NULL;
  g_allocator_pool.free_head = (allocator_free_slot_t*) base;

  return true;
}

/**
 * @brief Pop a handle slot off the pool's free list (lazy-init the pool first).
 * @return an uninitialised handle, or NULL if the mmap failed or the pool is
 *         exhausted (every slot handed out).
 */
static mem_allocator_t* allocate_handle(void)
{
  allocator_free_slot_t* free_slot;

  if (g_allocator_pool.page == NULL)
  {
    if (!allocator_pool_init())
    {
      LOG_ERR("Failed to initialize allocator pool");
      return NULL;
    }
  }
  if (g_allocator_pool.free_head == NULL)
  {
    LOG_ERR("handle pool exhausted");
    return NULL;
  }

  free_slot = g_allocator_pool.free_head;
  g_allocator_pool.free_head = free_slot->next;

  return (mem_allocator_t*) free_slot;
}

/**
 * @brief Return a handle slot to the pool by pushing it onto the free list.
 *        Reuses the slot's own bytes as the link (the handle is dead by now).
 */
static void free_handle(mem_allocator_t* a)
{
  allocator_free_slot_t* s = (allocator_free_slot_t*) a;
  s->next = g_allocator_pool.free_head;
  g_allocator_pool.free_head = s;
}

// ------------------------------------------------------------------------------------------------
// Public API
// ------------------------------------------------------------------------------------------------

mem_allocator_t* mem_create(const mem_backend_id_t id)
{
  void* backend_impl = NULL;
  mem_allocator_t* a = NULL;
  const mem_backend_api_t* backend_api = get_backend_for(id);

  if (backend_api == NULL)
  {
    LOG_ERR("backend_api is NULL");
    return NULL;
  }

  backend_impl = backend_api->create(id);

  if (backend_impl == NULL)
  {
    LOG_ERR("backend_impl is NULL");
    return NULL;
  }

  a = allocate_handle();

  if (a == NULL)
  {
    LOG_ERR("failed to allocate handle");
    backend_api->destroy(backend_impl);
    return NULL;
  }

  a->backend_api = backend_api;
  a->impl = backend_impl;

  return a;
}

void mem_destroy(mem_allocator_t* a)
{
  if (a == NULL)
  {
    return;
  }

  a->backend_api->destroy(a->impl);
  free_handle(a);
}

void* mem_alloc(mem_allocator_t* a, size_t size)
{
  void* p;

  if (a == NULL)
  {
    LOG_ERR("Given allocator handle is NULL");
    return NULL;
  }

  if (size == 0)
  {
    return NULL;
  }

  p = a->backend_api->alloc(a->impl, size);

  if (p == NULL)
  {
    return NULL;
  }

  return p;
}

void mem_free(mem_allocator_t* a, void* ptr)
{
  if (a == NULL)
  {
    LOG_ERR("Given allocator handle is NULL");
    return;
  }

  a->backend_api->free(a->impl, ptr);
}

void mem_get_stats(mem_allocator_t* a, mem_stats_t* out_stats)
{
  backend_stats_t bs = {0};

  if (a == NULL)
  {
    LOG_ERR("Given allocator handle is NULL");
    return;
  }

  if (out_stats == NULL)
  {
    LOG_ERR("Given out_status pointer is NULL");
    return;
  }

  a->backend_api->get_stats(a->impl, &bs);

  *out_stats = (mem_stats_t){0};
  out_stats->live_allocations = bs.live_allocations;
  out_stats->bytes_mapped = bs.bytes_mapped;
  out_stats->free_blocks = bs.free_blocks;
  out_stats->largest_free = bs.largest_free;
  out_stats->total_free = bs.total_free;
  out_stats->ext_frag_applicable = bs.ext_frag_applicable;
  out_stats->bytes_requested = bs.bytes_requested;
  out_stats->bytes_in_use = bs.bytes_in_use;
}

size_t mem_live_allocations(const mem_allocator_t* a)
{
  backend_stats_t bs = {0};

  if (a == NULL)
  {
    LOG_ERR("Given allocator handle is NULL");
    return 0;
  }

  a->backend_api->get_stats(a->impl, &bs);
  return bs.live_allocations;
}

size_t mem_bytes_mapped(const mem_allocator_t* a)
{
  if (a == NULL)
  {
    LOG_ERR("Given allocator handle is NULL");
    return 0;
  }

  return a->backend_api->get_bytes_mapped(a->impl);
}
