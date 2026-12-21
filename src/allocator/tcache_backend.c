/**
 * File: tcache_backend.c
 * Author: Rafal Parysz
 * Date: Wed 04 Nov 2026
 *
 * @brief Thread-caching allocator backend -- a per-thread cache in front of a
 *        mutex-protected central pool, modelled on glibc's tcache / tcmalloc.
 *
 * Built on the same size-class machinery as slab_backend.c (fixed 16 B-spaced
 * classes, O(1) pop/push, lazy slab carve, no splitting/coalescing), but with a
 * two-tier structure that keeps the common path OFF the lock:
 *
 *   TIER 1  per-thread cache (thread_cache_t, no lock)   <- alloc/free hit here
 *   TIER 2  central pool (SLUB slabs, one mutex)         <- touched only on a miss
 *   TIER 3  arena (bump pointer, carved into slabs)      <- touched only on refill
 *
 *   thread A - cache -+                        +- cache - thread B
 *                     |   (miss: lock once)    |
 *                     +-->   central pool    <-+          (shared, mutex-guarded)
 *                                 |
 *                                 v  (empty: carve a slab)
 *                          arena  [slab][slab][ un-carved ]
 *                                 ^base       ^bump       ^end
 *
 * BATCHING amortises the lock. The two thresholds are deliberately far apart: a refill
 * fills an empty cache to BATCH_SIZE (32) under ONE lock. A flush fires only once the
 * cache grows past CACHE_CAP (2*BATCH = 64) and sheds ONE batch, back down to 32 -- it
 * never empties the cache. So after either event the cache sits near the middle (32),
 * with a full batch of slack on each side: ~32 allocs before the next refill, ~32 frees
 * before the next flush. One lock buys ~32 lock-free ops -- that is why the tier exists.
 * If instead both events triggered at a single count, a workload doing alloc/free right
 * on that boundary would cross it every operation and lock twice per iteration (thrash);
 * the gap between the thresholds is what prevents that.
 *
 * CENTRAL POOL = SLUB. Tier 2 is the slab_backend.c design verbatim: out-of-band slab descriptors,
 * a per-slab free list, a per-class partial list (slabs that still have a free block), and a
 * class-agnostic free_slabs recycle pool. central_pop/central_push ARE the slab alloc/free cores and
 * track each slab's `active` -- how many of its blocks are currently checked out to some thread cache.
 * A block crosses the cache<->central boundary ONLY through the two batch movers, so all `active`
 * accounting lives in those two cores and the movers stay trivial.
 *
 * RECLAMATION. When a flush returns a slab's last checked-out block (active hits 0), the slab's pages
 * are handed back to the OS with madvise(MADV_DONTNEED) and its descriptor is parked on free_slabs for
 * any class to recarve -- so the arena's RSS can fall, not just its free-block count. The pin: a block
 * parked in a LIVE thread cache keeps its slab's active > 0, so reclaim is driven by flushes and by
 * thread exit (the destructor flushes the whole cache home), not by free() alone.
 *
 * PER-THREAD CACHE OWNERSHIP. Each cache belongs to a (thread x allocator) pair, reached
 * through thread-specific data:
 *
 *   impl->tsd_key  --- pthread_getspecific() --->  this thread's thread_cache_t
 *
 * Caches are NOT mmap'd per thread: impl holds a fixed inline pool (cache_slots[MAX_CACHES])
 * threaded onto a free list (cache_free_head, linked via reg_next while free). get_cache pops
 * a slot on a thread's first touch; teardown returns it. This saves a 4 KiB page + a syscall
 * per thread for a ~550 B struct, and keeps the allocator off the allocator it may one day
 * replace (no malloc/calloc; LD_PRELOAD would recurse). Pool exhaustion (> MAX_CACHES live
 * caches) is treated as OOM.
 *
 * The TSD key carries a DESTRUCTOR fired on thread exit (cache_destructor): it flushes the
 * dying thread's blocks back to central, unlinks the cache from the registry, and returns the
 * slot to the pool -- else a thread that exits would leak its cached blocks (portable
 * tcache_thread_shutdown). Because this allocator is INSTANTIABLE, the reverse can also happen:
 * the allocator is destroyed while worker threads are still alive. So impl keeps a REGISTRY of
 * every live cache; get_stats walks it, and destroy() deletes the key FIRST (so no late thread-
 * exit destructor touches an impl being torn down). The slots need no freeing -- they live in
 * impl and die when it is unmapped. Two teardown paths, either lifetime may end first:
 *
 *   thread exits first  -> cache_destructor: flush -> unregister -> return slot to pool
 *   allocator destroyed -> destroy(): key_delete (stops late destructors) -> unmap impl (+ slots)
 *
 * reg_next does double duty: registry link while the cache is LIVE, pool free-list link while
 * FREE (a cache is in exactly one of the two).
 *
 * Memory layout, size classes, the in-block header AND the central-pool slab design (descriptors,
 * partial list, reclamation) are identical to slab_backend.c; see there for the size-class and
 * slab-carve diagrams.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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
#define TCACHE_ARENA_SIZE (1 << 20)
/** @brief Max concurrent live caches (threads x this allocator). Pool is fixed; exhaustion -> OOM. */
#define MAX_CACHES 64u

/** @brief Blocks moved between a thread cache and central in one locked batch (amortises the mutex). */
#define BATCH_SIZE 32u
/** @brief Flush trigger: when a thread cache grows past this (2*BATCH), free() sheds one batch. The gap
 *         above BATCH_SIZE is what keeps steady alloc/free churn off the lock (see file header). */
#define CACHE_CAP (2u * BATCH_SIZE)

_Static_assert(CLASS_SPACING % MEM_ALIGN == 0, "class spacing must keep slab blocks aligned");

// ------------------------------------------------------------------------------------------------
// Types
// ------------------------------------------------------------------------------------------------

/**
 * @brief Persistent in-place header (16 B, identical to slab's) -- only what free() needs. The free-list
 *        link is NOT here; a free block keeps it in the first word of its payload (see next_slot), so an
 *        allocated block carries only this header. The link is valid only while the block is free (parked
 *        on a thread cache or the central list).
 */
typedef struct block
{
  size_t user_size;  ///< exact bytes the caller requested (free returns it)
  uint32_t magic;    ///< address-derived guard, checked first in free
  uint8_t class_idx; ///< size class this block was carved for
  bool is_free;      ///< double-free guard: is it already on a list?
} block_t;

/** @brief Forward declaration: thread_cache_t and tcache_impl reference each other (see file header). */
typedef struct tcache_impl tcache_impl_t;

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
 * @brief One thread's private caches FOR ONE allocator (a thread x allocator pair). Reached via
 *        pthread_getspecific(impl->tsd_key); freed by the key destructor (thread exits first) or
 *        by destroy() walking the registry (allocator dies first).
 */
typedef struct thread_cache
{
  block_t* list[NUM_CLASSES];    ///< per-class LIFO free lists (lock-free; this thread only)
  tcache_impl_t* owner;          ///< back-pointer so the destructor can reach the central pool
  struct thread_cache* reg_next; ///< intrusive link, guarded by owner->lock: registry while LIVE, pool free-list while FREE
  size_t count[NUM_CLASSES];     ///< per-class depth; drives the CACHE_CAP flush decision
  int64_t live_allocations;
  int64_t bytes_requested;
  int64_t bytes_in_use;
} thread_cache_t;

/**
 * @brief Per-allocator state (own mmap, not inside the arena): the arena + bump pointer, the shared
 *        central pool and its lock, the TSD key that finds each thread's cache, and the registry of
 *        every live cache for teardown.
 */
struct tcache_impl
{
  uint8_t* arena_base; ///< start of the slab arena (own mmap)
  uint8_t* bump;       ///< next un-carved byte; [base, bump) is carved
  slab_desc_t* partial[NUM_CLASSES];               ///< per-class list of slabs with >=1 free block
  slab_desc_t* free_slabs;                         ///< drained slabs (madvise'd), any class may recarve
  slab_desc_t descs[TCACHE_ARENA_SIZE / SLAB_SIZE]; ///< out-of-band descriptor per slab, indexed by slab_no
  thread_cache_t* registry;               ///< LIFO list of every live cache (guarded by lock)
  thread_cache_t* cache_free_head;        ///< pool free list (slots linked via reg_next while free)
  thread_cache_t cache_slots[MAX_CACHES]; ///< inline storage for all caches (no per-thread mmap)
  pthread_mutex_t lock;                   ///< guards the central lists, bump, and the registry
  pthread_key_t tsd_key;                  ///< per-thread cache pointer + thread-exit destructor
  int64_t retired_live_allocations;
  int64_t retired_bytes_requested;
  int64_t retired_bytes_in_use;
};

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
// Slab <-> descriptor mapping (address arithmetic, both directions)
// ------------------------------------------------------------------------------------------------

/** @brief Slab index a block lives in: its byte offset from arena_base / SLAB_SIZE (floors to the slab). */
static inline size_t slab_no(tcache_impl_t* impl, const void* block)
{
  return ((const uint8_t*) block - impl->arena_base) / SLAB_SIZE;
}

/** @brief The descriptor for the slab a block lives in (descs[slab_no]) -- our virt_to_page. */
static inline slab_desc_t* desc_for(tcache_impl_t* impl, const void* block)
{
  return &impl->descs[slab_no(impl, block)];
}

/** @brief Inverse of desc_for: the slab's base address from its descriptor's index (desc - descs). */
static inline uint8_t* slab_base(tcache_impl_t* impl, slab_desc_t* desc)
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
static void partial_push(tcache_impl_t* impl, slab_desc_t* desc)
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
static void partial_remove(tcache_impl_t* impl, slab_desc_t* desc)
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
static void free_slabs_push(tcache_impl_t* impl, slab_desc_t* desc)
{
  desc->next = impl->free_slabs;
  impl->free_slabs = desc;
}

/** @brief Pop a slab from the recycle pool for reuse (by any class), or NULL if empty. */
static slab_desc_t* free_slabs_pop(tcache_impl_t* impl)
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
static void reclaim(tcache_impl_t* impl, slab_desc_t* desc)
{
  os_discard(slab_base(impl, desc), SLAB_SIZE);
  desc->free_head = NULL;
  desc->class_idx = INVALID_SIZE_CLASS;
  free_slabs_push(impl, desc);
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

/** @brief One-past-the-end of the arena (derived: arena_base + tcache_ARENA_SIZE). */
static inline uint8_t* get_arena_end(tcache_impl_t* impl)
{
  return impl->arena_base + TCACHE_ARENA_SIZE;
}

// ------------------------------------------------------------------------------------------------
// Thread cache (per-thread, lock-free)
// ------------------------------------------------------------------------------------------------

/** @brief Push @p b onto this thread's cache for its class and bump the count. LIFO, O(1), no lock. */
static void cache_push(thread_cache_t* c, uint8_t class_idx, block_t* b)
{
  set_next(b, c->list[class_idx]);
  c->list[class_idx] = b;
  c->count[class_idx]++;
}

/** @brief Pop one block off this thread's cache for @p class_idx (dropping the count), or NULL if empty. No lock. */
static block_t* cache_pop(thread_cache_t* c, uint8_t class_idx)
{
  block_t* b = c->list[class_idx];

  if (!b)
  {
    return NULL;
  }

  c->list[class_idx] = get_next(b);
  c->count[class_idx]--;
  return b;
}

// ------------------------------------------------------------------------------------------------
// Slab carve (arena or recycled slab -> blocks on a per-slab free list)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Claim one SLAB_SIZE slab for @p class_idx -- recycled from free_slabs if any, else carved off the
 *        bump pointer -- slice it into whole blocks onto the slab's own free list, and push the slab onto the
 *        class partial list. Stamps each block's magic/class/is_free. Caller holds impl->lock.
 * @return the slab's descriptor, or NULL if the arena is exhausted (no recycled slab and bump would overflow).
 */
static slab_desc_t* refill_class(tcache_impl_t* impl, uint8_t class_idx)
{
  slab_desc_t* desc = free_slabs_pop(impl);
  uint8_t *base, *arena_end = get_arena_end(impl);
  size_t block_size = block_size_for_class(class_idx);
  size_t i, n = SLAB_SIZE / block_size;
  block_t* block;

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
    block = (block_t*) (base + (i * block_size));
    block->magic = BLOCK_MAGIC(block);
    block->class_idx = class_idx;
    block->is_free = true;
    slab_push(desc, block);
  }

  partial_push(impl, desc);
  return desc;
}

// ------------------------------------------------------------------------------------------------
// Central pool (shared across threads, mutex-guarded)
// ------------------------------------------------------------------------------------------------

/** @brief Return @p b to the central pool: push onto its slab's free list, re-list the slab if it was full,
 *         reclaim it if it just drained. Caller holds impl->lock. */
static void central_push(tcache_impl_t* impl, block_t* b)
{
  slab_desc_t* desc = desc_for(impl, b);
  bool was_full = (desc->free_head == NULL);

  slab_push(desc, b);
  desc->active--;

  if (was_full)
  {
    partial_push(impl, desc);
  }

  if (desc->active == 0)
  {
    partial_remove(impl, desc);
    reclaim(impl, desc);
  }
}

/** @brief Take one block from the central pool for @p class_idx (carving a slab if none is partial),
 *         or NULL if the arena is exhausted. Caller holds impl->lock. */
static block_t* central_pop(tcache_impl_t* impl, uint8_t class_idx)
{
  slab_desc_t* desc = impl->partial[class_idx];
  block_t* b;

  if (!desc)
  {
    desc = refill_class(impl, class_idx);

    if (!desc)
    {
      return NULL;
    }
  }

  b = slab_pop(desc);
  desc->active++;

  if (!desc->free_head)
  {
    partial_remove(impl, desc);
  }

  return b;
}

// ------------------------------------------------------------------------------------------------
// Batch transfer (cache <-> central, one lock per batch)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Move up to BATCH_SIZE blocks central -> @p cache for @p class_idx under ONE lock (carving a fresh
 *        slab via refill_class when central runs dry). The amortisation: one lock per batch, not per block.
 * @return the number of blocks moved (0 = central empty AND arena exhausted = OOM).
 */
static size_t refill_from_central(tcache_impl_t* impl, thread_cache_t* cache, uint8_t class_idx)
{
  size_t moved;
  block_t* block;

  pthread_mutex_lock(&impl->lock);

  for (moved = 0; moved < BATCH_SIZE; moved++)
  {
    block = central_pop(impl, class_idx);

    if (!block)
    {
      break;
    }

    cache_push(cache, class_idx, block);
  }

  pthread_mutex_unlock(&impl->lock);
  return moved;
}

/**
 * @brief Shed up to BATCH_SIZE blocks @p cache -> central for @p class_idx under ONE lock. Called from free
 *        when a cache grows past CACHE_CAP, returning memory other threads can reuse.
 */
static void flush_to_central(tcache_impl_t* impl, thread_cache_t* cache, uint8_t class_idx)
{
  size_t i;
  block_t* b;
  pthread_mutex_lock(&impl->lock);

  for (i = 0; i < BATCH_SIZE; i++)
  {
    b = cache_pop(cache, class_idx);

    if (!b)
    {
      break;
    }

    central_push(impl, b);
  }

  pthread_mutex_unlock(&impl->lock);
}

// ------------------------------------------------------------------------------------------------
// Thread-specific data & cache lifetime (create on first touch, reclaim on teardown)
// ------------------------------------------------------------------------------------------------

/** @brief Push @p c onto impl's registry of live caches (LIFO). Takes impl->lock itself (caller must NOT hold it). */
static void register_cache(tcache_impl_t* impl, thread_cache_t* c)
{
  pthread_mutex_lock(&impl->lock);
  c->reg_next = impl->registry;
  impl->registry = c;
  pthread_mutex_unlock(&impl->lock);
}

/**
 * @brief Remove @p c from the registry (singly-linked). Uses a pointer-to-pointer so the head needs no
 *        special case: pp names the slot pointing at the current node, so *pp = c->reg_next splices c out
 *        wherever it sits. Caller holds impl->lock.
 */
static void unregister_cache(tcache_impl_t* impl, thread_cache_t* c)
{
  thread_cache_t** pp = &impl->registry;

  while (*pp && *pp != c)
  {
    pp = &((*pp)->reg_next);
  }

  if (*pp == c)
  {
    *pp = c->reg_next;
  }
}

// ------------------------------------------------------------------------------------------------
// Cache slot pool (inline in impl: no per-thread mmap; slots recycled across threads)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Thread every inline slot onto the pool free list (slots linked via reg_next). Called once from
 *        create, single-threaded, so it takes no lock.
 */
static void cache_pool_init(tcache_impl_t* impl)
{
  size_t i;
  impl->cache_free_head = NULL;

  for (i = 0; i < MAX_CACHES; i++)
  {
    impl->cache_slots[i].reg_next = impl->cache_free_head;
    impl->cache_free_head = &impl->cache_slots[i];
  }
}

/**
 * @brief Pop a free cache slot from the pool, or NULL if exhausted (MAX_CACHES caches live at once).
 *        Self-locking: caller must NOT already hold impl->lock.
 */
static thread_cache_t* cache_pool_pop(tcache_impl_t* impl)
{
  thread_cache_t* c;

  pthread_mutex_lock(&impl->lock);
  c = impl->cache_free_head;

  if (c)
  {
    impl->cache_free_head = c->reg_next;
  }

  pthread_mutex_unlock(&impl->lock);

  return c;
}

/**
 * @brief Return a cache slot to the pool (LIFO). Self-locking: caller must NOT already hold impl->lock.
 *        @p c must already be out of the registry -- reg_next is reused as the pool free-list link.
 */
static void cache_pool_push(tcache_impl_t* impl, thread_cache_t* c)
{
  pthread_mutex_lock(&impl->lock);
  c->reg_next = impl->cache_free_head;
  impl->cache_free_head = c;
  pthread_mutex_unlock(&impl->lock);
}

/**
 * @brief This thread's cache for THIS allocator, created lazily on first touch: look it up via the TSD key,
 *        else pop a slot from impl's inline cache pool, zero it (slots are recycled, not fresh mmap), bind
 *        it to the key, and register it. The hot-path entry for alloc/free.
 * @return the cache, or NULL on pool exhaustion (> MAX_CACHES live) or TSD failure (caller treats as OOM).
 */
static thread_cache_t* get_cache(tcache_impl_t* impl)
{
  thread_cache_t* c = pthread_getspecific(impl->tsd_key);

  if (c)
  {
    return c;
  }

  c = cache_pool_pop(impl);

  if (!c)
  {
    return NULL;
  }

  memset(c, 0, sizeof(*c));
  c->owner = impl;

  if (pthread_setspecific(impl->tsd_key, c) != 0)
  {
    cache_pool_push(impl, c);
    return NULL;
  }

  register_cache(impl, c);
  return c;
}

/**
 * @brief Empty every class list of @p c into the central pool (used at thread exit). Caller holds impl->lock
 *        (impl is taken from c->owner).
 */
static void flush_all_to_central(thread_cache_t* c)
{
  tcache_impl_t* impl = c->owner;
  block_t* b;
  uint8_t class_idx;

  for (class_idx = 0; class_idx < NUM_CLASSES; class_idx++)
  {
    while ((b = cache_pop(c, class_idx)) != NULL)
    {
      central_push(impl, b);
    }
  }
}

/**
 * @brief pthread TSD destructor: runs on THREAD EXIT with this thread's cache. Hands its blocks back to
 *        central, unlinks it from the registry, and returns its slot to the pool -- so a dying thread leaks
 *        nothing. glibc's tcache_thread_shutdown, made portable. Flush + unregister under the lock; the pool
 *        push is self-locking, so it runs after the unlock (no nested lock).
 */
static void cache_destructor(void* arg)
{
  thread_cache_t* c = (thread_cache_t*) arg;
  tcache_impl_t* impl = c->owner;

  pthread_mutex_lock(&impl->lock);

  impl->retired_bytes_in_use += c->bytes_in_use;
  impl->retired_live_allocations += c->live_allocations;
  impl->retired_bytes_requested += c->bytes_requested;

  flush_all_to_central(c);
  unregister_cache(impl, c);
  pthread_mutex_unlock(&impl->lock);

  cache_pool_push(impl, c);
}

// ------------------------------------------------------------------------------------------------
// Backend API (the vtable: create / destroy / alloc / free / stats)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Create a tcache allocator: own mmap for impl + a TCACHE_ARENA_SIZE arena, bump at the base,
 *        mutex and TSD key (with the thread-exit destructor) initialised, and the inline cache pool
 *        threaded onto its free list. @p id unused (one variant).
 * @return the opaque impl, or NULL if any mmap/init step fails (unwinds everything already set up).
 */
static void* tcache_create(mem_backend_id_t id)
{
  (void) id;

  tcache_impl_t* impl = os_mmap(sizeof(tcache_impl_t));

  if (!impl)
  {
    LOG_ERR("Failed to create impl");
    return NULL;
  }

  impl->arena_base = os_mmap(TCACHE_ARENA_SIZE);

  if (!impl->arena_base)
  {
    os_unmap(impl, sizeof(tcache_impl_t));
    LOG_ERR("Failed to create arena");
    return NULL;
  }

  impl->bump = impl->arena_base;

  if (pthread_mutex_init(&impl->lock, NULL) != 0)
  {
    os_unmap(impl->arena_base, TCACHE_ARENA_SIZE);
    os_unmap(impl, sizeof(tcache_impl_t));
    LOG_ERR("Failed to init mutex");
    return NULL;
  }

  if (pthread_key_create(&impl->tsd_key, cache_destructor) != 0)
  {
    pthread_mutex_destroy(&impl->lock);
    os_unmap(impl->arena_base, TCACHE_ARENA_SIZE);
    os_unmap(impl, sizeof(tcache_impl_t));
    return NULL;
  }

  cache_pool_init(impl);
  return impl;
}

/**
 * @brief Destroy the allocator. Caller contract: no concurrent alloc/free. Delete the TSD key first (so no
 *        late thread-exit destructor touches an impl being torn down), then the mutex, arena and impl. The
 *        caches need no freeing -- they are slots inside impl, released when impl is unmapped. NULL is a no-op.
 */
static void tcache_destroy(void* impl)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;

  if (!tcache_impl)
  {
    LOG_ERR("Given impl is NULL");
    return;
  }

  // Delete the key FIRST so no late thread-exit destructor fires on a cache we free below.
  pthread_key_delete(tcache_impl->tsd_key);
  pthread_mutex_destroy(&tcache_impl->lock);
  os_unmap(tcache_impl->arena_base, TCACHE_ARENA_SIZE);
  os_unmap(tcache_impl, sizeof(tcache_impl_t));
}

/**
 * @brief Allocate >= @p size bytes. Fast path: pop this thread's cache (no lock). On a miss, refill a batch
 *        from central under one lock and retry. O(1) amortised.
 * @return a MEM_ALIGN-aligned payload pointer, or NULL if too big (> MAX_CLASS_SIZE) or OOM.
 */
static void* tcache_alloc(void* impl, size_t size)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;
  thread_cache_t* cache;
  block_t* block;
  uint8_t class_idx;

  if (!tcache_impl)
  {
    LOG_ERR("Given impl is NULL");
    return NULL;
  }

  class_idx = size_class_idx_for(size);

  if (class_idx == INVALID_SIZE_CLASS)
  {
    return NULL;
  }

  cache = get_cache(tcache_impl);

  if (!cache)
  {
    return NULL;
  }

  block = cache_pop(cache, class_idx);

  if (!block)
  {
    refill_from_central(tcache_impl, cache, class_idx);
    block = cache_pop(cache, class_idx);

    if (!block)
    {
      return NULL;
    }
  }

  block->user_size = size;
  block->is_free = false;

  cache->live_allocations++;
  cache->bytes_requested += (int64_t) size;
  cache->bytes_in_use += (int64_t) block_size_for_class(class_idx);

  return payload_of(block);
}

/**
 * @brief Free @p ptr: validate its magic, reject double frees (is_free), then push it onto this thread's
 *        cache; if the cache grows past CACHE_CAP, shed a batch to central. free(NULL) is a no-op.
 * @return the original requested size (user_size), for the orchestrator's accounting.
 */
static void tcache_free(void* impl, void* ptr)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;
  thread_cache_t* cache;
  block_t* block;
  size_t user_size;
  uint8_t class_idx;

  if (!tcache_impl)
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

  class_idx = block->class_idx;
  user_size = block->user_size;
  block->is_free = true;

  cache = get_cache(tcache_impl);

  if (!cache)
  {
    // Extreme OOM: can't even mmap a cache.
    // Return the block straight to central under the lock.
    pthread_mutex_lock(&tcache_impl->lock);
    central_push(tcache_impl, block);
    pthread_mutex_unlock(&tcache_impl->lock);
    return;
  }

  cache_push(cache, class_idx, block);

  if (cache->count[class_idx] > CACHE_CAP)
  {
    flush_to_central(tcache_impl, cache, class_idx);
  }

  cache->live_allocations--;
  cache->bytes_requested -= (int64_t) user_size;
  cache->bytes_in_use -= (int64_t) block_size_for_class(class_idx);
}

/**
 * @brief Fill a stats snapshot. Free space has four forms, all counted: free blocks on the central pool's
 *        partial slabs, blocks parked in registered thread caches (both walked under the lock), drained slabs
 *        on free_slabs (SLAB_SIZE each, pages already returned via madvise), and the un-carved arena tail.
 *        bytes_in_use is the running counter (block bytes = header + payload).
 * @note Single-thread-exact; under concurrency the per-cache walk is best-effort (other threads mutate their
 *       own lists without the central lock), so counts may be slightly off -- acceptable for a stats call.
 */
static void tcache_get_stats(void* impl, backend_stats_t* out_stats)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;
  slab_desc_t* desc;
  thread_cache_t* cache;
  block_t* block;
  size_t payload_size, uncarved_size;
  int64_t live_allocations, bytes_requested, bytes_inuse;
  uint8_t class_idx;

  if (!tcache_impl)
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
  out_stats->bytes_mapped = TCACHE_ARENA_SIZE + sizeof(tcache_impl_t);

  pthread_mutex_lock(&tcache_impl->lock);

  for (class_idx = 0; class_idx < NUM_CLASSES; class_idx++)
  {
    payload_size = payload_size_for_class(class_idx);

    for (desc = tcache_impl->partial[class_idx]; desc; desc = desc->next)
    {
      for (block = desc->free_head; block; block = get_next(block))
      {
        out_stats->free_blocks++;
        out_stats->total_free += payload_size;

        if (payload_size > out_stats->largest_free)
        {
          out_stats->largest_free = payload_size;
        }
      }
    }
  }

  live_allocations = tcache_impl->retired_live_allocations;
  bytes_requested = tcache_impl->retired_bytes_requested;
  bytes_inuse = tcache_impl->retired_bytes_in_use;

  // Get stats from the entire registry
  for (cache = tcache_impl->registry; cache; cache = cache->reg_next)
  {
    live_allocations += cache->live_allocations;
    bytes_requested += cache->bytes_requested;
    bytes_inuse += cache->bytes_in_use;

    for (class_idx = 0; class_idx < NUM_CLASSES; class_idx++)
    {
      payload_size = payload_size_for_class(class_idx);

      for (block = cache->list[class_idx]; block; block = get_next(block))
      {
        out_stats->free_blocks++;
        out_stats->total_free += payload_size;

        if (payload_size > out_stats->largest_free)
        {
          out_stats->largest_free = payload_size;
        }
      }
    }
  }

  for (desc = tcache_impl->free_slabs; desc; desc = desc->next)
  {
    out_stats->total_free += SLAB_SIZE;

    if (SLAB_SIZE > out_stats->largest_free)
    {
      out_stats->largest_free = SLAB_SIZE;
    }
  }

  pthread_mutex_unlock(&tcache_impl->lock);

  uncarved_size = (size_t) (get_arena_end(tcache_impl) - tcache_impl->bump);
  out_stats->total_free += uncarved_size;
  out_stats->live_allocations = (size_t) live_allocations;
  out_stats->bytes_requested = (size_t) bytes_requested;
  out_stats->bytes_in_use = (size_t) bytes_inuse;

  if (uncarved_size > out_stats->largest_free)
  {
    out_stats->largest_free = uncarved_size;
  }
}

/** @brief O(1) total bytes held from the OS: the arena plus the impl. */
static size_t tcache_bytes_mapped(const void* impl)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;

  if (!tcache_impl)
  {
    LOG_ERR("Given impl is NULL");
    return 0;
  }

  return TCACHE_ARENA_SIZE + sizeof(tcache_impl_t);
}

/** @brief Return this backend's vtable (static, immutable); the one exported symbol. */
const mem_backend_api_t* backend_get_tcache_api(void)
{
  static const mem_backend_api_t api = {
      .create = &tcache_create,
      .destroy = &tcache_destroy,
      .alloc = &tcache_alloc,
      .free = &tcache_free,
      .get_stats = &tcache_get_stats,
      .get_bytes_mapped = &tcache_bytes_mapped,
  };

  return &api;
}
