/**
 * File: slab_backend.c
 * Author: Rafal Parysz
 * Date: Wed 21 Oct 2026
 *
 * @brief Segregated-size-class (slab) allocator backend -- the glibc-bin /
 *        Linux-SLUB small-object strategy.
 *
 * Requests are bucketed into fixed SIZE CLASSES spaced 16 B apart (16, 32, ..., 512).
 * There is one free list per class. alloc rounds the request up to a class and pops
 * that class's list head -- O(1), no search, no splitting. free pushes the block back
 * onto its class list -- O(1). When a class's list is empty, a fresh SLAB (a 4 KiB chunk)
 * is carved off the arena into many blocks of that one class and threaded onto the list.
 * No splitting across classes, no coalescing: that is the whole simplicity.
 *
 * Memory comes from one arena (its own mmap), handed out as slabs by a bump pointer.
 * The impl lives in a separate mmap (not inside the arena).
 *
 *   arena (own mmap, SLAB_ARENA_SIZE)
 *   +-----------------+-----------------+----------------------------------+
 *   | slab (class A)  | slab (class B)  |        un-carved                 |
 *   +-----------------+-----------------+----------------------------------+
 *   ^ arena_base                        ^ bump                    ^ arena_end
 *                                       (next slab carved here)   (= base + SIZE)
 *
 * The bump pointer splits the arena in two: everything left of `bump` has been carved into
 * class slabs; everything right is un-committed, free to become any class on demand.
 * OOM = bump reaches arena_end with an empty class list.
 *
 * SIZE CLASSES (CLASS_SPACING=16, MAX payload=512 -> NUM_CLASSES=32).
 * A class is named by the PAYLOAD it serves; the carved block is header + payload:
 *
 *   class idx:  0     1     2    ...        31
 *   payload:   16 B  32 B  48 B  ...       512 B
 *
 * One SLAB = one 4 KiB chunk sliced into N = SLAB_SIZE / block_size whole blocks of a single
 * class, all pushed onto that class's list at once. The leftover bytes that can't hold another
 * whole block (SLAB_SIZE % block_size) sit at the tail of the slab, unused -- wasted slack:
 *
 *   free_lists[ci] -> [blk] -> [blk] -> [blk] -> ... -> NULL   (singly-linked, LIFO)
 *                     \________ one carved slab's worth ______/
 *
 * One block (in-place header; links valid only while free):
 *
 *   +------------------+--------------------------------+
 *   | block_t header   |   payload (user bytes)         |
 *   +------------------+--------------------------------+
 *   |<-BLOCK_HEADER_SZ>|<--- payload_size_for_class --->|
 *                      ^ returned to caller (MEM_ALIGN-aligned)
 *
 * TRADE-OFFS (vs the coalescing backends):
 *   + O(1) alloc/free, no search, and low INTERNAL fragmentation (16 B spacing
 *     rounds tightly -- much less waste than buddy's power-of-two rounding).
 *   - No large-object path: the biggest block is one class (512 B).
 *   - No cross-class reuse: memory committed to a class stays in that class, so
 *     free blocks can be stranded when demand shifts to other classes (class
 *     stranding); a fully-free slab is never reclaimed in this v1.
 *
 * Lists are singly-linked (front push/pop only, no middle removal), so no prev
 * link and no safe-linking is needed. `magic` + `is_free` catch foreign/corrupt
 * pointers and double-free (a double-free here would otherwise cycle the list).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "backend.h"
#include "log.h"
#include "mem/allocator.h"

// ------------------------------------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------------------------------------

/** @brief Spacing between adjacent size classes, in bytes (must be a multiple of MEM_ALIGN). */
#define CLASS_SPACING 16u
/** @brief Largest payload any class serves; requests above this are rejected. */
#define MAX_CLASS_SIZE 512u
/** @brief Number of size classes = MAX_CLASS_SIZE / CLASS_SPACING (payloads 16, 32, ... 512). */
#define NUM_CLASSES (MAX_CLASS_SIZE / CLASS_SPACING)
/** @brief Bytes carved off the arena per refill, sliced into same-class blocks (one page). */
#define SLAB_SIZE 4096u
/** @brief "No class fits" sentinel from size_class_idx_for (never a real class index). */
#define INVALID_SIZE_CLASS UINT8_MAX
/** @brief Total arena bytes handed out as slabs by the bump pointer (1 MiB). */
#define SLAB_ARENA_SIZE (1 << 20)

_Static_assert(CLASS_SPACING % MEM_ALIGN == 0, "class spacing must keep slab blocks aligned");

// ------------------------------------------------------------------------------------------------
// Types
// ------------------------------------------------------------------------------------------------

/**
 * @brief In-place header at the base of every block. `next` is the free-list link (XOR-mangled,
 *        valid only while free); `user_size` is the caller's requested size (returned by free);
 *        `class_idx` names the block's size class so free finds the right list; `magic` + `is_free`
 *        catch foreign/corrupt pointers and double-free (which would otherwise cycle the list).
 */
typedef struct block
{
  struct block* next;
  size_t user_size;
  uint32_t magic;
  uint8_t class_idx;
  bool is_free;
} block_t;

/**
 * @brief Per-allocator state (own mmap, not inside the arena): the arena base, the `bump` pointer
 *        that splits carved slabs (left) from un-committed space (right), one raw free-list head
 *        per class, and a running bytes-in-use counter for the internal-frag stat.
 */
typedef struct
{
  uint8_t* arena_base;
  uint8_t* bump;
  block_t* free_lists[NUM_CLASSES];
  size_t bytes_in_use;
  size_t live_allocations;
  size_t bytes_requested;
} slab_impl_t;

/** @brief Per-block header size, rounded up so the payload after it stays MEM_ALIGN-aligned. */
#define BLOCK_HEADER_SIZE MEM_ALIGN_UP(sizeof(block_t), MEM_ALIGN)

// ------------------------------------------------------------------------------------------------
// Pointer safety (safe-linking)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Mangle/demangle a link: XOR the pointer with the page number of the
 *        field that stores it. Self-inverse, so the same call both hides and
 *        reveals.
 * @param field_addr address of the link field being read or written (its page
 *        number >> 12 is the key).
 * @param ptr the raw pointer to hide, or the stored value to reveal.
 */
static inline block_t* protect_ptr(void* field_addr, block_t* ptr)
{
  return (block_t*) (((uintptr_t) field_addr >> 12) ^ (uintptr_t) ptr);
}

/** @brief Reveal b's next link (raw pointer or NULL). */
static block_t* get_next(block_t* b)
{
  return protect_ptr(&b->next, b->next);
}

/** @brief Store @p next into b's next link, mangled with &b->next. */
static void set_next(block_t* b, block_t* next)
{
  b->next = protect_ptr(&b->next, next);
}

// ------------------------------------------------------------------------------------------------
// Size classes & geometry (the class <-> size <-> block math)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Smallest class whose payload can hold a @p size request. A class is defined by PAYLOAD, so
 *        this maps on `size` directly (not size + header): class idx = ceil(size / CLASS_SPACING) - 1.
 * @return a class index in [0, NUM_CLASSES), or INVALID_SIZE_CLASS if size is 0 or exceeds the
 *         largest class (MAX_CLASS_SIZE) -- slab has no large-object path.
 */
static uint8_t size_class_idx_for(size_t size)
{
  if (size == 0 || size > MAX_CLASS_SIZE)
  {
    return INVALID_SIZE_CLASS;
  }

  return (uint8_t) (((size + CLASS_SPACING - 1) / CLASS_SPACING) - 1);
}

/** @brief Usable payload bytes of a class: (idx + 1) * CLASS_SPACING -> 16, 32, ... 512. */
static inline size_t payload_size_for_class(uint8_t class_idx)
{
  return (size_t) (class_idx + 1) * CLASS_SPACING;
}

/** @brief Total bytes a class's block occupies (header + payload) -- what a slab tiles into. */
static size_t block_size_for_class(uint8_t class_idx)
{
  return BLOCK_HEADER_SIZE + payload_size_for_class(class_idx);
}

/** @brief The user pointer for a block: just past its header (MEM_ALIGN-aligned). */
static void* payload_of(block_t* b)
{
  return (uint8_t*) b + BLOCK_HEADER_SIZE;
}

/** @brief One-past-the-end of the arena (derived: arena_base + SLAB_ARENA_SIZE). */
static inline uint8_t* get_arena_end(slab_impl_t* impl)
{
  return impl->arena_base + SLAB_ARENA_SIZE;
}

// ------------------------------------------------------------------------------------------------
// Free-list operations
// ------------------------------------------------------------------------------------------------

/** @brief Push @p block onto the front of its class's list (LIFO), O(1). The list is chosen by
 *         block->class_idx, so class_idx must be set first. The head slot is raw; the link is mangled. */
static void list_push(slab_impl_t* impl, block_t* block)
{
  set_next(block, impl->free_lists[block->class_idx]);
  impl->free_lists[block->class_idx] = block;
}

/** @brief Pop the head of class @p class_idx's list, O(1); NULL if empty. Reveals the new head
 *         through get_next (the stored link is mangled). */
static block_t* list_pop(slab_impl_t* impl, uint8_t class_idx)
{
  block_t* block = impl->free_lists[class_idx];

  if (block)
  {
    impl->free_lists[class_idx] = get_next(block);
  }

  return block;
}

// ------------------------------------------------------------------------------------------------
// Slab allocation (carve a slab into one class's blocks)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Refill an empty class by carving one fresh SLAB from the arena into same-class blocks.
 *
 * Bumps a SLAB_SIZE chunk off the arena and slices it into n = SLAB_SIZE / block_size whole blocks,
 * tagging each with class_idx and pushing it onto the class's list; the SLAB_SIZE % block_size tail
 * is left as slack. This is the only place the arena's bump pointer advances -- the carved/un-carved
 * split moves right by one slab.
 *
 * @return true if a slab was carved (>= 1 block added), false if the arena is exhausted (OOM) -- in
 *         which case the class list is left untouched and the caller returns NULL.
 */
static bool refill_class(slab_impl_t* impl, uint8_t class_idx)
{
  size_t bsz = block_size_for_class(class_idx);
  size_t n = SLAB_SIZE / bsz;
  uint8_t* arena_end = get_arena_end(impl);
  block_t* block;

  if (impl->bump + SLAB_SIZE > arena_end)
  {
    return false;
  }

  for (size_t i = 0; i < n; i++)
  {
    block = (block_t*) (impl->bump + (i * bsz));
    block->class_idx = class_idx;
    list_push(impl, block);
  }

  impl->bump += SLAB_SIZE;
  return true;
}

// ------------------------------------------------------------------------------------------------
// Backend API
// ------------------------------------------------------------------------------------------------

/**
 * @brief Create a slab allocator: two mmaps (impl + arena), bump at the arena base, class lists
 *        empty (slabs are carved lazily on first alloc). @p id is unused (one variant).
 * @return the opaque impl, or NULL if either mmap fails (unmaps the impl if the arena map fails).
 */
static void* slab_create(mem_backend_id_t id)
{
  (void) id;

  slab_impl_t* impl = os_mmap(sizeof(slab_impl_t));

  if (!impl)
  {
    LOG_ERR("Failed to create impl");
    return NULL;
  }

  impl->arena_base = os_mmap(SLAB_ARENA_SIZE);

  if (!impl->arena_base)
  {
    os_unmap(impl, sizeof(slab_impl_t));
    LOG_ERR("Failed to create arena");
    return NULL;
  }

  impl->bump = impl->arena_base;

  return impl;
}

/** @brief Destroy the allocator: unmap the arena, then the impl. NULL is a no-op. */
static void slab_destroy(void* impl)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;

  if (!slab_impl)
  {
    LOG_ERR("Given impl is NULL");
    return;
  }

  os_unmap(slab_impl->arena_base, SLAB_ARENA_SIZE);
  os_unmap(slab_impl, sizeof(slab_impl_t));
}

/**
 * @brief Allocate at least @p size bytes: pick the size class, refill it from a fresh slab if its
 *        list is empty, pop a block, and return its payload. O(1) (amortised over a slab's blocks).
 * @return a MEM_ALIGN-aligned payload pointer, or NULL if too big (> MAX_CLASS_SIZE) or OOM.
 */
static void* slab_alloc(void* impl, size_t size)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;
  block_t* block;
  uint8_t class_idx;

  if (!slab_impl)
  {
    LOG_ERR("Given impl is NULL");
    return NULL;
  }

  class_idx = size_class_idx_for(size);

  if (class_idx == INVALID_SIZE_CLASS)
  {
    return NULL;
  }

  if (!slab_impl->free_lists[class_idx])
  {
    if (!refill_class(slab_impl, class_idx))
    {
      return NULL;
    }
  }

  block = list_pop(slab_impl, class_idx);
  block->user_size = size;
  block->magic = BLOCK_MAGIC(block);
  block->is_free = false;

  slab_impl->bytes_in_use += block_size_for_class(class_idx);
  slab_impl->live_allocations++;
  slab_impl->bytes_requested += size;

  return payload_of(block);
}

/**
 * @brief Free @p ptr: recover its block, validate, push it back onto its class list. No coalescing
 *        (slab never merges) -- the block just rejoins its class, ready for the next alloc of that size.
 *
 * Validates in order: magic first (foreign/corrupt pointer), then is_free (double-free -- which would
 * otherwise push the block twice and cycle the list). Captures user_size for the return, marks free,
 * pushes, and decrements bytes_in_use.
 *
 * @return the freed user_size, or 0 for NULL / foreign / double-free.
 */
static size_t slab_free(void* impl, void* ptr)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;
  block_t* block;
  size_t freed;

  if (!slab_impl)
  {
    LOG_ERR("Given impl is NULL");
    return 0;
  }

  if (!ptr)
  {
    return 0;
  }

  block = (block_t*) ((uint8_t*) ptr - BLOCK_HEADER_SIZE);

  if (block->magic != BLOCK_MAGIC(block))
  {
    LOG_ERR("bad magic");
    return 0;
  }

  if (block->is_free)
  {
    return 0;
  }

  freed = block->user_size;
  block->is_free = true;
  list_push(slab_impl, block);

  slab_impl->bytes_in_use -= block_size_for_class(block->class_idx);
  slab_impl->live_allocations--;
  slab_impl->bytes_requested -= freed;

  return freed;
}

/**
 * @brief Fill a stats snapshot. Free space has TWO forms, both counted: the class-committed free
 *        blocks (walk all 32 class lists) AND the un-carved arena tail (arena_end - bump), which is
 *        still flexible (can become any class). Counting only the first would make slab look ~0.99
 *        fragmented from the start. free_blocks counts only the scattered class blocks; total_free
 *        and largest_free include the un-carved tail. bytes_in_use comes from the running counter.
 */
static void slab_get_stats(void* impl, backend_stats_t* out_stats)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;
  block_t* block;
  size_t payload, uncarved;
  uint8_t class_idx;

  if (!slab_impl)
  {
    LOG_ERR("Given impl is NULL");
    return;
  }

  if (!out_stats)
  {
    LOG_ERR("out_stats is NULL");
    return;
  }

  *out_stats = (backend_stats_t){0};
  out_stats->bytes_mapped = SLAB_ARENA_SIZE + sizeof(slab_impl_t);
  out_stats->bytes_in_use = slab_impl->bytes_in_use;
  out_stats->live_allocations = slab_impl->live_allocations;
  out_stats->bytes_requested = slab_impl->bytes_requested;

  for (class_idx = 0; class_idx < NUM_CLASSES; class_idx++)
  {
    for (block = slab_impl->free_lists[class_idx]; block != NULL; block = get_next(block))
    {
      payload = payload_size_for_class(class_idx);
      out_stats->free_blocks++;
      out_stats->total_free += payload;

      if (payload > out_stats->largest_free)
      {
        out_stats->largest_free = payload;
      }
    }
  }

  uncarved = (size_t) (get_arena_end(slab_impl) - slab_impl->bump);
  out_stats->total_free += uncarved;
  if (uncarved > out_stats->largest_free)
  {
    out_stats->largest_free = uncarved;
  }
}

/** @brief O(1) total bytes held from the OS: the arena plus the impl. */
static size_t slab_bytes_mapped(const void* impl)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;

  if (!slab_impl)
  {
    LOG_ERR("Given impl is NULL");
    return 0;
  }

  return SLAB_ARENA_SIZE + sizeof(slab_impl_t);
}

/** @brief Return this backend's vtable (static, immutable); the one exported symbol. */
const mem_backend_api_t* backend_get_slab_api(void)
{
  static const mem_backend_api_t api = {
      .create = &slab_create,
      .destroy = &slab_destroy,
      .alloc = &slab_alloc,
      .free = &slab_free,
      .get_stats = &slab_get_stats,
      .get_bytes_mapped = &slab_bytes_mapped,
  };

  return &api;
}
