/**
 * File: buddy_backend.c
 * Author: Rafal Parysz
 * Date: Wed 14 Oct 2026
 *
 * @brief Binary buddy allocator backend (the Linux page-allocator strategy).
 *
 * Every block is a power-of-two size, 2^k * MIN_BLOCK, named by its ORDER k.
 * One free list per order (free_lists[0..MAX_ORDER]). alloc rounds the request
 * up to an order, finds the smallest free block >= that order, and SPLITS it
 * down, shedding one buddy per level. free MERGES a block with its buddy while
 * the buddy is also free and the same order, cascading up. Coalescing is O(1)
 * address math (XOR) instead of the freelist's boundary-tag neighbour walk.
 *
 * TWO mappings (unlike freelist, which self-hosts its impl inside the arena):
 * the impl lives in its own small mmap, and the arena is a SEPARATE, pristine
 * 2^N region. Buddy needs the managed region to be a clean power of two so the
 * whole arena starts as one order-MAX_ORDER block and the XOR math below holds.
 *
 *   buddy_impl_t (own mmap)            arena (own mmap, BUDDY_ARENA_SIZE = 2^20)
 *   +------------------------+         +------------------------------------------+
 *   | arena_base ------------|-------> | one order-MAX_ORDER block (whole arena)  |
 *   | arena_size             |         +------------------------------------------+
 *   | free_lists[0..14]      |          ^ offset 0 = arena_base; offsets run [0, size)
 *   +------------------------+
 *
 * Orders (MIN_BLOCK=64, MAX_ORDER=14 -> 15 lists). block size = MIN_BLOCK << k:
 *
 *   order:  0    1    2    3    4     ...            13       14
 *   size:  64B 128B 256B 512B 1KiB   ...          512KiB    1MiB(arena)
 *
 * SPLIT-DOWN (alloc): to get order k, take the smallest free block at order
 * j >= k and halve it j-k times; each halving keeps the lower half and pushes
 * the upper half (the buddy) onto the next-lower list. Allocating the smallest
 * size from a fresh arena therefore splits all the way down, leaving one free
 * block at every order below the top:
 *
 *   [-------- order 2 --------]        want order 0
 *   [- o1 -][- o1 -]                   split: push one o1, recurse on the other
 *   [o0][o0][- o1 -]                   split: push one o0, RETURN the other
 *
 * XOR BUDDY (the trick): two buddies are the halves of one aligned parent, so
 * their offsets-from-arena_base differ in exactly ONE bit -- the size bit.
 * Flipping it (XOR with the block size) toggles between them, both directions:
 *
 *   buddy_offset = block_offset XOR size_from_order(order)
 *   buddy_ptr    = arena_base + buddy_offset            (see buddy_of)
 *
 * MERGE (free): compute the buddy; if it is free AND the same order, unlink it,
 * keep the LOWER address as the merged order-(k+1) block, and repeat upward. A
 * free can thus cascade: freeing the last small block can recoalesce the whole
 * arena back to a single order-MAX_ORDER block.
 *
 * One block (header in-place at the block base; size is IMPLIED by the order,
 * never stored -- that is buddy's economy):
 *
 * The 16 B header holds only what's needed while allocated; the free-list links live in the
 * payload of a FREE block (unused there), so an allocated block pays only the header:
 *
 *   allocated:
 *   +----------------+--------------------------------------+
 *   | block_t hdr 16 |   payload (user bytes)               |
 *   +----------------+--------------------------------------+
 *                    ^ returned to caller (MEM_ALIGN-aligned)
 *   |<-------------- size_from_order(order) --------------->|
 *
 *   free:
 *   +----------------+-----------+-----------+--------------+
 *   | block_t hdr 16 | prev link | next link |  (unused)    |
 *   +----------------+-----------+-----------+--------------+
 *                    ^ prev_slot/next_slot = payload words 0,1 (XOR-mangled, safe-linking)
 *
 * The free_lists[] head slots are kept raw. Links are meaningful only while the block is free.
 *
 * Invariants:
 *   - a block of order k sits at an offset that is a multiple of its size
 *     (guaranteed by splitting aligned parents) -> the XOR buddy math is valid
 *   - every block base holds a valid block_t header (free or allocated), so
 *     reading buddy->order / buddy->is_free during merge is always safe
 *   - payload is MEM_ALIGN-aligned (BLOCK_HEADER_SIZE rounded up; arena_base aligned)
 */

#include "backend.h"
#include "log.h"
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// ------------------------------------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------------------------------------

/** @brief log2 of the smallest block, i.e. the size of an order-0 block. */
#define MIN_ORDER_BITS 6u
/** @brief Largest order; the single order-MAX_ORDER block is the whole arena. */
#define MAX_ORDER 14u
/** @brief Smallest block in bytes (order 0) = 2^MIN_ORDER_BITS. */
#define MIN_BLOCK (1u << MIN_ORDER_BITS)
/** @brief Arena size in bytes = the top-order block = 2^(MIN_ORDER_BITS + MAX_ORDER). */
#define BUDDY_ARENA_SIZE ((size_t) 1 << (MIN_ORDER_BITS + MAX_ORDER))
/** @brief "No block fits" sentinel returned by order_from_size (never a real order). */
#define INVALID_ORDER UINT8_MAX
/** @brief Arena size must not overflow size_t (shift amount < its bit width). */
_Static_assert(MIN_ORDER_BITS + MAX_ORDER < sizeof(size_t) * CHAR_BIT, "arena size overflows size_t");
/** @brief Every real order must stay below the sentinel (and within uint8_t). */
_Static_assert(MAX_ORDER < INVALID_ORDER, "order must fit below INVALID_ORDER");

// ------------------------------------------------------------------------------------------------
// Types
// ------------------------------------------------------------------------------------------------

/**
 * @brief Persistent in-place header (16 B) at the base of every block, free or allocated. The block's
 *        size is NOT stored -- it is implied by `order` (size_from_order). The free-list links `prev`/`next`
 *        are NOT here; a free block keeps them in the first two words of its payload (see prev_slot/
 *        next_slot), so an allocated block carries only this header. `user_size` is the caller's requested
 *        size (returned by free); `magic` is set on alloc and rechecked at free to catch foreign/corrupt
 *        pointers. Links are valid only while the block is free.
 */
typedef struct block
{
  size_t user_size;
  uint32_t magic;
  uint8_t order;
  bool is_free;
} block_t;

/**
 * @brief Per-allocator state, in its own mmap (NOT inside the arena). Holds the
 *        base and size of the separate, pristine 2^N arena, plus one free-list
 *        head per order (free_lists[k] = free blocks of order k). The head
 *        slots are kept raw (not XOR-mangled).
 */
typedef struct
{
  uint8_t* arena_base;
  block_t* free_lists[MAX_ORDER + 1];
  size_t bytes_in_use;
  size_t live_allocations;
  size_t bytes_requested;
} buddy_impl_t;

// ------------------------------------------------------------------------------------------------
// Constants continuation
// ------------------------------------------------------------------------------------------------

/** @brief Persistent header size (sizeof(block_t) rounded to MEM_ALIGN = 16). The prev/next links are NOT
 *         counted here -- they overlap the payload of a free block (see prev_slot/next_slot). */
#define BLOCK_HEADER_SIZE MEM_ALIGN_UP(sizeof(block_t), MEM_ALIGN)
_Static_assert(BLOCK_HEADER_SIZE % MEM_ALIGN == 0, "payload must be MEM_ALIGN'ed");
/** @brief Order-0 must hold the header and still leave payload (needs BLOCK_HEADER_SIZE, so asserted here). */
_Static_assert(BLOCK_HEADER_SIZE < MIN_BLOCK, "order-0 block must leave room for payload");
_Static_assert(MIN_BLOCK - BLOCK_HEADER_SIZE >= 2 * sizeof(block_t*), "free block payload must hold both prev+next links");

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
// Order & geometry (the order <-> size <-> buddy-address math)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Smallest order whose block can hold a @p size request (header +
 *        payload), computed with a clz-based ceil-log2.
 * @param size requested payload bytes.
 * @return an order in [0, MAX_ORDER], or INVALID_ORDER if cannot be satisfied
 *
 * need = size + BLOCK_HEADER_SIZE, because the block must cover the header too.
 * The smallest power of two >= need, as an exponent, is `width - clz(need - 1)`.
 * the `- 1` makes an exact power land on itself instead of one order up.
 * Subtracting MIN_ORDER_BITS (= log2(MIN_BLOCK)) turns that exponent into an
 * order. The oversize guard up front doubles as the overflow guard for
 * `size + BLOCK_HEADER_SIZE` and rules out the clz(0) UB; `need <= MIN_BLOCK`
 * short-circuits to order 0 (and keeps the subtraction from underflowing).
 */
static uint8_t order_from_size(size_t size)
{
  size_t need, width, ceil_log2;
  uint8_t order;

  if (size > BUDDY_ARENA_SIZE)
  {
    return INVALID_ORDER;
  }

  need = size + BLOCK_HEADER_SIZE;

  if (need <= MIN_BLOCK)
  {
    return 0;
  }

  width = sizeof(unsigned long long) * CHAR_BIT;
  ceil_log2 = width - (size_t) __builtin_clzll((unsigned long long) (need - 1));
  order = (uint8_t) (ceil_log2 - MIN_ORDER_BITS);
  return (order > MAX_ORDER) ? INVALID_ORDER : order;
}

/** @brief Total bytes of an order-k block (header + payload): MIN_BLOCK << k.
 *         Cast to size_t before the shift so a large order can't overflow. */
static size_t size_from_order(uint8_t order)
{
  return (size_t) MIN_BLOCK << order;
}

/** @brief Usable payload bytes of an order-k block (total minus the header).
 *         get_stats reports free space in these caller-visible terms. */
static size_t get_payload_size(size_t order)
{
  return size_from_order(order) - BLOCK_HEADER_SIZE;
}

static void* payload_of(block_t* b)
{
  return (uint8_t*) b + BLOCK_HEADER_SIZE;
}

/**
 * @brief Address of @p b's buddy -- the other half of the order-(k+1) parent
 *        they were split from. O(1): no search, no stored pointer.
 *
 * Buddies differ in exactly one bit of their offset-from-arena_base: the size
 * bit. XOR-ing the offset with the block size flips that bit, toggling to the
 * sibling (and back -- XOR is its own inverse). Done in offsets, not raw
 * pointers, because "offset is a multiple of size" holds relative to
 * arena_base; arena_base itself is only page-aligned.
 *
 * @param impl the allocator (for arena_base).
 * @param b    a block; its `order` must be current -- the buddy's size, and so
 *             which bit gets flipped, depends on it.
 * @return the buddy's address (always a valid block base inside the arena).
 */
static block_t* buddy_of(buddy_impl_t* impl, block_t* b)
{
  size_t offset = (uint8_t*) b - impl->arena_base;
  size_t buddy_offset = offset ^ size_from_order(b->order);
  return (block_t*) (impl->arena_base + buddy_offset);
}

// ------------------------------------------------------------------------------------------------
// Free-list operations
// ------------------------------------------------------------------------------------------------

/**
 * @brief Push @p b onto the front of its order's free list (LIFO), O(1).
 *        The list is chosen by b->order, so b->order must be set first.
 *
 *   before:  free_lists[k] -> [old] <-> ...
 *   after:   free_lists[k] -> [b] <-> [old] <-> ...
 *
 * old == NULL => that order's list was empty; b becomes the lone element.
 */
static void list_push(buddy_impl_t* impl, block_t* b)
{
  block_t* old_head = impl->free_lists[b->order];

  set_prev(b, NULL);
  set_next(b, old_head);

  if (old_head != NULL)
  {
    set_prev(old_head, b);
  }

  impl->free_lists[b->order] = b;
}

/**
 * @brief Remove @p b from its order's free list, O(1). Used by alloc (take the
 *        chosen block) and by free's merge (absorb the buddy).
 *
 *   before:  ... <-> [bprev] <-> [b] <-> [bnext] <-> ...
 *   after:   ... <-> [bprev] <---------> [bnext] <-> ...   (b off-list)
 *
 * bprev == NULL => b was the head, so the head SLOT free_lists[b->order] (kept
 * raw) moves to bnext. bnext == NULL => b was the tail.
 */
static void list_unlink(buddy_impl_t* impl, block_t* b)
{
  block_t* bprev = get_prev(b);
  block_t* bnext = get_next(b);

  if (bprev)
  {
    set_next(bprev, bnext);
  }
  else
  {
    impl->free_lists[b->order] = bnext;
  }

  if (bnext)
  {
    set_prev(bnext, bprev);
  }
}

/**
 * @brief Smallest order >= @p order whose free list is non-empty -- the block
 *        to carve for a request of that order. Scans upward from @p order.
 * @return that order, or INVALID_ORDER if every list from @p order up is empty
 *         (out of memory).
 */
static uint8_t find_free_order(buddy_impl_t* impl, uint8_t order)
{
  for (uint8_t avail_order = order; avail_order <= MAX_ORDER; avail_order++)
  {
    if (impl->free_lists[avail_order] != NULL)
    {
      return avail_order;
    }
  }

  return INVALID_ORDER;
}

// ------------------------------------------------------------------------------------------------
// Split & merge (the core buddy operations)
// ------------------------------------------------------------------------------------------------

/**
 * @brief Carve @p block down to @p target_order, shedding one buddy per level.
 *
 * Each step halves the block into two order-(k-1) children: the kept (lower)
 * half stays as `block` and keeps shrinking; the upper half (its buddy) becomes
 * a free block pushed onto that order's list. Repeats until block->order == target_order.
 * The caller has already unlinked `block`, and it stays off-list throughout -- it is the
 * allocation-in-progress, not a free block.
 */
static void split_down(buddy_impl_t* impl, block_t* block, uint8_t target_order)
{
  uint8_t child_order;
  block_t* buddy;

  while (block->order > target_order)
  {
    child_order = block->order - 1; // halving -> two order-child_order children
    block->order = child_order;     // kept (lower) half becomes a child; set BEFORE buddy_of
    buddy = buddy_of(impl, block);  // the sibling (upper half); its address needs the new order
    buddy->is_free = true;
    buddy->order = child_order;
    list_push(impl, buddy);
  }
}

/**
 * @brief Coalesce @p block upward as far as possible; the mirror of split_down.
 *
 * At each level, look at the block's buddy (buddy_of) and merge only if it is a
 * WHOLE free block of the SAME order. A differing order means that region is
 * subdivided or in use -- not a mergeable buddy -- so stop. On a merge: unlink
 * the buddy (it stops existing as an independent free block), keep the LOWER of
 * the two addresses as the order-(k+1) parent's base, and bump the order.
 * Repeat until the buddy can't merge or the top order is reached.
 *
 * Pure merge: does NOT set is_free or push -- the caller finalises. Returns the
 * surviving block, which may have RELOCATED to the lower-addressed buddy, so the
 * caller must reassign (block = merge_up(...)).
 */
static block_t* merge_up(buddy_impl_t* impl, block_t* block)
{
  block_t* buddy;

  while (block->order < MAX_ORDER)
  {
    buddy = buddy_of(impl, block);

    if (!buddy->is_free || buddy->order != block->order)
    {
      break;
    }

    list_unlink(impl, buddy);

    if ((uintptr_t) buddy < (uintptr_t) block)
    {
      block = buddy;
    }

    block->order++;
  }

  return block;
}

// ------------------------------------------------------------------------------------------------
// Backend API
// ------------------------------------------------------------------------------------------------

/**
 * @brief Create a buddy allocator: two mmaps -- one for the impl, one for the
 *        pristine 2^N arena -- with the whole arena as a single free order-
 *        MAX_ORDER block on the top list. @p id is unused (one variant).
 *
 * Order matters: map the arena only after the impl succeeds, and unmap the
 * impl if the arena map fails, so a partial failure leaks nothing. The one
 * initial block's header sits at arena_base; list_push reads its order.
 *
 * @return the opaque impl pointer, or NULL if either mmap fails.
 */
static void* buddy_create(mem_backend_id_t id)
{
  (void) id;

  buddy_impl_t* impl = os_mmap(sizeof(buddy_impl_t));
  block_t* first;

  if (impl == NULL)
  {
    LOG_ERR("Failed to create impl");
    return NULL;
  }

  impl->arena_base = os_mmap(BUDDY_ARENA_SIZE);

  if (impl->arena_base == NULL)
  {
    LOG_ERR("Failed to create arena");
    os_unmap(impl, sizeof(buddy_impl_t));
    return NULL;
  }

  first = (block_t*) impl->arena_base;
  first->order = MAX_ORDER;
  first->is_free = true;
  list_push(impl, first);

  return impl;
}

/**
 * @brief Destroy the allocator: unmap the arena, then the impl. NULL is a
 *        no-op (symmetry with free). All live blocks go away with the arena.
 */
static void buddy_destroy(void* impl)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return;
  }

  os_unmap(buddy_impl->arena_base, BUDDY_ARENA_SIZE);
  os_unmap(buddy_impl, sizeof(buddy_impl_t));
}

/**
 * @brief Allocate at least @p size bytes.
 *
 * Four steps:
 *   1. SIZE -> ORDER: round the request up to the smallest order that fits
 *      (order_from_size). Too big / zero-after-guard -> NULL.
 *   2. FIND: smallest order >= that with a free block (find_free_order).
 *      None -> NULL (out of memory).
 *   3. TAKE + SPLIT: unlink that block, then split_down it to the requested
 *      order (shedding one free buddy per level).
 *   4. FINALISE: mark it allocated, record user_size, return the payload.
 *
 * @return a MEM_ALIGN-aligned payload pointer (past the header), or NULL.
 */
static void* buddy_alloc(void* impl, size_t size)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;
  block_t* block;
  uint8_t req_order, avail_order;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return NULL;
  }

  req_order = order_from_size(size);

  if (req_order == INVALID_ORDER)
  {
    return NULL;
  }

  avail_order = find_free_order(buddy_impl, req_order);

  if (avail_order > MAX_ORDER)
  {
    return NULL;
  }

  block = buddy_impl->free_lists[avail_order];

  list_unlink(buddy_impl, block);
  split_down(buddy_impl, block, req_order);

  block->is_free = false;
  block->user_size = size;
  block->magic = BLOCK_MAGIC(block);

  buddy_impl->bytes_in_use += size_from_order(req_order);
  buddy_impl->live_allocations++;
  buddy_impl->bytes_requested += size;

  return payload_of(block);
}

/**
 * @brief Free @p ptr: recover its block, coalesce upward, return it to the lists.
 *
 * Recover the header (ptr - BLOCK_HEADER_SIZE), then validate in order: magic first
 * (foreign / corrupt pointer), then is_free (double free). Capture user_size
 * BEFORE merging -- merge_up may relocate the block to a lower-addressed buddy
 * whose user_size is stale. Then merge_up, mark the surviving block free, and
 * push it (once).
 *
 * @param impl the allocator.
 * @param ptr  a payload pointer from buddy_alloc on this allocator; NULL, a
 *             foreign/corrupt pointer, or a double free is a no-op returning 0.
 * @return the freed block's user_size (for the orchestrator's accounting), or 0.
 */
static void buddy_free(void* impl, void* ptr)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;
  block_t* block;
  size_t freed_size;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return;
  }

  if (ptr == NULL)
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

  freed_size = block->user_size;
  buddy_impl->bytes_in_use -= size_from_order(block->order);
  buddy_impl->bytes_requested -= freed_size;
  buddy_impl->live_allocations--;

  block = merge_up(buddy_impl, block);
  block->is_free = true;
  list_push(buddy_impl, block);
}

/**
 * @brief Fill a stats snapshot by walking all 15 free lists (Option-B layering:
 *        the backend reports only what it owns; the orchestrator assembles the
 *        public struct).
 *
 * free_blocks and total_free accumulate across every order; largest_free tracks
 * the biggest free payload seen. Free space is reported in payload terms
 * (size_from_order - header), consistent with the freelist backend.
 */
static void buddy_get_stats(void* impl, backend_stats_t* out_stats)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;
  block_t *head, *b;
  size_t order, payload_size;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return;
  }

  if (out_stats == NULL)
  {
    LOG_ERR("out_stats is NULL");
    return;
  }

  *out_stats = (backend_stats_t){0};
  out_stats->ext_frag_applicable = true;
  out_stats->bytes_mapped = BUDDY_ARENA_SIZE + sizeof(buddy_impl_t);
  out_stats->bytes_in_use = buddy_impl->bytes_in_use;
  out_stats->live_allocations = buddy_impl->live_allocations;
  out_stats->bytes_requested = buddy_impl->bytes_requested;

  for (order = 0; order < (MAX_ORDER + 1); order++)
  {
    head = buddy_impl->free_lists[order];
    for (b = head; b != NULL; b = get_next(b))
    {
      payload_size = get_payload_size(order);
      out_stats->free_blocks++;
      out_stats->total_free += payload_size;

      if (payload_size > out_stats->largest_free)
      {
        out_stats->largest_free = payload_size;
      }
    }
  }
}

/** @brief O(1) total bytes held from the OS: the arena plus the impl. */
static size_t buddy_bytes_mapped(const void* impl)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return 0;
  }

  return BUDDY_ARENA_SIZE + sizeof(buddy_impl_t);
}

/** @brief Return this backend's vtable (static, immutable); the one exported symbol. */
const mem_backend_api_t* backend_get_buddy_api(void)
{
  static const mem_backend_api_t api = {
      .create = &buddy_create,
      .destroy = &buddy_destroy,
      .alloc = &buddy_alloc,
      .free = &buddy_free,
      .get_stats = &buddy_get_stats,
      .get_bytes_mapped = &buddy_bytes_mapped,
  };

  return &api;
}
