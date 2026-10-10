/**
 *
 * File: backend.h
 *
 * Author: Rafal Parysz
 * Date: Mon 28 Sep 2026
 *
 * @brief Interface for backend
 */

#ifndef BACKEND_H
#define BACKEND_H

#include <stdalign.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define MEM_ALIGN alignof(max_align_t)
#define MEM_ALIGN_UP(x, a) (((x) + (a) - 1) & ~((a) - 1))

typedef struct
{
  size_t bytes_mapped;
  size_t free_blocks;
  size_t largest_free;
  size_t total_free;
} backend_stats_t;

typedef struct
{
  void* (*create)(void);
  void (*destroy)(void* impl);
  void* (*alloc)(void* impl, size_t size);
  size_t (*free)(void* impl, void* ptr);
  size_t (*get_bytes_mapped)(const void*);
  void (*get_stats)(void* impl, backend_stats_t* out);
} mem_backend_api_t;

const mem_backend_api_t* backend_get_mmap_api(void);
const mem_backend_api_t* backend_get_freelist_api(void);

static inline size_t os_get_page_size(void)
{
  return (size_t) sysconf(_SC_PAGESIZE);
}

static inline void* os_mmap(size_t size)
{
  void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  return (p == MAP_FAILED) ? NULL : p;
}

static inline void os_unmap(void* p, size_t size)
{
  if (p)
  {
    munmap(p, size);
  }
}

#endif /* BACKEND_H */
