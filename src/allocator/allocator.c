/**
 *
 * File: allocator.c
 *
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief Implementation of allocator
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

struct mem_allocator_t
{
  const mem_backend_api_t* backend_api;
  void* impl;
  size_t mem_allocations;
  size_t bytes_allocated;
};

typedef struct allocator_free_slot
{
  struct allocator_free_slot* next;
} allocator_free_slot_t;

#define SLOT_AT(ptr) ((allocator_free_slot_t*) (ptr))
#define ALLOCATOR_HANDLE_ALIGN _Alignof(mem_allocator_t)
#define ALLOCATOR_HANDLE_SIZE ((sizeof(mem_allocator_t) + ALLOCATOR_HANDLE_ALIGN - 1) & ~(ALLOCATOR_HANDLE_ALIGN - 1))
_Static_assert(ALLOCATOR_HANDLE_SIZE >= sizeof(allocator_free_slot_t), "ALLOCATOR_HANDLE_SIZE is too small");

typedef struct
{
  void* page;
  allocator_free_slot_t* free_head;
} allocator_pool_t;

static allocator_pool_t g_allocator_pool = {0};

static const mem_backend_api_t* get_backend_for(const mem_backend_id_t id)
{
  switch (id)
  {
    case MEM_BACKEND_ID_MMAP:
      return backend_get_mmap_api();
    case MEM_BACKEND_ID_FREELIST_BESTFIT:
    case MEM_BACKEND_ID_FREELIST_WORSTFIT:
    case MEM_BACKEND_ID_FREELIST_FIRSTFIT:
      return backend_get_freelist_api();
  }

  return NULL;
}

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

  for (p = base; p < last; p += ALLOCATOR_HANDLE_SIZE)
  {
    SLOT_AT(p)->next = SLOT_AT(p + ALLOCATOR_HANDLE_SIZE);
  }

  SLOT_AT(p)->next = NULL;
  g_allocator_pool.free_head = (allocator_free_slot_t*) base;

  return true;
}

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

static void free_handle(mem_allocator_t* a)
{
  allocator_free_slot_t* s = (allocator_free_slot_t*) a;
  s->next = g_allocator_pool.free_head;
  g_allocator_pool.free_head = s;
}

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
  a->mem_allocations = a->bytes_allocated = 0;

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
    LOG_ERR("Backend failed to allocate");
    return NULL;
  }

  a->mem_allocations++;
  a->bytes_allocated += size;

  return p;
}

void mem_free(mem_allocator_t* a, void* ptr)
{
  size_t n;

  if (a == NULL)
  {
    LOG_ERR("Given allocator handle is NULL");
    return;
  }

  n = a->backend_api->free(a->impl, ptr);

  if (n > 0)
  {
    a->mem_allocations--;
    a->bytes_allocated -= n;
  }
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
  out_stats->live_allocations = a->mem_allocations;
  out_stats->bytes_mapped = bs.bytes_mapped;
  out_stats->free_blocks = bs.free_blocks;
  out_stats->largest_free = bs.largest_free;
  out_stats->total_free = bs.total_free;
}

size_t mem_live_allocations(const mem_allocator_t* a)
{
  if (a == NULL)
  {
    LOG_ERR("Given allocator handle is NULL");
    return 0;
  }

  return a->mem_allocations;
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
