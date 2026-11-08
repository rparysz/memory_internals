/**
 *
 * File: tcache_backend.c
 *
 * Author: Rafal Parysz
 * Date: Wed 04 Nov 2026
 *
 * @brief Implementation of tcache_backend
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

#define BATCH_SIZE 32u
#define CACHE_CAP (2u * BATCH_SIZE)

_Static_assert(CLASS_SPACING % MEM_ALIGN == 0, "class spacing must keep slab blocks aligned");

typedef struct block
{
  struct block* next;
  size_t user_size;
  uint32_t magic;
  uint8_t class_idx;
  bool is_free;
} block_t;

typedef struct
{
  uint8_t* arena_base;
  uint8_t* bump;
  block_t* central_free_list[NUM_CLASSES];
  pthread_mutex_t lock;
  size_t bytes_in_use;
} tcache_impl_t;

/** @brief Per-block header size, rounded up so the payload after it stays MEM_ALIGN-aligned. */
#define BLOCK_HEADER_SIZE MEM_ALIGN_UP(sizeof(block_t), MEM_ALIGN)

static _Thread_local block_t* s_thread_list[NUM_CLASSES];
static _Thread_local size_t s_thread_count[NUM_CLASSES];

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

/** @brief One-past-the-end of the arena (derived: arena_base + tcache_ARENA_SIZE). */
static inline uint8_t* get_arena_end(tcache_impl_t* impl)
{
  return impl->arena_base + TCACHE_ARENA_SIZE;
}

static void central_push(tcache_impl_t* impl, uint8_t class_idx, block_t* b)
{
  set_next(b, impl->central_free_list[class_idx]);
  impl->central_free_list[class_idx] = b;
}

static block_t* central_pop(tcache_impl_t* impl, uint8_t class_idx)
{
  block_t* b = impl->central_free_list[class_idx];

  if (!b)
  {
    return NULL;
  }

  impl->central_free_list[class_idx] = get_next(b);
  return b;
}

static void thread_push(uint8_t class_idx, block_t* b)
{
  set_next(b, s_thread_list[class_idx]);
  s_thread_list[class_idx] = b;
  s_thread_count[class_idx]++;
}

static block_t* thread_pop(uint8_t class_idx)
{
  block_t* b = s_thread_list[class_idx];

  if (!b)
  {
    return NULL;
  }

  s_thread_list[class_idx] = get_next(b);
  s_thread_count[class_idx]--;
  return b;
}

static block_t* refill_class(tcache_impl_t* impl, uint8_t class_idx)
{
  block_t *b, *first;
  uint8_t *base, *arena_end = get_arena_end(impl);
  size_t block_size = block_size_for_class(class_idx);
  size_t remaining = (size_t) (arena_end - impl->bump);
  size_t chunk, block_cnt, i;

  if (remaining < block_size)
  {
    return NULL;
  }

  chunk = remaining < SLAB_SIZE ? remaining : SLAB_SIZE;
  block_cnt = chunk / block_size;
  base = impl->bump;
  impl->bump += block_cnt * block_size;

  for (i = 1; i < block_cnt; i++)
  {
    b = (block_t*) (base + (i * block_size));
    b->magic = BLOCK_MAGIC(b);
    b->class_idx = class_idx;
    b->is_free = true;
    central_push(impl, class_idx, b);
  }

  first = (block_t*) base;
  first->magic = BLOCK_MAGIC(first);
  first->class_idx = class_idx;
  first->is_free = true;

  return first;
}

static size_t refill_from_central(tcache_impl_t* impl, uint8_t class_idx)
{
  size_t moved;
  block_t* b;

  pthread_mutex_lock(&impl->lock);

  for (moved = 0; moved < BATCH_SIZE; moved++)
  {
    b = central_pop(impl, class_idx);

    if (!b)
    {
      b = refill_class(impl, class_idx);

      if (!b)
      {
        break;
      }
    }

    thread_push(class_idx, b);
  }

  pthread_mutex_unlock(&impl->lock);
  return moved;
}

static void flush_to_central(tcache_impl_t* impl, uint8_t class_idx)
{
  size_t i;
  block_t* b;
  pthread_mutex_lock(&impl->lock);

  for (i = 0; i < BATCH_SIZE; i++)
  {
    b = thread_pop(class_idx);

    if (!b)
    {
      break;
    }

    central_push(impl, class_idx, b);
  }

  pthread_mutex_unlock(&impl->lock);
}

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

  return impl;
}

static void tcache_destroy(void* impl)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;

  if (!tcache_impl)
  {
    LOG_ERR("Given impl is NULL");
    return;
  }

  pthread_mutex_destroy(&tcache_impl->lock);
  os_unmap(tcache_impl->arena_base, TCACHE_ARENA_SIZE);
  os_unmap(tcache_impl, sizeof(tcache_impl_t));
  memset(s_thread_list, 0, sizeof(s_thread_list));
  memset(s_thread_count, 0, sizeof(s_thread_count));
}

static void* tcache_alloc(void* impl, size_t size)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;
  block_t* b;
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

  b = thread_pop(class_idx);

  if (!b)
  {
    refill_from_central(tcache_impl, class_idx);
    b = thread_pop(class_idx);

    if (!b)
    {
      return NULL;
    }
  }

  b->user_size = size;
  b->is_free = false;
  tcache_impl->bytes_in_use += block_size_for_class(class_idx);

  return payload_of(b);
}

static size_t tcache_free(void* impl, void* ptr)
{
  tcache_impl_t* tache_impl = (tcache_impl_t*) impl;
  block_t* block;
  size_t user_size;
  uint8_t class_idx;

  if (!tache_impl)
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

  class_idx = block->class_idx;
  user_size = block->user_size;
  block->is_free = true;
  tache_impl->bytes_in_use -= block_size_for_class(class_idx);

  thread_push(class_idx, block);

  if (s_thread_count[class_idx] > CACHE_CAP)
  {
    flush_to_central(tache_impl, class_idx);
  }

  return user_size;
}

static void tcache_get_stats(void* impl, backend_stats_t* out_stats)
{
  tcache_impl_t* tcache_impl = (tcache_impl_t*) impl;
  block_t* block;
  size_t payload, uncarved;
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

  out_stats->bytes_mapped = TCACHE_ARENA_SIZE + sizeof(tcache_impl_t);
  out_stats->bytes_in_use = tcache_impl->bytes_in_use;

  for (class_idx = 0; class_idx < NUM_CLASSES; class_idx++)
  {
    payload = payload_size_for_class(class_idx);

    for (block = tcache_impl->central_free_list[class_idx]; block; block = get_next(block))
    {
      out_stats->free_blocks++;
      out_stats->total_free += payload;

      if (payload > out_stats->largest_free)
      {
        out_stats->largest_free = payload;
      }
    }

    for (block = s_thread_list[class_idx]; block; block = get_next(block))
    {
      out_stats->free_blocks++;
      out_stats->total_free += payload;

      if (payload > out_stats->largest_free)
      {
        out_stats->largest_free = payload;
      }
    }
  }

  uncarved = (size_t) (get_arena_end(tcache_impl) - tcache_impl->bump);
  out_stats->total_free += uncarved;

  if (uncarved > out_stats->largest_free)
  {
    out_stats->largest_free = uncarved;
  }
}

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
