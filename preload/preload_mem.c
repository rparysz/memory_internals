/**
 * File: preload_mem.c
 * Author: Rafal Parysz
 * Date: Thu 17 Dec 2026
 *
 * @brief LD_PRELOAD shim that replaces libc's malloc/free with this project's allocator to
 *        demonstrate symbol interposition; built as libpreload_mem.so and active, per-process
 *        only, when preloaded (LD_PRELOAD=./libpreload_mem.so <program>). It is a scoped demo,
 *        not a hardened malloc: requests that fit go to the small-object tcache, and everything
 *        larger (including libc's own buffers) falls back to a direct mmap. Each allocation keeps
 *        a 16-byte {size, source} header just below the returned pointer, so free() knows how to
 *        release it and the pointer stays 16-byte aligned. The one global tcache is built once via
 *        pthread_once, whose malloc-free init cannot recurse back into this malloc().
 */

#define _GNU_SOURCE

#include "mem/allocator.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// ------------------------------------------------------------------------------------------------
// Allocation header and size routing
// ------------------------------------------------------------------------------------------------

/** @brief Where a block came from, recorded in its header so free() knows how to release it. */
enum
{
  SRC_TCACHE = 1, ///< served by the project allocator (fits a tcache size class)
  SRC_MMAP = 2    ///< served by a direct mmap (too large for tcache, or libc-internal buffers)
};

/** @brief Largest request tcache can serve (its biggest size class); above this we mmap. */
#define MAX_SMALL 512

/**
 * @brief Per-allocation header placed immediately BELOW the pointer returned to the caller.
 *        Its 16-byte size is deliberate: it keeps the returned pointer (raw + HDR_SIZE) aligned
 *        to max_align_t (16 on x86-64), which malloc() must guarantee.
 */
typedef struct
{
  size_t size;     ///< caller's requested size (used by free/realloc; drives the munmap length)
  uint32_t source; ///< SRC_TCACHE or SRC_MMAP -- how to release this block
  uint32_t pad;    ///< unused; pads the header to 16 B so the user pointer stays 16-aligned
} hdr_t;

/** @brief Header size and the offset from the raw block to the user pointer. */
#define HDR_SIZE sizeof(hdr_t)

// ------------------------------------------------------------------------------------------------
// Global allocator (lazy, thread-safe)
// ------------------------------------------------------------------------------------------------

static mem_allocator_t* g_alloc;                  ///< the one process-wide allocator
static pthread_once_t g_once = PTHREAD_ONCE_INIT; ///< guards g_alloc's one-time creation
static atomic_size_t g_malloc, g_free, g_tcache, g_mmap; ///< call counters for the exit report (atomic: many threads)
static __thread int g_in_alloc; ///< reentrancy guard (per-thread): nonzero while inside the tcache path
static int g_report_fd = -1;    ///< dup of stderr, taken at load, for the exit report (survives the program closing fd 2)

/** @brief One-time initializer run by pthread_once: build the global tcache allocator. */
static void init_alloc(void)
{
  g_alloc = mem_create(MEM_BACKEND_ID_TCACHE);
}

/**
 * @brief Lazily get the global allocator, creating it on first use.
 * @note  pthread_once makes this safe + idempotent under concurrent first calls. Init is
 *        malloc-free (tcache_create uses os_mmap), so it cannot recurse back into malloc().
 * @return the global allocator.
 */
static mem_allocator_t* A(void)
{
  pthread_once(&g_once, init_alloc);
  return g_alloc;
}

/**
 * @brief Load-time init: dup stderr into g_report_fd so the exit report has a valid fd even if the
 *        host program closes fd 2 on the way out (e.g. coreutils' atexit(close_stdout), which runs
 *        BEFORE this library's destructor). The dup keeps the underlying file open past that close.
 */
__attribute__((constructor)) static void preload_init(void)
{
  g_report_fd = dup(STDERR_FILENO);
}

/**
 * @brief Exit-time report: print the allocation counters (total malloc/free + the tcache-vs-mmap
 *        split) to the dup'd stderr. Uses snprintf + write (no stdio, no malloc), so it is safe
 *        during libc teardown and cannot recurse back into this malloc().
 */
__attribute__((destructor)) static void preload_report(void)
{
  char buf[160];
  int n = snprintf(buf,
                   sizeof(buf),
                   "[preload_mem] malloc=%zu, free=%zu (tcache=%zu, mmap=%zu)\n",
                   atomic_load(&g_malloc),
                   atomic_load(&g_free),
                   atomic_load(&g_tcache),
                   atomic_load(&g_mmap));

  int fd = (g_report_fd >= 0) ? g_report_fd : STDERR_FILENO;

  if (n > 0)
  {
    (void) write(fd, buf, (size_t) n);
  }
}

// ------------------------------------------------------------------------------------------------
// OS fallback for allocations tcache cannot serve
// ------------------------------------------------------------------------------------------------

/** @brief Round @p n up to a whole page (munmap/mmap operate in page units). */
static size_t page_round(size_t n)
{
  size_t ps = (size_t) sysconf(_SC_PAGESIZE);
  return (n + ps - 1) & ~(ps - 1);
}

/**
 * @brief Map @p total bytes (rounded up to a page) straight from the kernel -- the large-object
 *        fallback for requests tcache can't serve.
 * @param total header + payload bytes to back.
 * @return the mapping, or NULL on failure.
 */
static void* raw_mmap(size_t total)
{
  void* p = mmap(NULL, page_round(total), PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}

// ------------------------------------------------------------------------------------------------
// Interposed libc entry points
// ------------------------------------------------------------------------------------------------

/**
 * @brief Interposed malloc: allocate @p n usable bytes. Reserves HDR_SIZE extra for the header,
 *        serves it from tcache when it fits a size class, else from a direct mmap, then stamps
 *        the header and returns the pointer just past it.
 * @param n requested payload bytes.
 * @return a 16-byte-aligned pointer to @p n bytes, or NULL on failure.
 * @note Guards (a) the n+HDR_SIZE addition against overflow, and (b) REENTRANCY: a nested allocation
 *       (glibc TSD setup calls calloc from inside mem_alloc) sees g_in_alloc set and skips tcache +
 *       A(), going straight to mmap -- otherwise it would re-lock the tcache mutex / re-enter
 *       pthread_once and deadlock.
 */
void* malloc(size_t n)
{
  size_t total;
  void* raw = NULL;
  uint32_t src;

  if (n > SIZE_MAX - HDR_SIZE)
  {
    return NULL;
  }

  total = n + HDR_SIZE;

  if (!g_in_alloc && total <= MAX_SMALL)
  {
    g_in_alloc = 1;
    raw = mem_alloc(A(), total);
    g_in_alloc = 0;

    if (raw != NULL)
    {
      src = SRC_TCACHE;
    }
  }

  if (raw == NULL)
  {
    raw = raw_mmap(total);

    if (raw == NULL)
    {
      return NULL;
    }

    src = SRC_MMAP;
  }

  // Stamp the header at the base of the block; hand the caller the memory just past it.
  hdr_t* h = raw;
  h->size = n;
  h->source = src;

  atomic_fetch_add(&g_malloc, 1);
  atomic_fetch_add(src == SRC_TCACHE ? &g_tcache : &g_mmap, 1);
  return (char*) raw + HDR_SIZE;
}

/**
 * @brief Interposed free: release a block from this allocator's malloc(). NULL is a no-op.
 * @param p a pointer previously returned by malloc()/calloc()/realloc() here.
 * @note  Recovers the header just below @p p and routes by source. The raw block passed back to
 *        the releaser is @c h (the header address = the pointer tcache/mmap originally returned),
 *        not @p p. The munmap length is recomputed deterministically from the stored size, the
 *        same page_round() that sized the original mapping.
 */
void free(void* p)
{
  if (!p)
  {
    return;
  }

  hdr_t* h = (hdr_t*) ((uint8_t*) p - HDR_SIZE);
  if (h->source == SRC_TCACHE)
  {
    mem_free(A(), h);
  }
  else
  {
    munmap(h, page_round(h->size + HDR_SIZE));
  }

  atomic_fetch_add(&g_free, 1);
}

/**
 * @brief Interposed calloc: allocate zeroed space for @p nmemb elements of @p size bytes each.
 * @param nmemb element count.
 * @param size  bytes per element.
 * @return zeroed, 16-byte-aligned memory, or NULL on failure or if nmemb*size overflows.
 * @note The two separate args let us reject an overflowing nmemb*size (__builtin_mul_overflow)
 *       before allocating; malloc() does not guarantee zeroed memory, so we memset here.
 * @warning The file MUST be built with -fno-builtin: otherwise the compiler rewrites the
 *          malloc()+memset(0) idiom below back into a call to calloc() -> infinite self-recursion.
 */
void* calloc(size_t nmemb, size_t size)
{
  size_t total;
  if (__builtin_mul_overflow(nmemb, size, &total))
  {
    return NULL;
  }

  void* p = malloc(total);

  if (p)
  {
    memset(p, 0, total);
  }

  return p;
}

/**
 * @brief Interposed realloc: resize @p p to @p n bytes, preserving min(old, n) of its contents.
 * @param p previous allocation (NULL behaves like malloc).
 * @param n new size (0 frees @p p and returns NULL).
 * @return the resized block, or NULL on failure -- in which case @p p is left intact and valid.
 * @note Simple allocate-copy-free: the old size comes from the header, and on malloc failure the
 *       old block is deliberately NOT freed (required by the realloc contract).
 */
void* realloc(void* p, size_t n)
{
  if (p == NULL)
  {
    return malloc(n);
  }

  if (n == 0)
  {
    free(p);
    return NULL;
  }

  hdr_t* h = (hdr_t*) ((uint8_t*) p - HDR_SIZE);
  size_t old = h->size;

  void* np = malloc(n);
  if (np == NULL)
  {
    return NULL;
  }

  memcpy(np, p, old < n ? old : n);
  free(p);
  return np;
}
