/**
 * File: mmap_backend.c
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief mmap-per-allocation backend (the wasteful baseline). Every alloc is a
 *        fresh anonymous mmap of a hidden header + payload, page-rounded; every
 *        free munmaps it. No free list, no reuse — the reference the free-list
 *        backend is measured against.
 *
 * One allocation (its own mmap):
 *
 *   mmap base
 *   |
 *   v
 *   +----------------+-------------------------------+
 *   | header_t       |   payload (user bytes)        |   (page-rounded)
 *   +----------------+-------------------------------+
 *   |<-HEADER_SIZE-->|
 *                    ^ returned to caller (MEM_ALIGN-aligned)
 *
 * free() recovers the header by subtracting HEADER_SIZE from the user pointer.
 */

#include "backend.h"
#include "log.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ------------------------------------------------------------------------------------------------
// Types & constants
// ------------------------------------------------------------------------------------------------

/** @brief Sentinel stored in each block's header to catch foreign/corrupt frees. */
#define MAGIC 0x12345678u

/** @brief Hidden metadata placed before the returned pointer, in each mapping. */
typedef struct
{
  size_t user_size;   ///< bytes the caller requested (returned by free())
  size_t mapped_size; ///< total bytes mmap'd (header + payload, page-rounded)
  uint32_t magic;     ///< MAGIC sentinel
} header_t;

/** @brief Header size, rounded up so the payload after it stays max-aligned. */
#define HEADER_SIZE MEM_ALIGN_UP(sizeof(header_t), MEM_ALIGN)
_Static_assert(HEADER_SIZE % MEM_ALIGN == 0, "user pointer must be max-aligned");

/** @brief Per-allocator state: just the running mapped-bytes counter. */
typedef struct
{
  size_t bytes_mapped; ///< total bytes currently held from the OS
  size_t live_allocations;
  size_t bytes_requested;
} mmap_impl_t;

// ------------------------------------------------------------------------------------------------
// Backend API
// ------------------------------------------------------------------------------------------------

/**
 * @brief Create the backend: mmap one page to hold the impl.
 * @param id unused (this backend has no variants).
 * @return opaque impl pointer, or NULL on failure.
 */
static void* mmap_create(mem_backend_id_t id)
{
  (void) id;

  size_t page_size = os_get_page_size();
  mmap_impl_t* impl = os_mmap(page_size);

  if (impl == NULL)
  {
    LOG_SYS_ERR("mmap failed");
    return NULL;
  }

  return impl;
}

/** @brief Destroy the backend: unmap the impl page. */
static void mmap_destroy(void* impl)
{
  os_unmap(impl, sizeof(mmap_impl_t));
}

/**
 * @brief Allocate: mmap a fresh (header + payload) region, page-rounded, and
 *        return the pointer just past the hidden header.
 *
 * @param impl the backend.
 * @param size bytes requested (0 returns NULL).
 * @return MEM_ALIGN-aligned user pointer, or NULL on failure.
 */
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
  mmap_impl->bytes_requested += size;
  mmap_impl->live_allocations++;

  return (uint8_t*) ptr + HEADER_SIZE;
}

/**
 * @brief Free: recover the header, validate its magic, and munmap the region.
 *
 * @param impl the backend.
 * @param ptr  a pointer from mmap_alloc (NULL / bad magic returns 0).
 * @return the freed user size, or 0 if invalid.
 */
static void mmap_free(void* impl, void* ptr)
{
  header_t* h;
  mmap_impl_t* mmap_impl = (mmap_impl_t*) impl;
  size_t user_size;

  if (!mmap_impl)
  {
    LOG_ERR("mmap_impl is NULL");
    return;
  }

  if (!ptr)
  {
    LOG_ERR("given ptr is NULL");
    return;
  }

  h = (header_t*) ((uint8_t*) ptr - HEADER_SIZE);

  if (h->magic != MAGIC)
  {
    LOG_ERR("MAGIC doesnt match. Given 0x%08x, expected: 0x%08x", h->magic, MAGIC);
    return;
  }

  user_size = h->user_size;
  mmap_impl->bytes_mapped -= h->mapped_size;
  mmap_impl->bytes_requested -= user_size;
  mmap_impl->live_allocations--;
  os_unmap(h, h->mapped_size);
}

/**
 * @brief Fill a stats snapshot. This backend has no free list, so only
 *        bytes_mapped is meaningful; the free-list fields stay 0.
 */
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

  *out_stats = (backend_stats_t){0};
  out_stats->ext_frag_applicable = false; /* one mmap per allocation, no free-list spans */
  out_stats->bytes_mapped = out_stats->bytes_in_use = mmap_impl->bytes_mapped;
  out_stats->bytes_requested = mmap_impl->bytes_requested;
  out_stats->live_allocations = mmap_impl->live_allocations;
}

/** @brief O(1) bytes currently held from the OS. */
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

/** @brief Return this backend's vtable (static, immutable). */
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
