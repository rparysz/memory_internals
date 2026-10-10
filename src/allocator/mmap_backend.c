/**
 *
 * File: backend.h
 *
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief Interface for backend
 */

#include "backend.h"
#include "log.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAGIC 0x12345678u

typedef struct
{
  size_t user_size;
  size_t mapped_size;
  uint32_t magic;
} header_t;

#define HEADER_SIZE MEM_ALIGN_UP(sizeof(header_t), MEM_ALIGN)
_Static_assert(HEADER_SIZE % MEM_ALIGN == 0, "user pointer must be max-aligned");

typedef struct
{
  size_t bytes_mapped;
} mmap_impl_t;

static void* mmap_create(void)
{
  size_t page_size = os_get_page_size();
  mmap_impl_t* impl = os_mmap(page_size);

  if (impl == NULL)
  {
    LOG_SYS_ERR("mmap failed");
    return NULL;
  }

  return impl;
}

static void mmap_destroy(void* impl)
{
  os_unmap(impl, sizeof(mmap_impl_t));
}

static void* mmap_alloc(void* impl, size_t size)
{
  size_t mmap_size, page_size;
  void* ptr;
  header_t* h;
  mmap_impl_t* mmap_impl = (mmap_impl_t*) impl;

  if (size == 0)
  {
    return NULL;
  }

  if (!mmap_impl)
  {
    LOG_ERR("void is NULL");
    return NULL;
  }

  page_size = os_get_page_size();
  mmap_size = MEM_ALIGN_UP(size + HEADER_SIZE, page_size);
  ptr = os_mmap(mmap_size);

  if (ptr == NULL)
  {
    LOG_SYS_ERR("mmap failed");
    return NULL;
  }

  h = (header_t*) ptr;
  h->user_size = size;
  h->mapped_size = mmap_size;
  h->magic = MAGIC;
  mmap_impl->bytes_mapped += mmap_size;

  return (uint8_t*) ptr + HEADER_SIZE;
}

static size_t mmap_free(void* impl, void* ptr)
{
  header_t* h;
  mmap_impl_t* mmap_impl = (mmap_impl_t*) impl;
  size_t user_size;

  if (!mmap_impl)
  {
    LOG_ERR("mmap_impl is NULL");
    return 0;
  }

  if (!ptr)
  {
    LOG_ERR("given ptr is NULL");
    return 0;
  }

  h = (header_t*) ((uint8_t*) ptr - HEADER_SIZE);

  if (h->magic != MAGIC)
  {
    LOG_ERR("MAGIC doesnt match. Given 0x%08x, expected: 0x%08x", h->magic, MAGIC);
    return 0;
  }

  user_size = h->user_size;
  mmap_impl->bytes_mapped -= h->mapped_size;
  os_unmap(h, h->mapped_size);

  return user_size;
}

static void mmap_get_stats(void* impl, backend_stats_t* out_stats)
{
  mmap_impl_t* mmap_impl = (mmap_impl_t*) impl;

  if (!mmap_impl)
  {
    LOG_ERR("mmap_impl is NULL");
    return;
  }

  if (!out_stats)
  {
    LOG_ERR("out_stats is NULL");
    return;
  }

  out_stats->bytes_mapped = mmap_impl->bytes_mapped;
}

static size_t mmap_bytes_mapped(const void* impl)
{
  mmap_impl_t* mmap_impl = (mmap_impl_t*) impl;

  if (!impl)
  {
    LOG_ERR("impl is NULL");
    return 0;
  }

  return mmap_impl->bytes_mapped;
}

const mem_backend_api_t* backend_get_mmap_api(void)
{
  static const mem_backend_api_t api = {
      .create = &mmap_create,
      .destroy = &mmap_destroy,
      .alloc = &mmap_alloc,
      .free = &mmap_free,
      .get_stats = &mmap_get_stats,
      .get_bytes_mapped = &mmap_bytes_mapped,
  };

  return &api;
}
