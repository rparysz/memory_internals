# The Allocators

The Phase A allocator is one `mem_` C API (`include/mem/allocator.h`) with
several interchangeable backends selected at `mem_create(id)`. Each backend is a
different classic strategy, implemented from scratch in C. This file describes
each one *briefly* — the model and where it sits in the real-world lineage. The
head-to-head numbers are in [fragmentation.md](fragmentation.md) (space + single-
thread speed) and [scaling.md](scaling.md) (concurrency). The comparison tables
in the top-level [README](../README.md) summarize both.

All backends share one invariant worth stating up front: **only `TCACHE` is
thread-safe**. Every other backend is single-thread-use by design — the caller
serializes access. This is deliberate (the lock belongs in exactly one place),
and the contract is documented on `mem_create`.

## The backends

### `MMAP` — one `mmap` per allocation

The baseline, and the waste benchmark. Every `mem_alloc` is its own
page-rounded `mmap`. Every `mem_free` is a `munmap`. Mapping one byte costs a
whole 4 KiB page. It exists to make the cost of *not* managing memory visible —
everything else is an argument against doing this.
*Source: `src/allocator/mmap_backend.c`.*

### `FREELIST` — arena + coalescing free list, four placement policies

One big arena carved with **boundary tags** (a size/used header *and* a footer on
each block) so a freed block can find its physical neighbors and **coalesce** with
them in O(1). The free list is a safe-linked doubly-linked list. One backend,
four runtime policies — **first-fit, best-fit, worst-fit, next-fit** — which is the
textbook setup for reproducing the OSTEP fragmentation experiment. This is the
`malloc`-family model (CS:APP §9.9).
*Source: `src/allocator/freelist_backend.c`.*

### `BUDDY` — power-of-two orders, XOR buddy

Blocks are rounded up to a power of two ("order"). Each order has its own free
list. Freeing computes the buddy's address by **XOR** (`offset ^ size`) and merges
the pair if the buddy is also free, recursively. This is the **Linux page
allocator** strategy (not glibc's `malloc`). It has the highest internal
fragmentation of the family — the pow2 rounding, not the header, dominates its
waste.
*Source: `src/allocator/buddy_backend.c`.*

### `SLAB` — fixed size classes, O(1), no split/coalesce

Memory is handed out in fixed 16-byte-spaced size classes. Each class keeps a
free list. Alloc is a pop, free is a push — both O(1), no splitting, no
coalescing, no scan. This is the Linux **SLUB** small-object model (Bonwick's
slab allocator). Lowest internal fragmentation and fastest single-thread path of
the lot. Its **per-slab free lists + out-of-band descriptors + per-class partial
lists** let fully-drained slabs be returned to the OS via `madvise(MADV_DONTNEED)`
— proven to drop RSS in [virtual_memory.md](virtual_memory.md).
*Source: `src/allocator/slab_backend.c`.*

### `SLAB_HUGE` / `SLAB_HUGETLB` — the same slab, on 2 MiB pages

Identical to `SLAB` except the arena is backed by 2 MiB pages instead of 4 KiB:
`SLAB_HUGE` via **transparent huge pages** (THP, best-effort), `SLAB_HUGETLB` via
**explicit hugetlb** (reserved pool, guaranteed or fails). Added to prove the
allocator can be huge-page-backed and confirm it from inside with the Phase B
inspector. See [tlb_hugepages.md](tlb_hugepages.md).
*Source: `src/allocator/slab_backend.c` (arena `mmap` branches on the id).*

### `TCACHE` — per-thread caches over a locked central pool

The only concurrent backend, and the project's centerpiece. Each thread has a
thread-local cache that takes no lock. Misses batch-refill from (and overflows
batch-flush to) a mutex-protected **central pool**. The central pool *is* the
SLUB slab design reused verbatim, so tcache inherits reclamation too. This is the
**tcmalloc / jemalloc** model, with Bonwick & Adams "magazine" hysteresis
(fill-to-2N / drain-1N) as the anti-thrash dead band. Its scaling story is the
headline result — see [scaling.md](scaling.md).
*Source: `src/allocator/tcache_backend.c`.*

## Shared mechanisms

A few techniques cut across the backends:

- **Boundary tags** (freelist) — header + footer per block, so `free()` can reach
  both physical neighbors for O(1) coalescing (OSTEP / CS:APP).
- **Safe-linking** — free-list `next` pointers are stored XORed with a shift of
  their own address (`ptr ^ (addr >> 12)`), so a heap overflow can't trivially
  forge a link. Borrowed from modern glibc.
- **Header shrink (glibc fd-in-chunk trick)** — a *free* block's payload is unused,
  so the free-list link lives *there*, not in the header. The header then holds
  only what a *live* block needs. Applied across all four free-list backends.
  It cut slab/tcache internal fragmentation ~37% (see [fragmentation.md](fragmentation.md)).
- **Out-of-band descriptors (SLUB)** — slab metadata lives in a side array indexed
  by `virt_to_page`-style address arithmetic, not inline with the data, so a full
  slab of objects has zero interleaved bookkeeping.
- **Per-thread sharded stats** — every backend self-accounts. The orchestrator is a
  pure aggregator with no hot shared counter. This is what finally let tcache
  scale (see [scaling.md](scaling.md)).

## Design references

- tcmalloc / jemalloc — per-thread cache + batched central transfer + sharded stats.
- Bonwick, "The Slab Allocator" (USENIX 1994) — the size-class base layer.
- Bonwick & Adams, "Magazines and Vmem" (USENIX 2001) — the hysteresis dead band.
- glibc `malloc` — the contrast (singleton, fastbins, 7-entry tcache, no batch/hysteresis).
- CS:APP §9.9 (allocators). OSTEP ch. 17 (free-space management).
