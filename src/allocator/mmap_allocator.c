#include "mem/allocator.h"
#include <errno.h>
#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define MEM_ALIGIN alignof(max_align_t)
#define MAGIC 0x12345678u
#define LOG_ERR(fmt, ...) fprintf(stderr, "[mem] %s:%d: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__)
#define LOG_SYS_ERR(msg) fprintf(stderr, "[mem] %s:%d: %s: %s\n", __func__, __LINE__, (msg), strerror(errno))

typedef struct
{
  size_t size;
  uint32_t magic;
} header_t;

#define HEADER_SIZE ((sizeof(header_t) + MEM_ALIGIN - 1) & ~(MEM_ALIGIN - 1))
_Static_assert(HEADER_SIZE % MEM_ALIGIN == 0, "user pointer must be max-aligned");

struct mem_allocator
{
  size_t live_allocations;
  size_t bytes_mapped;
};

mem_allocator* mem_create(void)
{
  mem_allocator* handle = mmap(NULL, sizeof(mem_allocator), PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

  if (handle == MAP_FAILED)
  {
    LOG_SYS_ERR("mmap failed");
    return NULL;
  }

  return handle;
}

void mem_destroy(mem_allocator* a)
{
  if (!a)
  {
    LOG_ERR("mem_allocator is NULL");
    return;
  }

  munmap(a, sizeof(mem_allocator));
}

void* mem_alloc(mem_allocator* a, size_t size)
{
  size_t mmap_size;
  void* ptr;
  header_t* h;

  if (size == 0)
  {
    return NULL;
  }

  if (!a)
  {
    LOG_ERR("mem_allocator is NULL");
    return NULL;
  }

  mmap_size = size + sizeof(header_t);
  ptr = mmap(NULL, mmap_size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

  if (ptr == MAP_FAILED)
  {
    LOG_SYS_ERR("mmap failed");
    return NULL;
  }

  h = (header_t*) ptr;
  h->size = size;
  h->magic = MAGIC;

  a->bytes_mapped += mmap_size;
  a->live_allocations++;

  return (header_t*) ptr + 1;
}

void mem_free(mem_allocator* a, void* ptr)
{
  header_t* h;
  size_t munmap_size;

  if (!a)
  {
    LOG_ERR("mem_allocator is NULL");
    return;
  }

  if (!ptr)
  {
    LOG_ERR("given ptr is NULL");
    return;
  }

  if (a->live_allocations == 0)
  {

    LOG_ERR("live allocations is %zu", a->live_allocations);
    return;
  }

  h = (header_t*) ptr - 1;

  if (h->magic != MAGIC)
  {
    LOG_ERR("MAGIC doesnt match. Given 0x%08x, expected: 0x%08x", h->magic, MAGIC);
    return;
  }

  munmap_size = h->size + sizeof(header_t);

  munmap(h, munmap_size);
  a->bytes_mapped -= munmap_size;
  a->live_allocations--;
}

size_t mem_live_allocations(const mem_allocator* a)
{
  if (!a)
  {
    return 0;
  }

  return a->live_allocations;
}

size_t mem_bytes_mapped(const mem_allocator* a)
{
  if (!a)
  {
    return 0;
  }

  return a->bytes_mapped;
}
