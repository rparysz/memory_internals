/**
 *
 * File: buddy_backend.c
 *
 * Author: Rafal Parysz
 * Date: Wed 14 Oct 2026
 *
 * @brief Implementation of buddy_backend
 */

#include "backend.h"
#include "log.h"
#include <iso646.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// ------------------------------------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------------------------------------

#define MAX_ORDER 14
#define MIN_BLOCK 64u
#define MIN_ORDER_BITS 6u
#define BUDDY_ARENA_SIZE (1u << 20)
#define INVALID_ORDER UINT8_MAX
_Static_assert((1u << MIN_ORDER_BITS) == MIN_BLOCK, "MIN_ORDER_BITS must match MIN_BLOCK");
_Static_assert((MIN_BLOCK << MAX_ORDER) == BUDDY_ARENA_SIZE, "order range must span the arena");

// ------------------------------------------------------------------------------------------------
// Types
// ------------------------------------------------------------------------------------------------

typedef struct block
{
  struct block* prev;
  struct block* next;
  size_t user_size;
  uint8_t order;
  bool is_free;
} block_t;

typedef struct
{
  uint8_t* arena_base;
  size_t arena_size;
  block_t* free_lists[MAX_ORDER + 1];
} buddy_impl_t;

// ------------------------------------------------------------------------------------------------
// Constants continuation
// ------------------------------------------------------------------------------------------------

#define HEADER_SIZE MEM_ALIGN_UP(sizeof(block_t), MEM_ALIGN)
_Static_assert(HEADER_SIZE % MEM_ALIGN == 0, "payload must be MEM_ALIGN'ed");

// ------------------------------------------------------------------------------------------------
// Pointer safety (safe-linking)
// ------------------------------------------------------------------------------------------------

static inline block_t* protect_ptr(void* field_addr, block_t* ptr)
{
  return (block_t*) (((uintptr_t) field_addr >> 12) ^ (uintptr_t) ptr);
}

static block_t* get_next(block_t* b)
{
  return protect_ptr(&b->next, b->next);
}

static block_t* get_prev(block_t* b)
{
  return protect_ptr(&b->prev, b->prev);
}

static void set_next(block_t* b, block_t* next)
{
  b->next = protect_ptr(&b->next, next);
}

static void set_prev(block_t* b, block_t* prev)
{
  b->prev = protect_ptr(&b->prev, prev);
}

// ------------------------------------------------------------------------------------------------
// Helpers
// ------------------------------------------------------------------------------------------------

static uint8_t order_from_size(size_t size)
{
  size_t need, width, ceil_log2;
  uint8_t order;

  if (size > BUDDY_ARENA_SIZE)
  {
    return INVALID_ORDER;
  }

  need = size + HEADER_SIZE;

  if (need <= MIN_BLOCK)
  {
    return 0;
  }

  width = sizeof(size_t) * CHAR_BIT;
  ceil_log2 = width - (size_t) __builtin_clzll((unsigned long long) (need - 1));
  order = (uint8_t) (ceil_log2 - MIN_ORDER_BITS);
  return (order > MAX_ORDER) ? INVALID_ORDER : order;
}

static size_t size_from_order(uint8_t order)
{
  return (size_t) MIN_BLOCK << order;
}

static size_t get_payload_size(size_t order)
{
  return size_from_order(order) - HEADER_SIZE;
}

static block_t* buddy_of(buddy_impl_t* impl, block_t* b)
{
  size_t offset = (uint8_t*) b - impl->arena_base;
  size_t buddy_offset = offset ^ size_from_order(b->order);
  return (block_t*) (impl->arena_base + buddy_offset);
}

// ------------------------------------------------------------------------------------------------
// Free-list operations
// ------------------------------------------------------------------------------------------------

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

// ------------------------------------------------------------------------------------------------
// Backend API
// ------------------------------------------------------------------------------------------------

void* buddy_create(mem_backend_id_t id)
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

  impl->arena_size = BUDDY_ARENA_SIZE;
  first = (block_t*) impl->arena_base;
  first->order = MAX_ORDER;
  first->is_free = true;
  list_push(impl, first);

  return impl;
}

void buddy_destroy(void* impl)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return;
  }

  os_unmap(buddy_impl->arena_base, buddy_impl->arena_size);
  os_unmap(buddy_impl, sizeof(buddy_impl_t));
}

void* buddy_alloc(void* impl, size_t size)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;
  block_t *block, *buddy;
  uint8_t order, avail_order;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return NULL;
  }

  order = order_from_size(size);

  if (order == INVALID_ORDER)
  {
    return NULL;
  }

  for (avail_order = order; avail_order <= MAX_ORDER; avail_order++)
  {
    if (buddy_impl->free_lists[avail_order] != NULL)
    {
      break;
    }
  }

  if (avail_order > MAX_ORDER)
  {
    return NULL;
  }

  block = buddy_impl->free_lists[avail_order];
  list_unlink(buddy_impl, block);

  while (avail_order > order)
  {
    avail_order--;
    block->order = (uint8_t) avail_order;
    buddy = buddy_of(buddy_impl, block);
    buddy->is_free = true;
    buddy->order = (uint8_t) avail_order;
    list_push(buddy_impl, buddy);
  }

  block->is_free = false;
  block->user_size = size;

  return (uint8_t*) block + HEADER_SIZE;
}

size_t buddy_free(void* impl, void* ptr)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;
  block_t *block, *buddy;
  size_t freed;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return 0;
  }

  if (ptr == NULL)
  {
    return 0;
  }

  block = (block_t*) ((uint8_t*) ptr - HEADER_SIZE);

  if (block->is_free)
  {
    return 0;
  }

  freed = block->user_size;

  while (block->order < MAX_ORDER)
  {
    buddy = buddy_of(buddy_impl, block);
    if (!buddy->is_free || buddy->order != block->order)
    {
      break;
    }

    list_unlink(buddy_impl, buddy);

    if (buddy < block)
    {
      block = buddy;
    }

    block->order++;
  }

  block->is_free = true;
  list_push(buddy_impl, block);

  return freed;
}

void buddy_get_stats(void* impl, backend_stats_t* out_stats)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;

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
  out_stats->bytes_mapped = buddy_impl->arena_size;

  for (size_t order = 0; order < (MAX_ORDER + 1); order++)
  {
    block_t* head = buddy_impl->free_lists[order];
    for (block_t* b = head; b != NULL; b = get_next(b))
    {
      size_t payload_size = get_payload_size(order);
      out_stats->free_blocks++;
      out_stats->total_free += payload_size;

      if (payload_size > out_stats->largest_free)
      {
        out_stats->largest_free = payload_size;
      }
    }
  }
}

size_t buddy_bytes_mapped(const void* impl)
{
  buddy_impl_t* buddy_impl = (buddy_impl_t*) impl;

  if (buddy_impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return 0;
  }

  return buddy_impl->arena_size + sizeof(buddy_impl_t);
}

/**
 * @brief Return this backend's vtable
 */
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
