/**
 * File: freelist_backend.c
 * Author: Rafal Parysz
 * Date: Sat 03 Oct 2026
 *
 * @brief Free-list arena allocator backend (first-fit + split + coalescing).
 *
 * One mmap'd arena, self-hosted: freelist_impl_t sits at the front, the rest is
 * tiled by variable-size blocks with no gaps. alloc = first-fit + split.
 * free = coalesce with free physical neighbours, then push onto a doubly-linked
 * free list. Freed memory is reused, returned to the OS only on destroy.
 *
 * Arena layout (one mmap of FREE_LIST_ARENA_SIZE):
 *
 *   mmap base
 *   |
 *   v
 *   +-----------------+-------------+-------------+-------------+----------+
 *   | freelist_impl_t |   block 0   |   block 1   |   block 2   |   ...    |
 *   +-----------------+-------------+-------------+-------------+----------+
 *   |<-- IMPL_SIZE -->|<----------- tiled blocks, no gaps ---------------->|
 *                     ^                                                    ^
 *                     first block                                     arena_end
 *                     (= base + IMPL_SIZE)                   (= base + arena_size)
 *
 * One block (block->size counts the WHOLE block, header + payload + footer). The free-list links
 * (prev/next) live in a FREE block's payload (words 0,1) -- an allocated block's payload is all the
 * user's, so the links cost no persistent header bytes:
 *
 *   allocated:
 *   +----------------+----------------------------+------------------+
 *   | block_t hdr 32 |   payload (user bytes)     | footer_t         |
 *   +----------------+----------------------------+------------------+
 *                    ^ payload_of(b)              ^ footer (get_own_footer)
 *   |<----------------------- block->size ---------------------------->|
 *
 *   free:
 *   +----------------+-----------+-----------+-----+------------------+
 *   | block_t hdr 32 | prev link | next link | ... | footer_t         |
 *   +----------------+-----------+-----------+-----+------------------+
 *                    ^ prev_slot/next_slot = payload words 0,1 (XOR-mangled, safe-linking)
 *
 * Boundary tags: the footer mirrors block->size, so the block to the LEFT can
 * be found from its footer at (b - FOOTER_SIZE) -> that's get_prev_footer.
 * The block to the RIGHT is just (b + block->size) -> next_physical.
 * free_head is kept raw. Links are meaningful only while the block is free.
 *
 * Invariants:
 *   - header.size == footer.size           (update_block_size writes both)
 *   - arena is perfectly tiled             (b + b->size == next block or arena_end)
 *   - payload is MEM_ALIGN-aligned         (BLOCK_HEADER_SIZE/FOOTER_SIZE rounded up)
 */

#include "backend.h"
#include "log.h"
#include "mem/allocator.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// ------------------------------------------------------------------------------------------------
// Types
// ------------------------------------------------------------------------------------------------

/**
 * @brief Placement policy: how find_block picks which free block to carve.
 *        first  = first that fits (scan from head, stop early);
 *        best   = smallest that fits (full scan, tightest leftover);
 *        worst  = largest that fits (full scan, biggest leftover);
 *        next   = first that fits, but resume from the last search position
 *                 (the rover) instead of the head — see find_next_fit.
 */
typedef enum
{
  FREELIST_FIRST_FIT,
  FREELIST_BEST_FIT,
  FREELIST_WORST_FIT,
  FREELIST_NEXT_FIT,
} freelist_policy_t;

/**
 * @brief Persistent in-arena header (32 B) at the start of every block; layout is
 *        [block_t | payload | footer_t]. The free-list links are NOT here -- a free block keeps
 *        prev/next in the first two words of its payload (see prev_slot/next_slot), so an allocated
 *        block carries only this header. `size` (total block bytes) and the footer persist always
 *        (coalescing needs them); the links are valid only while the block is free.
 */
typedef struct block
{
  size_t size;      ///< total block bytes: header + payload + footer
  size_t user_size; ///< bytes the caller requested (returned by free())
  uint32_t magic;
  bool is_free;
} block_t;

/**
 * @brief Boundary tag at the block's tail, mirroring block_t::size, so the
 *        next block can find this one by stepping back from its header.
 */
typedef struct
{
  size_t size; ///< copy of the owning block's total size
} footer_t;

/**
 * @brief Per-allocator state, self-hosted at the front of the arena.
 */
typedef struct
{
  block_t* free_head;  ///< head of the doubly-linked free list (raw, not mangled)
  block_t* rover;      ///< next-fit resume point; INVARIANT: on the free list, or NULL
  size_t arena_size;   ///< total mmap'd bytes (for munmap + bytes_mapped)
  size_t bytes_in_use; ///< Bytes in use
  size_t live_allocations;
  size_t bytes_requested;
  freelist_policy_t policy;
} freelist_impl_t;

// ------------------------------------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------------------------------------

/** @brief Bytes the arena is mmap'd with (1 MiB). */
#define FREE_LIST_ARENA_SIZE (1024 * 1024)
/** @brief Persistent header size (sizeof(block_t) rounded to MEM_ALIGN = 32). The prev/next links are
 *         NOT counted here -- they overlap the payload of a free block (see prev_slot/next_slot). */
#define BLOCK_HEADER_SIZE MEM_ALIGN_UP(sizeof(block_t), MEM_ALIGN)
/** @brief Footer (boundary tag) size, rounded up to keep block boundaries aligned. */
#define FOOTER_SIZE MEM_ALIGN_UP(sizeof(footer_t), MEM_ALIGN)
/** @brief Bytes reserved at the arena front for freelist_impl_t, kept aligned. */
#define IMPL_SIZE MEM_ALIGN_UP(sizeof(freelist_impl_t), MEM_ALIGN)

_Static_assert(BLOCK_HEADER_SIZE % MEM_ALIGN == 0, "payload must be max-aligned");
_Static_assert(IMPL_SIZE % MEM_ALIGN == 0, "impl_size must be max-aligned");
_Static_assert(MEM_ALIGN >= 2 * sizeof(block_t*), "a free block's payload (>= MEM_ALIGN) must hold both prev+next links");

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

/** @brief A FREE block's prev link slot: payload word 0 (unused by the user while free). */
static inline block_t** prev_slot(block_t* b)
{
  return (block_t**) ((uint8_t*) b + BLOCK_HEADER_SIZE);
}

/** @brief A FREE block's next link slot: payload word 1 (unused by the user while free). */
static inline block_t** next_slot(block_t* b)
{
  return (block_t**) ((uint8_t*) b + BLOCK_HEADER_SIZE + sizeof(block_t*));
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

static block_t* get_prev(block_t* b)
{
  block_t** prevslot = prev_slot(b);
  return protect_ptr(prevslot, *prevslot);
}

static void set_prev(block_t* b, block_t* prev)
{
  block_t** prevslot = prev_slot(b);
  *prevslot = protect_ptr(prevslot, prev);
}

// ------------------------------------------------------------------------------------------------
// Block geometry & navigation
// ------------------------------------------------------------------------------------------------

static footer_t* get_own_footer(block_t* b)
{
  return (footer_t*) ((uint8_t*) b + b->size - FOOTER_SIZE);
}

static footer_t* get_prev_footer(block_t* b)
{
  return (footer_t*) ((uint8_t*) b - FOOTER_SIZE);
}

static void* payload_of(block_t* b)
{
  return (uint8_t*) b + BLOCK_HEADER_SIZE;
}

static block_t* block_from_payload(void* p)
{
  return (block_t*) ((uint8_t*) p - BLOCK_HEADER_SIZE);
}

static void update_block_size(block_t* b, size_t size)
{
  b->size = size;
  get_own_footer(b)->size = size;
}

static block_t* next_physical(freelist_impl_t* fl, block_t* b)
{
  block_t* n = (block_t*) ((uint8_t*) b + b->size);
  uint8_t* arena_end = (uint8_t*) fl + fl->arena_size;
  return ((uint8_t*) n + BLOCK_HEADER_SIZE <= arena_end) ? n : NULL;
}

static block_t* prev_physical(freelist_impl_t* fl, block_t* b)
{
  uint8_t* arena_start = (uint8_t*) fl + IMPL_SIZE;
  if ((uint8_t*) b <= arena_start)
  {
    return NULL;
  }

  return (block_t*) ((uint8_t*) b - get_prev_footer(b)->size);
}

// ------------------------------------------------------------------------------------------------
// Free-list operations
// ------------------------------------------------------------------------------------------------

/**
 * @brief Swap old out of the free list and new into its slot, O(1).
 *
 * @param fl the free-list state; free_head moves to new if old was the head.
 * @param new inherits old's neighbours. The neighbours are re-pointed at @p new, so
 * @param old becomes unreachable (its own links are left stale — it's about to be
 *            handed to the caller as an allocated block). Used by the alloc split path.
 *
 *   before:   ... <-> [p] <-> [old] <-> [n] <-> ...
 *   after:    ... <-> [p] <-> [new] <-> [n] <-> ...   (old now off-list)
 *
 * p == NULL => old was the head (free_head moves to new);
 * n == NULL => old was the tail.
 */
static void list_replace(freelist_impl_t* fl, block_t* old, block_t* new)
{
  block_t* p = get_prev(old);
  block_t* n = get_next(old);
  set_next(new, n);
  set_prev(new, p);

  if (p)
  {
    set_next(p, new);
  }
  else
  {
    fl->free_head = new;
  }

  if (n)
  {
    set_prev(n, new);
  }
}

/**
 * @brief Remove b from the free list, O(1).
 *
 * @param fl the free-list state; free_head moves to bnext if b was the head.
 * @param b removed from the list; its two neighbours are re-pointed at each
 *          other, routing around b. b's own links are left stale (it's about to
 *          be allocated or absorbed by a coalesce). Used by alloc no-split and
 *          by coalescing.
 *
 *   before:   ... <-> [bprev] <-> [b] <-> [bnext] <-> ...
 *   after:    ... <-> [bprev] <---------> [bnext] <-> ...   (b now off-list)
 *
 * bprev == NULL => b was the head (free_head moves to bnext);
 * bnext == NULL => b was the tail.
 *
 * Rover fix-up: fl->rover caches a position in this list for next-fit, so
 * removing the block it points at would leave it dangling (the next search would
 * walk from an off-list node). As the single choke point for removal — alloc's
 * no-split path AND both coalesce directions all funnel here — this is the one
 * place to repair it: if b is the rover, slide the rover to bnext (its successor
 * in scan order; NULL => next search restarts at the head). Keeps the invariant
 * "rover is on the free list, or NULL".
 */
static void list_unlink(freelist_impl_t* fl, block_t* b)
{
  block_t* bnext = get_next(b);
  block_t* bprev = get_prev(b);

  if (bprev)
  {
    set_next(bprev, bnext);
  }
  else
  {
    fl->free_head = bnext;
  }

  if (bnext)
  {
    set_prev(bnext, bprev);
  }

  if (fl->rover == b)
  {
    fl->rover = bnext; // keep the next-fit rover on the list
  }
}

/**
 * @brief Insert b at the head of the free list (LIFO), O(1).
 *
 * @param fl the free-list state; free_head is set to b.
 * @param b becomes the new head: its next points at the old head, its prev is
 *          NULL, and the old head (if any) back-links to b. Used when freeing.
 *
 *   before:   free_head -> [old] <-> [x] <-> ...
 *   after:    free_head -> [b] <-> [old] <-> [x] <-> ...
 *
 * old == NULL => list was empty; b becomes the lone element.
 */
static void list_push_front(freelist_impl_t* fl, block_t* b)
{
  block_t* old = fl->free_head;
  set_next(b, old);
  set_prev(b, NULL);

  // Head can be null if the freelist is exhausted
  if (old)
  {
    set_prev(old, b);
  }

  fl->free_head = b;
}

// ------------------------------------------------------------------------------------------------
// Coalescing
// ------------------------------------------------------------------------------------------------

/**
 * @brief Merge b with the next physical block if that neighbour is free.
 *_
 * @param fl the free-list state (the absorbed neighbour is unlinked from it).
 * @param b  the just-freed block; may grow to the right.
 *
 * Grows b in place over its right neighbour — b's start address does not change,
 * so there is nothing to return. The absorbed neighbour is unlinked from the
 * free list first; update_block_size rewrites b's footer at the new end.
 *
 *   before:   [ b (freeing) ][ next (free) ][ ... ]
 *   after:    [ b ......... grown ........ ][ ... ]
 */
static void forward_coalesce(freelist_impl_t* fl, block_t* b)
{
  block_t* n = next_physical(fl, b);

  if (n)
  {
    if (n->is_free)
    {
      list_unlink(fl, n);
      update_block_size(b, b->size + n->size);
    }
  }
}

/**
 * @brief Merge b into the previous physical block if that neighbour is free.
 *
 * @param fl the free-list state (the previous block is unlinked from it).
 * @param b  the just-freed (and possibly already forward-merged) block.
 * @return   the merged block: the previous block if merged, otherwise b.

 * The merged block starts at the PREVIOUS block's address, so the anchor moves;
 * the caller must adopt the return value (block = backward_coalesce(...)). The
 * previous block is unlinked from the free list, then grown over b.
 *
 *   before:   [ prev (free) ][ b (freeing) ][ ... ]
 *   after:    [ prev ....... grown ....... ][ ... ]   <- returned anchor
 */
static block_t* backward_coalesce(freelist_impl_t* fl, block_t* b)
{
  block_t* p = prev_physical(fl, b);

  if (p)
  {
    if (p->is_free)
    {
      list_unlink(fl, p);
      update_block_size(p, p->size + b->size);
      return p;
    }
  }

  return b;
}

// ------------------------------------------------------------------------------------------------
// Placement policy
// ------------------------------------------------------------------------------------------------

/**
 * @brief Map a public backend id to the free-list placement policy it selects.
 *        Any non-freelist / unknown id defaults to first-fit.
 *
 * @param id a MEM_BACKEND_ID_FREELIST_* value.
 * @return the corresponding placement policy.
 */
static freelist_policy_t policy_from_id(mem_backend_id_t id)
{
  switch (id)
  {
    case MEM_BACKEND_ID_FREELIST_BESTFIT:
      return FREELIST_BEST_FIT;
    case MEM_BACKEND_ID_FREELIST_WORSTFIT:
      return FREELIST_WORST_FIT;
    case MEM_BACKEND_ID_FREELIST_NEXTFIT:
      return FREELIST_NEXT_FIT;
    default:
      return FREELIST_FIRST_FIT;
  }
}

/**
 * @brief Next-fit search: first block that fits, but starting from the rover
 *        (where the previous search stopped) instead of the head. The scan
 *        order is circular; a linear list fakes the circle with two passes.
 *
 *   phase 1:  rover ------------------> tail
 *   phase 2:  head --> rover (exclusive)          (the wrap)
 *
 * Together they visit every block once in circular order from the rover. The
 * `b != start` guard ends phase 2 at the rover, so no block is scanned twice
 * and the loop can't spin.
 *
 * On a hit, the rover is advanced to get_next(hit) — i.e. PAST the block we are
 * about to hand out (the caller will remove it), so the next search resumes at a
 * block still on the list. This is also why only list_unlink (never
 * list_replace) needs the rover fix-up: the rover is never the returned block
 * itself.
 *
 * Edge cases fall out for free: rover == NULL (first call, or we handed out the
 * tail last time) => start at head, phase 2 skipped => behaves as plain
 * first-fit until the rover is set again.
 *
 * @param fl     the free-list state (fl->rover is read and updated).
 * @param needed total block size required (header + payload + footer).
 * @return a suitable block, or NULL if none fits.
 */
static block_t* find_next_fit(freelist_impl_t* fl, size_t needed)
{
  block_t* start = fl->rover ? fl->rover : fl->free_head;

  // phase 1: rover -> tail
  for (block_t* b = start; b; b = get_next(b))
  {
    if (b->size >= needed)
    {
      fl->rover = get_next(b);
      return b;
    }
  }

  // phase 2: head -> rover (exclusive), the wrap
  for (block_t* b = fl->free_head; b && b != start; b = get_next(b))
  {
    if (b->size >= needed)
    {
      fl->rover = get_next(b);
      return b;
    }
  }

  return NULL;
}

/**
 * @brief Find a free block of at least @p needed bytes, per fl's policy.
 *
 * - first-fit: the first block that fits (stops early, O(k)).
 * - best-fit:  the smallest block that fits (full scan; tightest leftover).
 * - worst-fit: the largest block that fits (full scan; biggest leftover).
 * - next-fit:  delegated to find_next_fit (resume from the rover, not the head).
 *
 * @param fl     the free-list state.
 * @param needed total block size required (header + payload + footer).
 * @return a suitable block, or NULL if none fits.
 */
static block_t* find_block(freelist_impl_t* fl, size_t needed)
{
  block_t *best = NULL, *b;
  freelist_policy_t policy = fl->policy;
  size_t best_size = (policy == FREELIST_WORST_FIT) ? 0 : SIZE_MAX;

  if (policy == FREELIST_NEXT_FIT)
  {
    return find_next_fit(fl, needed);
  }

  for (b = fl->free_head; b; b = get_next(b))
  {
    if (b->size < needed)
    {
      continue;
    }

    switch (policy)
    {
      case FREELIST_FIRST_FIT:
      {
        return b;
      }
      case FREELIST_BEST_FIT:
      {
        if (b->size < best_size)
        {
          best = b;
          best_size = b->size;
        }
        break;
      }
      case FREELIST_WORST_FIT:
      {
        if (b->size > best_size)
        {
          best = b;
          best_size = b->size;
        }
        break;
      }
      default:
        return NULL;
    }
  }

  return best;
}

// ------------------------------------------------------------------------------------------------
// Backend API
// ------------------------------------------------------------------------------------------------

/**
 * @brief Create a free-list allocator: mmap one arena, self-host the impl at
 *        its front, and make the rest a single free block.
 *
 * @return opaque impl pointer (the arena base), or NULL if the mmap failed.
 */
static void* freelist_create(mem_backend_id_t id)
{
  block_t* first_block;
  freelist_impl_t* impl;
  uint8_t* raw_bytes = os_mmap(FREE_LIST_ARENA_SIZE);

  if (raw_bytes == NULL)
  {
    return NULL;
  }

  first_block = (block_t*) (raw_bytes + IMPL_SIZE);
  update_block_size(first_block, FREE_LIST_ARENA_SIZE - IMPL_SIZE);
  set_next(first_block, NULL);
  set_prev(first_block, NULL);
  first_block->is_free = true;
  first_block->magic = BLOCK_MAGIC(first_block);

  impl = (freelist_impl_t*) raw_bytes;
  impl->arena_size = FREE_LIST_ARENA_SIZE;
  impl->free_head = first_block;
  impl->rover = NULL;
  impl->policy = policy_from_id(id);

  return impl;
}

/**
 * @brief Destroy the allocator: unmap the whole arena (impl + all blocks).
 *
 * @param impl the allocator created by freelist_create (NULL is a no-op).
 */
static void freelist_destroy(void* impl)
{
  freelist_impl_t* freelist_impl = (freelist_impl_t*) impl;

  if (!freelist_impl)
  {
    LOG_ERR("freelist_impl is NULL");
    return;
  }

  freelist_impl = (freelist_impl_t*) impl;
  os_unmap(impl, freelist_impl->arena_size);
}

/**
 * @brief Allocate `size` bytes: first-fit search, splitting the found block
 *        when the leftover is large enough to be a usable free block.
 *
 * @param impl the allocator.
 * @param size bytes requested (0 returns NULL).
 * @return pointer to >= size bytes, MEM_ALIGN-aligned, or NULL if none fits.

 * Sizing & alignment. A block must hold a header, the payload, and a footer, so
 * the total needed is BLOCK_HEADER_SIZE + MEM_ALIGN_UP(size, MEM_ALIGN) +
 * FOOTER_SIZE. The payload is rounded up to MEM_ALIGN so every block boundary
 * stays aligned: the returned pointer payload_of(cur) = cur + BLOCK_HEADER_SIZE
 * is aligned by construction, and after a split the remainder starts at
 * cur + total, which is aligned only if `total` is a multiple of MEM_ALIGN.
 * A single unrounded size would misalign that remainder and every block carved
 * after it (the arena is tiled, so one bad boundary poisons the rest).
 *
 * Split vs whole. If the leftover after carving `total` can itself be a usable
 * free block (own header + footer + at least one MEM_ALIGN payload, i.e.
 * rem_min_size), split: shrink cur to `total` and put the remainder on the list
 * in cur's place. Otherwise hand out the whole block; the slack rides with the
 * allocation as internal fragmentation and is recovered intact on free.
 *
 *   split of found block `cur` (size S) for a request needing `total`:
 *
 *     before:  [ cur ............... S ............... ]    (on the free list)
 *     after:   [ cur = total ][ rem = S - total (free) ]    cur -> caller,
 *                                                           rem replaces cur
 *
 */
static void* freelist_alloc(void* impl, size_t size)
{
  freelist_impl_t* freelist_impl = (freelist_impl_t*) impl;
  size_t block_size_total, rem_min_size;
  block_t *cur, *rem;

  if (!freelist_impl)
  {
    LOG_ERR("freelist_impl is NULL");
    return NULL;
  }

  if (size == 0)
  {
    return NULL;
  }

  block_size_total = BLOCK_HEADER_SIZE + MEM_ALIGN_UP(size, MEM_ALIGN) + FOOTER_SIZE;
  rem_min_size = BLOCK_HEADER_SIZE + MEM_ALIGN + FOOTER_SIZE;

  // Walk the list and find the suitable block
  cur = find_block(freelist_impl, block_size_total);

  if (cur == NULL)
  {
    return NULL; // arena exhausted
  }

  if (cur->size >= block_size_total + rem_min_size)
  {
    rem = (block_t*) ((uint8_t*) cur + block_size_total);
    rem->is_free = true;
    rem->magic = BLOCK_MAGIC(rem);

    update_block_size(rem, cur->size - block_size_total); // size rem BEFORE shrinking cur
    update_block_size(cur, block_size_total);
    list_replace(freelist_impl, cur, rem);
  }
  else
  {
    list_unlink(freelist_impl, cur);
  }

  cur->is_free = false;
  cur->user_size = size;
  cur->magic = BLOCK_MAGIC(cur);

  freelist_impl->bytes_in_use += cur->size;
  freelist_impl->live_allocations++;
  freelist_impl->bytes_requested += size;

  return payload_of(cur);
}

/**
 * @brief Free a block: validate, coalesce with free neighbours, push to the list.
 *
 * @param impl the allocator.
 * @param ptr  a payload pointer from freelist_alloc on this allocator (NULL is
 *             a no-op returning 0).
 * @return the freed block's user_size (for the orchestrator's accounting), or 0
 *         if ptr is NULL / foreign / already free.
 *
 * Steps:
 *   1. Recover the header from the payload pointer (block_from_payload).
 *   2. Validate: magic must match (catches foreign/corrupt pointers) and the
 *      block must not already be free (catches double-free). Either fails -> 0.
 *   3. Coalesce: forward (absorb the next physical block if free) THEN backward
 *      (merge into the previous block if free). Forward+backward order gives a
 *      full triple-merge when both neighbours are free. backward_coalesce may
 *      relocate the anchor to the previous block, so reassign `block`.
 *   4. Push the single resulting block onto the front of the free list (LIFO).
 *
 * user_size is read BEFORE coalescing, because coalescing reassigns `block`
 * (to the previous block) whose user_size is stale.
 *
 */
static void freelist_free(void* impl, void* ptr)
{
  freelist_impl_t* freelist_impl = (freelist_impl_t*) impl;
  block_t* block;
  size_t user_size;

  if (!freelist_impl)
  {
    LOG_ERR("given freelist_impl is NULL");
    return;
  }

  if (ptr == NULL)
  {
    return;
  }

  block = block_from_payload(ptr);

  if (block->magic != BLOCK_MAGIC(block))
  {
    LOG_ERR("invalid magic in block");
    return;
  }

  if (block->is_free)
  {
    LOG_ERR("block already free");
    return;
  }

  user_size = block->user_size;

  freelist_impl->bytes_in_use -= block->size;
  freelist_impl->live_allocations--;
  freelist_impl->bytes_requested -= user_size;

  forward_coalesce(freelist_impl, block);
  block = backward_coalesce(freelist_impl, block);

  block->is_free = true;
  list_push_front(freelist_impl, block);
}

static void freelist_get_stats(void* impl, backend_stats_t* out_stats)
{
  freelist_impl_t* freelist_impl = (freelist_impl_t*) impl;
  block_t* block;
  size_t payload_size;

  if (!freelist_impl)
  {
    LOG_ERR("given freelist_impl is NULL");
    return;
  }

  if (!out_stats)
  {
    LOG_ERR("out_stats is NULL");
    return;
  }

  *out_stats = (backend_stats_t){0};
  out_stats->ext_frag_applicable = true;
  out_stats->bytes_mapped = freelist_impl->arena_size;
  out_stats->bytes_in_use = freelist_impl->bytes_in_use;
  out_stats->live_allocations = freelist_impl->live_allocations;
  out_stats->bytes_requested = freelist_impl->bytes_requested;

  for (block = freelist_impl->free_head; block; block = get_next(block))
  {
    payload_size = block->size - BLOCK_HEADER_SIZE - FOOTER_SIZE;
    out_stats->free_blocks++;
    out_stats->total_free += payload_size;

    if (payload_size > out_stats->largest_free)
    {
      out_stats->largest_free = payload_size;
    }
  }
}

/**
 * @brief Bytes this allocator holds from the OS = the fixed arena size
 *        (mapped once at create; constant for the allocator's life).
 *
 * @param impl the allocator.
 */
static size_t freelist_bytes_mapped(const void* impl)
{
  freelist_impl_t* freelist_impl = (freelist_impl_t*) impl;

  if (!freelist_impl)
  {
    LOG_ERR("given freelist_impl is NULL");
    return 0;
  }

  return freelist_impl->arena_size;
}

/**
 * @brief Return this backend's vtable
 */
const mem_backend_api_t* backend_get_freelist_api(void)
{
  static const mem_backend_api_t api = {
      .create = &freelist_create,
      .destroy = &freelist_destroy,
      .alloc = &freelist_alloc,
      .free = &freelist_free,
      .get_stats = &freelist_get_stats,
      .get_bytes_mapped = &freelist_bytes_mapped,
  };

  return &api;
}
