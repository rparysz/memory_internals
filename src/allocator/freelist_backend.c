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

static footer_t* get_own_footer(block_t* block)
{
  return (footer_t*) ((char*) block + block->size - FOOTER_SIZE);
}

static footer_t* get_prev_footer(block_t* block)
{
  return (footer_t*) ((char*) block - FOOTER_SIZE);
}

static void list_unlink(freelist_impl_t* fl, block_t* b)
{
  block_t* bnext = protect_ptr(&b->next, b->next);
  block_t* bprev = protect_ptr(&b->prev, b->prev);

  if (bprev)
  {
    bprev->next = protect_ptr(&bprev->next, bnext);
  }
  else
  {
    fl->free_head = bnext;
  }

  if (bnext)
  {
    bnext->prev = protect_ptr(&bnext->prev, bprev);
  }
}

static void update_block_size(block_t* block, size_t size)
{
  block->size = size;
  get_own_footer(block)->size = size;
}

static void* freelist_create(void)
{
  block_t* first_block;
  freelist_impl_t* impl;
  char* raw_bytes = os_mmap(FREE_LIST_ARENA_SIZE);

  if (raw_bytes == NULL)
  {
    return NULL;
  }

  first_block = (block_t*) (raw_bytes + IMPL_SIZE);
  update_block_size(first_block, FREE_LIST_ARENA_SIZE - IMPL_SIZE);
  first_block->is_free = true;
  first_block->next = protect_ptr(&first_block->next, NULL);
  first_block->prev = protect_ptr(&first_block->prev, NULL);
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
  block_t *prev, *cur, *rem, *real_next;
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
  prev = NULL;
  cur = freelist_impl->free_head;

  // Align the size in case of split below so that the reminder block lands clearly aligmend.
  // If needed size weren't a multiple of MEM_ALIGN, the reminder block and its payload would land misaligned.
  // Rounding the requested size keeps needed_size a multiple of MEM_ALIGN, so every craved block stays on
  // aligned boundary.
  block_size_total = BLOCK_HEADER_SIZE + MEM_ALIGN_UP(size, MEM_ALIGN) + FOOTER_SIZE;

  // Find the first suitable block that can satisfy the needed size
  while (cur && cur->size < block_size_total)
  {
    prev = cur;
    cur = protect_ptr(&cur->next, cur->next);
  }

  // Arena exhausted
  if (cur == NULL)
  {
    return NULL;
  }

  // Minimum size needed for the reminder block
  rem_min_size = BLOCK_HEADER_SIZE + MEM_ALIGN + FOOTER_SIZE;

  // Reveal real next block
  real_next = protect_ptr(&cur->next, cur->next);

  // Split or take whole?
  // cur already fits. If the leftover after carving out block_total_size can
  // itself be a usable free block (own header + at least one minimum payload,
  // i.e. rem_min_size), split it off. Otherwise the leftover would be an
  // unusable piece, so hand out the whole block and accept the slack as
  // internal fragmentation.
  if (cur->size >= (block_size_total + rem_min_size))
  {
    // SPLIT. The remainder is carved from the tail of cur.
    rem = (block_t*) ((char*) cur + block_size_total); // remainder starts right after the used part
    update_block_size(rem, cur->size - block_size_total);
    rem->is_free = true;
    rem->next = protect_ptr(&rem->next, real_next); // remainder takes cur's place in the free list
    rem->prev = protect_ptr(&rem->prev, prev);
    rem->magic = BLOCK_MAGIC(rem);

    // cur now owns ONLY the used part. Must shrink it, or cur and rem would
    // both claim the tail bytes -> overlap/corruption.
    update_block_size(cur, block_size_total);

    if (prev)
    {
      prev->next = protect_ptr(&prev->next, rem);
    }
    else
    {
      freelist_impl->free_head = rem;
    }

    if (real_next)
    {
      real_next->prev = protect_ptr(&real_next->prev, rem);
    }
  }
  else
  {
    // NO SPLIT. Give the whole block away; cur->size stays unchanged, so the
    // slack rides with the allocation and is recovered intact on free. (Setting
    // cur->size to user_size_aligned here would orphan the slack bytes -> leaked
    // inside the arena forever.) Just unlink cur from the free list.
    if (prev)
    {
      prev->next = protect_ptr(&prev->next, real_next);
    }
    else
    {
      freelist_impl->free_head = real_next;
    }

    if (real_next)
    {
      real_next->prev = protect_ptr(&real_next->prev, prev);
    }
  }

  cur->is_free = false; // owned by the caller now
  cur->next = NULL;     // no longer a free-list node
  cur->user_size = size;
  cur->magic = BLOCK_MAGIC(cur);

  return (char*) cur + BLOCK_HEADER_SIZE; // payload, just past the header
}

static size_t freelist_free(void* impl, void* ptr)
{
  freelist_impl_t* freelist_impl;
  block_t *block, *next, *prevb;
  size_t user_size;
  char *arena_end, *arena_start;

  if (impl == NULL)
  {
    LOG_ERR("given impl is NULL");
    return 0;
  }

  if (ptr == NULL)
  {
    return 0;
  }

  block = (block_t*) ((char*) ptr - BLOCK_HEADER_SIZE);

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

  freelist_impl = (freelist_impl_t*) impl;
  arena_end = (char*) ((char*) freelist_impl + freelist_impl->arena_size);
  next = (block_t*) ((char*) block + block->size);

  if ((char*) next + BLOCK_HEADER_SIZE <= arena_end)
  {
    if (next->is_free)
    {
      list_unlink(freelist_impl, next);
      update_block_size(block, block->size + next->size);
    }
  }

  arena_start = (char*) freelist_impl + IMPL_SIZE;

  if ((char*) block > arena_start)
  {
    prevb = (block_t*) ((char*) block - get_prev_footer(block)->size);

    if (prevb->is_free)
    {
      list_unlink(freelist_impl, prevb);
      update_block_size(prevb, prevb->size + block->size);
      block = prevb;
    }
  }

  block->is_free = true;

  block->next = protect_ptr(&block->next, freelist_impl->free_head);
  block->prev = protect_ptr(&block->prev, NULL);

  if (freelist_impl->free_head != NULL)
  {
    freelist_impl->free_head->prev = protect_ptr(&freelist_impl->free_head->prev, block);
  }

  freelist_impl->free_head = block;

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
