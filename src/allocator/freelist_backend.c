/**
 *
 * File: freelist_backend.c
 *
 * Author: Rafal Parysz
 * Date: Sat 03 Oct 2026
 *
 * @brief Implementation of freelist_backend
 */

#include "backend.h"
#include "log.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define BLOCK_SECRET 0xABCD1234
#define BLOCK_MAGIC(block) ((uint32_t) ((uintptr_t) (block) ^ BLOCK_SECRET))

typedef struct block
{
  size_t size;
  size_t user_size;
  struct block* prev;
  struct block* next;
  uint32_t magic;
  bool is_free;
} block_t;

typedef struct
{
  size_t size;
} footer_t;

typedef struct
{
  size_t arena_size;
  block_t* free_head;
} freelist_impl_t;

#define FREE_LIST_ARENA_SIZE (1024 * 1024)
#define BLOCK_HEADER_SIZE MEM_ALIGN_UP(sizeof(block_t), MEM_ALIGN)
#define FOOTER_SIZE MEM_ALIGN_UP(sizeof(footer_t), MEM_ALIGN)
#define IMPL_SIZE MEM_ALIGN_UP(sizeof(freelist_impl_t), MEM_ALIGN)
_Static_assert(BLOCK_HEADER_SIZE % MEM_ALIGN == 0, "payload must be max-aligned");
_Static_assert(IMPL_SIZE % MEM_ALIGN == 0, "impl_size must be max-aligned");

static inline block_t* protect_ptr(void* field_addr, block_t* ptr)
{
  return (block_t*) (((uintptr_t) field_addr >> 12) ^ (uintptr_t) ptr);
}

static footer_t* get_own_footer(block_t* b)
{
  return (footer_t*) ((uint8_t*) b + b->size - FOOTER_SIZE);
}

static footer_t* get_prev_footer(block_t* b)
{
  return (footer_t*) ((uint8_t*) b - FOOTER_SIZE);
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
}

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

static void* freelist_create(void)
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

  return impl;
}

static void freelist_destroy(void* impl)
{
  freelist_impl_t* freelist_impl;

  if (impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return;
  }

  freelist_impl = (freelist_impl_t*) impl;
  os_unmap(impl, freelist_impl->arena_size);
}

static void* freelist_alloc(void* impl, size_t size)
{
  size_t block_size_total, rem_min_size;
  block_t *cur, *rem;
  freelist_impl_t* freelist_impl;

  if (impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return NULL;
  }

  if (size == 0)
  {
    return NULL;
  }

  freelist_impl = (freelist_impl_t*) impl;
  cur = freelist_impl->free_head;

  // Align the size in case of split below so that the reminder block lands clearly aligmend.
  // If needed size weren't a multiple of MEM_ALIGN, the reminder block and its payload would land misaligned.
  // Rounding the requested size keeps needed_size a multiple of MEM_ALIGN, so every craved block stays on
  // aligned boundary.
  block_size_total = BLOCK_HEADER_SIZE + MEM_ALIGN_UP(size, MEM_ALIGN) + FOOTER_SIZE;

  // Find the first suitable block that can satisfy the needed size
  while (cur && cur->size < block_size_total)
  {
    cur = get_next(cur);
  }

  // Arena exhausted
  if (cur == NULL)
  {
    return NULL;
  }

  // Minimum size needed for the reminder block
  rem_min_size = BLOCK_HEADER_SIZE + MEM_ALIGN + FOOTER_SIZE;

  // Split or take whole?
  if (cur->size >= (block_size_total + rem_min_size))
  {
    // SPLIT. The remainder is carved from the tail of cur.
    rem = (block_t*) ((uint8_t*) cur + block_size_total); // remainder starts right after the used part
    update_block_size(rem, cur->size - block_size_total);
    rem->is_free = true;
    rem->magic = BLOCK_MAGIC(rem);
    list_replace(freelist_impl, cur, rem);

    // cur now owns ONLY the used part. Must shrink it, or cur and rem would
    // both claim the tail bytes -> overlap/corruption.
    update_block_size(cur, block_size_total);
  }
  else
  {
    // NO SPLIT.
    list_unlink(freelist_impl, cur);
  }

  cur->is_free = false; // owned by the caller now
  cur->user_size = size;
  cur->magic = BLOCK_MAGIC(cur);

  return payload_of(cur);
}

static size_t freelist_free(void* impl, void* ptr)
{
  freelist_impl_t* freelist_impl;
  block_t* block;
  size_t user_size;

  if (impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return 0;
  }

  freelist_impl = (freelist_impl_t*) impl;

  if (ptr == NULL)
  {
    return 0;
  }

  block = block_from_payload(ptr);

  if (block->magic != BLOCK_MAGIC(block))
  {
    LOG_ERR("invalid magic in block");
    return 0;
  }

  if (block->is_free)
  {
    LOG_ERR("block already free");
    return 0;
  }

  user_size = block->user_size;

  forward_coalesce(freelist_impl, block);
  block = backward_coalesce(freelist_impl, block);

  block->is_free = true;
  list_push_front(freelist_impl, block);
  return user_size;
}

static size_t freelist_bytes_mapped(const void* impl)
{
  if (impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return 0;
  }

  return ((const freelist_impl_t*) impl)->arena_size;
}

const mem_backend_api_t* backend_get_freelist_api(void)
{
  static const mem_backend_api_t api = {
      .create = &freelist_create,
      .destroy = &freelist_destroy,
      .alloc = &freelist_alloc,
      .free = &freelist_free,
      .get_bytes_mapped = &freelist_bytes_mapped,
  };

  return &api;
}
