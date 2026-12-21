/**
 * File: slab_backend.c
 * Author: Rafal Parysz
 * Date: Wed 21 Oct 2026
 *
 * @brief Segregated-size-class (slab) allocator backend -- the Linux-SLUB small-object strategy,
 *        with per-slab free lists and reclamation of drained slabs back to the kernel.
 *
 * Requests are bucketed into fixed SIZE CLASSES spaced 16 B apart (16, 32, ..., 512). alloc rounds
 * the request up to a class and pops a block -- O(1), no search, no splitting; free pushes it back --
 * O(1), no coalescing. The twist vs. a plain list-per-class: free blocks are grouped BY SLAB, so a
 * fully drained slab can be handed back to the OS.
 *
 * SLABS, DESCRIPTORS, PARTIAL LIST (the SLUB structure)
 *   A SLAB is one 4 KiB chunk carved into N = SLAB_SIZE / block_size whole blocks of ONE class, each
 *   slab owning its OWN free list (slab_desc.free_head -- SLUB's page->freelist). Slab metadata lives
 *   OUT-OF-BAND in a descriptor array (descs[]) parallel to the arena: slab k's 4 KiB <-> descs[k],
 *   mapped both ways by pure address arithmetic (desc_for / slab_base) -- the userspace twin of SLUB's
 *   virt_to_page. Per class, a doubly-linked PARTIAL list threads the slabs with >= 1 free block.
 *   A slab's home is its occupancy:
 *     carved / has room    -> on partial[class]   (allocate from the head)
 *     full (active==total) -> off every list       (refound on free via desc_for)
 *     drained (active==0)  -> reclaimed            (see RECLAMATION)
 *
 * RECLAMATION
 *   When free() drops a slab's last live block (active hits 0), the slab is madvise(MADV_DONTNEED)'d:
 *   its physical frames go back to the kernel (RSS falls) while its 4 KiB virtual range stays mapped.
 *   Its descriptor goes onto free_slabs, a single recycle pool. refill reuses a pooled slab before
 *   growing the bump, and a recycled slab may serve a DIFFERENT class than before -- so reclamation
 *   also fixes class stranding (memory stuck in a class with no demand).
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
 * slabs; everything right is un-committed, free to become any class on demand. A refill takes a
 * slab from free_slabs (recycled) if any, else bumps a fresh one. OOM = free_slabs empty AND the
 * bump would pass arena_end.
 *
 * SIZE CLASSES (CLASS_SPACING=16, MAX payload=512 -> NUM_CLASSES=32).
 * A class is named by the PAYLOAD it serves; the carved block is header + payload:
 *
 *   class idx:  0     1     2    ...        31
 *   payload:   16 B  32 B  48 B  ...       512 B
 *
 * One SLAB = one 4 KiB chunk sliced into N = SLAB_SIZE / block_size whole blocks of a single class,
 * all pushed onto THAT slab's own free list. The leftover bytes that can't hold another whole block
 * (SLAB_SIZE % block_size) sit at the slab's tail, unused -- wasted slack. The two lists nest:
 *
 *   partial[ci] -> [slab desc] -> [slab desc] -> NULL     (outer: slabs with room, doubly-linked)
 *                      |
 *                      v  desc->free_head
 *                   [blk] -> [blk] -> ... -> NULL          (inner: that slab's own free blocks, LIFO)
 *
 * One block. The 16 B header holds only what free() needs; the free-list `next` link lives
 * in the FIRST WORD OF THE PAYLOAD (a free block has no user data there), so an allocated
 * block pays only the header -- the glibc fd-in-chunk trick (header 32 B -> 16 B):
 *
 *   allocated:  +----------------+---------------------------------+
 *               | block_t hdr 16 |   payload (user bytes)          |
 *               +----------------+---------------------------------+
 *               ^ block          ^ payload_of(b): returned to caller (MEM_ALIGN-aligned)
 *
 *   free:       +----------------+-----------+---------------------+
 *               | block_t hdr 16 | next link | (unused)            |
 *               +----------------+-----------+---------------------+
 *                                ^ next_slot(b) = payload start; holds the mangled link
 *
 * TRADE-OFFS (vs the coalescing backends):
 *   + O(1) alloc/free, no search, low INTERNAL fragmentation (16 B spacing rounds tightly --
 *     much less waste than buddy's power-of-two rounding), and drained slabs return their RAM.
 *   - No large-object path: the biggest block is one class (512 B).
 *   - A partially-used slab still pins its whole 4 KiB; only FULLY drained slabs reclaim.
 *
 * Inner (per-slab) lists are singly-linked (front push/pop); the per-class partial list is
 * doubly-linked for O(1) removal of a slab that fills up or drains. The inner `next` link is
 * XOR-mangled (safe-linking) and stored in the free block's payload via next_slot(), so it costs
 * no header bytes. `magic` + `is_free` catch foreign/corrupt pointers and double-free.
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
/** @brief Arena size for the SLAB_HUGE variant: 4 MiB, a multiple of HUGE_PAGE_SIZE so a 2 MiB transparent
 *         huge-page (THP) arena can fully collapse. A 1 MiB arena is below the huge-page size and can never
 *         go huge, so the huge variant uses a larger arena; descs[] is sized for this (the larger) case. */
#define SLAB_HUGE_ARENA_SIZE (4u * 1024 * 1024)

_Static_assert(CLASS_SPACING % MEM_ALIGN == 0, "class spacing must keep slab blocks aligned");
_Static_assert(SLAB_HUGE_ARENA_SIZE % HUGE_PAGE_SIZE == 0, "huge arena must be a multiple of the huge page size");

// ------------------------------------------------------------------------------------------------
// Types
// ------------------------------------------------------------------------------------------------

/**
 * @brief Persistent in-place header (16 B) -- only what free() needs: `user_size` (caller's requested
 *        size, returned by free), `class_idx` (the size class this block belongs to), and `magic` + `is_free`
 *        (foreign/corrupt and double-free guards). The free-list link is NOT here -- a free block keeps
 *        it in the first word of its payload (see next_slot), so an allocated block carries only this
 *        header. The link is valid only while the block is free.
 */
typedef struct block
{
  size_t user_size;
  uint32_t magic;
  uint8_t class_idx;
  bool is_free;
} block_t;

/**
 * @brief Out-of-band slab descriptor: metadata for one 4 KiB slab, living in descs[] parallel to the
 *        arena (never inside the slab, so madvise on the slab's pages never touches it). Found from a
 *        block by address arithmetic (desc_for) and inverts back to the slab's address (slab_base).
 *        Holds the slab's own free list plus its links in the class partial list / free_slabs pool.
 */
typedef struct slab_desc
{
  block_t* free_head;     ///< this slab's OWN free list (raw head; links live in block payloads)
  struct slab_desc* prev; ///< class partial-list links (doubly-linked -> O(1) removal)
  struct slab_desc* next;
  uint16_t active;   ///< allocated blocks in this slab
  uint16_t total;    ///< blocks this slab was carved into
  uint8_t class_idx; ///< class it serves (INVALID_SIZE_CLASS when unused/reclaimed)
} slab_desc_t;

/**
 * @brief Per-allocator state (own mmap, not inside the arena): the arena base, the `bump` pointer
 *        that splits carved slabs (left) from un-committed space (right), the per-class partial-slab
 *        lists, the free_slabs recycle pool, the descriptor array (parallel to the arena's slabs),
 *        and running self-accounting counters.
 */
typedef struct
{
  uint8_t* arena_base;
  uint8_t* bump;
  size_t arena_size; ///< this instance's arena bytes: SLAB_ARENA_SIZE, or SLAB_HUGE_ARENA_SIZE for the huge variant
  slab_desc_t* partial[NUM_CLASSES];
  slab_desc_t* free_slabs;
  slab_desc_t descs[SLAB_HUGE_ARENA_SIZE / SLAB_SIZE]; ///< sized for the largest arena (huge); the normal variant uses a prefix
  size_t bytes_in_use;
  size_t live_allocations;
  size_t bytes_requested;
} slab_impl_t;

/** @brief Persistent header size (sizeof(block_t) rounded to MEM_ALIGN = 16). The free-list link is NOT
 *         counted here -- it overlaps the payload of a free block (see next_slot). */
#define BLOCK_HEADER_SIZE MEM_ALIGN_UP(sizeof(block_t), MEM_ALIGN)

_Static_assert(CLASS_SPACING >= sizeof(block_t*), "free-link list must fit in the smallest class payload");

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

/** @brief Where a FREE block keeps its list link: the first word of its payload
 * (free -> unused by user). */
static inline block_t** next_slot(block_t* b)
{
  return (block_t**) ((uint8_t*) b + BLOCK_HEADER_SIZE);
}

/** @brief Reveal b's next link, read from the payload slot (raw pointer or NULL). */
static block_t* get_next(block_t* b)
{
  block_t** next = next_slot(b);
  return protect_ptr(next, *next);
}

/** @brief Store @p next into b's payload link slot, mangled with the slot's address. */
static void set_next(block_t* b, block_t* next)
{
  block_t** nextslot = next_slot(b);
  *nextslot = protect_ptr(nextslot, next);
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

/** @brief The user pointer: just past the 16 B header (MEM_ALIGN-aligned). For a FREE block the first
 *         word here holds the list link (next_slot); for an allocated block it's all the user's. */
static void* payload_of(block_t* b)
{
  return (uint8_t*) b + BLOCK_HEADER_SIZE;
}

/** @brief One-past-the-end of the arena (derived: arena_base + arena_size). */
static inline uint8_t* get_arena_end(slab_impl_t* impl)
{
  return impl->arena_base + impl->arena_size;
}

// ------------------------------------------------------------------------------------------------
// Slab <-> descriptor mapping (address arithmetic, both directions)
// ------------------------------------------------------------------------------------------------

/** @brief Slab index a block lives in: its byte offset from arena_base / SLAB_SIZE (floors to the slab). */
static inline size_t slab_no(slab_impl_t* impl, const void* block)
{
  return ((const uint8_t*) block - impl->arena_base) / SLAB_SIZE;
}

/** @brief The descriptor for the slab a block lives in (descs[slab_no]) -- our virt_to_page. */
static inline slab_desc_t* desc_for(slab_impl_t* impl, const void* block)
{
  return &impl->descs[slab_no(impl, block)];
}

/** @brief Inverse of desc_for: the slab's base address from its descriptor's index (desc - descs). */
static inline uint8_t* slab_base(slab_impl_t* impl, slab_desc_t* desc)
{
  return impl->arena_base + (size_t) (desc - impl->descs) * SLAB_SIZE;
}

// ------------------------------------------------------------------------------------------------
// Per-slab free list (the inner list -- one slab's own free blocks)
// ------------------------------------------------------------------------------------------------

/** @brief Push a block onto a slab's OWN free list (inner list, LIFO). Does not touch `active`. */
static void slab_push(slab_desc_t* s, block_t* b)
{
  set_next(b, s->free_head);
  s->free_head = b;
}

/** @brief Pop the head of a slab's own free list, or NULL if empty. Does not touch `active`. */
static block_t* slab_pop(slab_desc_t* desc)
{
  block_t* b = desc->free_head;

  if (b)
  {
    desc->free_head = get_next(b);
  }

  return b;
}

// ------------------------------------------------------------------------------------------------
// Class partial list (the outer list -- slabs of a class that have free blocks)
// ------------------------------------------------------------------------------------------------

/** @brief Insert a slab at the head of its class's partial list (sets all three DLL links). */
static void partial_push(slab_impl_t* impl, slab_desc_t* desc)
{
  slab_desc_t* old_head = impl->partial[desc->class_idx];

  desc->prev = NULL;
  desc->next = old_head;

  if (old_head)
  {
    old_head->prev = desc;
  }

  impl->partial[desc->class_idx] = desc;
}

/** @brief Unlink a slab from its class's partial list; advances the head if it was first. O(1). */
static void partial_remove(slab_impl_t* impl, slab_desc_t* desc)
{
  slab_desc_t* prev = desc->prev;
  slab_desc_t* next = desc->next;

  if (prev)
  {
    prev->next = next;
  }
  else
  {
    impl->partial[desc->class_idx] = next;
  }

  if (next)
  {
    next->prev = prev;
  }

  desc->prev = desc->next = NULL;
}

// ------------------------------------------------------------------------------------------------
// Reclaim pool (drained slabs returned to the OS, recycled across classes)
// ------------------------------------------------------------------------------------------------

/** @brief Push a reclaimed slab onto the recycle pool (singly-linked via ->next). */
static void free_slabs_push(slab_impl_t* impl, slab_desc_t* desc)
{
  desc->next = impl->free_slabs;
  impl->free_slabs = desc;
}

/** @brief Pop a slab from the recycle pool for reuse (by any class), or NULL if empty. */
static slab_desc_t* free_slabs_pop(slab_impl_t* impl)
{
  slab_desc_t* desc = impl->free_slabs;

  if (desc)
  {
    impl->free_slabs = desc->next;
  }

  return desc;
}

/**
 * @brief Return a fully-drained slab to the OS: madvise(MADV_DONTNEED) drops its frames (RSS falls)
 *        while the virtual range stays mapped, then abandon its free list, mark it unused, and park
 *        the descriptor on free_slabs for reuse. The caller removes it from the partial list first.
 *        Nothing may read the slab's pages after the discard (they are zeroed on next touch).
 */
static void reclaim(slab_impl_t* impl, slab_desc_t* desc)
{
  os_discard(slab_base(impl, desc), SLAB_SIZE);
  desc->free_head = NULL;
  desc->class_idx = INVALID_SIZE_CLASS;
  free_slabs_push(impl, desc);
}

// ------------------------------------------------------------------------------------------------
// Slab allocation (carve a slab into one class's blocks)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Provide a fresh slab for @p class_idx: recycle one from free_slabs if any, else bump a new
 *        SLAB_SIZE off the arena. Carve it into n = SLAB_SIZE / block_size whole blocks on the slab's
 *        OWN free list, initialise its descriptor, and push it onto partial[class_idx]. The leftover
 *        tail (SLAB_SIZE % block_size) is slack. The bump advances only on the grow path.
 *
 * @return the ready-to-use slab descriptor (all blocks free, now on partial), or NULL on OOM
 *         (free_slabs empty and the bump would pass arena_end).
 */
static slab_desc_t* refill_class(slab_impl_t* impl, uint8_t class_idx)
{
  slab_desc_t* desc = free_slabs_pop(impl);
  size_t bsz = block_size_for_class(class_idx);
  size_t i, n = SLAB_SIZE / bsz;
  uint8_t* arena_end = get_arena_end(impl);
  block_t* block;
  uint8_t* base;

  if (desc)
  {
    base = slab_base(impl, desc);
  }
  else
  {
    if (impl->bump + SLAB_SIZE > arena_end)
    {
      return NULL;
    }

    base = impl->bump;
    impl->bump += SLAB_SIZE;
    desc = desc_for(impl, base);
  }

  desc->free_head = NULL;
  desc->active = 0;
  desc->total = (uint16_t) n;
  desc->class_idx = class_idx;

  for (i = 0; i < n; i++)
  {
    block = (block_t*) (base + (i * bsz));
    block->class_idx = class_idx;
    slab_push(desc, block);
  }

  partial_push(impl, desc);
  return desc;
}

// ------------------------------------------------------------------------------------------------
// Backend API
// ------------------------------------------------------------------------------------------------

/**
 * @brief Create a slab allocator: two mmaps (impl + arena), bump at the arena base, partial lists and
 *        free_slabs empty (slabs are carved lazily on first alloc). @p id selects the arena backing:
 *        MEM_BACKEND_ID_SLAB_HUGE maps a larger arena with 2 MiB TRANSPARENT huge pages (os_mmap_huge);
 *        MEM_BACKEND_ID_SLAB_HUGETLB uses EXPLICIT hugetlb pages (os_mmap_hugetlb, needs vm.nr_hugepages
 *        reserved -- NULL if the pool can't satisfy the arena); MEM_BACKEND_ID_SLAB uses ordinary 4 KiB
 *        pages. Everything downstream is identical.
 * @return the opaque impl, or NULL if either mmap fails (unmaps the impl if the arena map fails).
 */
static void* slab_create(mem_backend_id_t id)
{
  const bool hugetlb = (id == MEM_BACKEND_ID_SLAB_HUGETLB);
  const bool huge = (id == MEM_BACKEND_ID_SLAB_HUGE) || hugetlb;
  const size_t arena_size = huge ? SLAB_HUGE_ARENA_SIZE : SLAB_ARENA_SIZE;

  slab_impl_t* impl = os_mmap(sizeof(slab_impl_t));

  if (!impl)
  {
    LOG_ERR("Failed to create impl");
    return NULL;
  }

  impl->arena_base = hugetlb  ? os_mmap_hugetlb(arena_size)
                     : huge   ? os_mmap_huge(arena_size)
                              : os_mmap(arena_size);

  if (!impl->arena_base)
  {
    os_unmap(impl, sizeof(slab_impl_t));
    LOG_ERR("Failed to create arena");
    return NULL;
  }

  impl->arena_size = arena_size;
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

  os_unmap(slab_impl->arena_base, slab_impl->arena_size);
  os_unmap(slab_impl, sizeof(slab_impl_t));
}

/**
 * @brief Allocate at least @p size bytes: pick the size class, take the head slab of its partial list
 *        (or refill if empty), pop a block, bump the slab's `active`, and drop the slab from partial if
 *        that block filled it. O(1) (amortised over a slab's blocks).
 * @return a MEM_ALIGN-aligned payload pointer, or NULL if too big (> MAX_CLASS_SIZE) or OOM.
 */
static void* slab_alloc(void* impl, size_t size)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;
  slab_desc_t* desc;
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

  desc = slab_impl->partial[class_idx];

  if (!desc)
  {
    desc = refill_class(slab_impl, class_idx);

    if (!desc)
    {
      return NULL;
    }
  }

  block = slab_pop(desc);
  desc->active++;

  if (desc->free_head == NULL)
  {
    partial_remove(impl, desc);
  }

  block->user_size = size;
  block->magic = BLOCK_MAGIC(block);
  block->is_free = false;

  slab_impl->bytes_in_use += block_size_for_class(class_idx);
  slab_impl->live_allocations++;
  slab_impl->bytes_requested += size;

  return payload_of(block);
}

/**
 * @brief Free @p ptr: recover its block, validate, and push it back onto its OWN slab's free list
 *        (found via desc_for -- the address trick). No coalescing. Then run the occupancy transitions:
 *        a slab that was full rejoins partial; a slab that just drained (active==0) leaves partial and
 *        is reclaimed (madvise'd back to the OS).
 *
 * Validates in order: magic first (foreign/corrupt pointer), then is_free (double-free -- which would
 * otherwise push the block twice and cycle the list). Counters are updated BEFORE reclaim, while the
 * block's memory is still valid (reclaim madvise's the page -- nothing may read the block after).
 */
static void slab_free(void* impl, void* ptr)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;
  slab_desc_t* desc;
  block_t* block;
  size_t freed;
  bool was_full;

  if (!slab_impl)
  {
    LOG_ERR("Given impl is NULL");
    return;
  }

  if (!ptr)
  {
    return;
  }

  block = (block_t*) ((uint8_t*) ptr - BLOCK_HEADER_SIZE);

  if (block->magic != BLOCK_MAGIC(block))
  {
    LOG_ERR("bad magic");
    return;
  }

  if (block->is_free)
  {
    return;
  }

  desc = desc_for(slab_impl, block);
  was_full = desc->free_head == NULL;

  freed = block->user_size;
  block->is_free = true;
  slab_push(desc, block);
  desc->active--;

  slab_impl->bytes_in_use -= block_size_for_class(block->class_idx);
  slab_impl->live_allocations--;
  slab_impl->bytes_requested -= freed;

  if (was_full)
  {
    partial_push(slab_impl, desc);
  }

  if (desc->active == 0)
  {
    partial_remove(slab_impl, desc);
    reclaim(slab_impl, desc);
  }
}

/**
 * @brief Fill a stats snapshot. Free space has THREE forms, all counted into total_free: the free
 *        blocks on each class's partial slabs (class -> partial slab -> that slab's free_head), the
 *        reclaimed slabs parked on free_slabs (a whole SLAB_SIZE each), and the un-carved arena tail
 *        (arena_end - bump). free_blocks counts only the scattered carved blocks; largest_free is the
 *        max over all three (usually the un-carved tail). bytes_in_use etc. come from the counters.
 */
static void slab_get_stats(void* impl, backend_stats_t* out_stats)
{
  slab_impl_t* slab_impl = (slab_impl_t*) impl;
  slab_desc_t* desc;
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
  out_stats->ext_frag_applicable = false; /* size-class: largest_free is not a meaningful metric */
  out_stats->bytes_mapped = slab_impl->arena_size + sizeof(slab_impl_t);
  out_stats->bytes_in_use = slab_impl->bytes_in_use;
  out_stats->live_allocations = slab_impl->live_allocations;
  out_stats->bytes_requested = slab_impl->bytes_requested;

  for (class_idx = 0; class_idx < NUM_CLASSES; class_idx++)
  {
    payload = payload_size_for_class(class_idx);
    for (desc = slab_impl->partial[class_idx]; desc; desc = desc->next)
    {
      for (block = desc->free_head; block != NULL; block = get_next(block))
      {
        out_stats->free_blocks++;
        out_stats->total_free += payload;

        if (payload > out_stats->largest_free)
        {
          out_stats->largest_free = payload;
        }
      }
    }
  }

  for (desc = slab_impl->free_slabs; desc; desc = desc->next)
  {
    out_stats->total_free += SLAB_SIZE;

    if (SLAB_SIZE > out_stats->largest_free)
    {
      out_stats->largest_free = SLAB_SIZE;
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

  return slab_impl->arena_size + sizeof(slab_impl_t);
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
