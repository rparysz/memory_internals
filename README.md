# memory_internals

Building memory management from scratch on Linux, then observing and stressing
it — one address space seen three ways.

- **Phase A — Allocator (C).** A `malloc`/`free` built up in stages: an
  `mmap`-per-allocation baseline → arena + coalescing free list
  (first / best / worst / next fit) → buddy allocator → slab size classes →
  thread-local caches. Written in C behind one `mem_`-prefixed API. Tested and
  benchmarked from C++.
- **Phase B — Virtual Memory Inspector.** Walk `/proc/self/maps`, `/smaps`,
  `/pagemap` and `getrusage` to watch the allocator's mappings become physical
  pages — demand paging, resident vs virtual size, and reclamation — all
  in-process, the allocator and the inspector in one program.
- **Phase C — TLB & huge pages.** Back the allocator with 2 MiB pages, confirm it
  with the Phase B inspector, and measure the TLB-miss reduction on a
  pointer-chasing workload with `perf`.

**Reading this report**: start here for the overview, the hardware, and the
head-to-head tables, then follow the deep-dive links into
[`notes/`](notes/) for each investigation.

## Test hardware

| Component      | Specification |
|----------------|---------------|
| CPU            | Intel Core i5-8265U (Whiskey Lake, **Skylake** core), 4 cores / 8 threads |
| Clocks         | 1.6 GHz base / 3.9 GHz boost |
| Cache          | L1d 32 KB/core · L2 256 KB/core · L3 (LLC) 6 MB shared |
| TLB            | L1 dTLB: 64 entries for 4 KiB pages + 32 for 2 MiB · L2 STLB: 1536 shared entries |
| RAM            | DDR4, ~70–90 ns round-trip |
| OS / toolchain | Fedora 42 · C (allocator) + C++23 (tests/benches) · CMake + Ninja |

The **TLB** caches virtual→physical page translations. A miss triggers a page
walk. The small, fast **L1 dTLB** handles data accesses, and misses fall through
to the larger **L2 STLB** (second-level, shared by code and data). Its *reach* —
how much memory it can map before a miss — is 1536 × 4 KiB ≈ 6 MiB with ordinary
pages, or 1536 × 2 MiB ≈ 3 GiB with huge pages. That ~500× jump is what Phase C
exploits. Full geometry and the page-walk model are in
[notes/hardware_background.md](notes/hardware_background.md).

The **scaling sweep and the TLB sweep are pinned**: governor `performance`,
**turbo off** (~1.6 GHz), ASLR off. The single-thread and TLB-sweep runs bind the
process to one core. The multi-threaded scaling run instead lets its threads run
on all four physical cores, because scaling across cores is exactly what it
measures. Turbo-off numbers are higher than turbo-on ones but repeatable, and the
two can't be compared.

## The suite at a glance

| Phase | Investigation                                   | Headline                                                            |
|-------|-------------------------------------------------|---------------------------------------------------------------------|
| A     | [Allocator backends](notes/allocators.md)       | five classic allocators built in stages behind one `mem_` API       |
| A     | [Fragmentation & speed](notes/fragmentation.md) | worst-fit wastes the most space and is slowest, slab/tcache leanest |
| A     | [★ Scaling](notes/scaling.md)                   | throughput stays flat on 1–4 cores once stat counters go per-thread |
| B     | [VM inspector](notes/virtual_memory.md)         | watch pages fault in, then get reclaimed — in the same process      |
| C     | [TLB & huge pages](notes/tlb_hugepages.md)      | 2 MiB pages cut TLB-miss page-table walks by ~1100×                 |
| —     | [Interposition](notes/interposition.md)         | the tcache plugged in behind malloc (LD_PRELOAD) and std::pmr       |

## Comparison 1 — space & single-thread speed

Mixed 16–512 B workload, single-thread, pinned (turbo off). **No single
fragmentation number is fair across allocator families** (coalescing vs
size-class fragment differently), so read the frag columns as a backend against
itself, not as a ranking. The speed column, by contrast, is the same workload on
every backend and *is* directly comparable. Details and caveats in
[fragmentation.md](notes/fragmentation.md).

| Policy / backend | ext-frag | int-frag | speed (ns) |
|------------------|---------:|---------:|-----------:|
| first-fit        |    0.996 |    0.225 |        ~58 |
| best-fit         |    0.108 |    0.235 |      ~1180 |
| worst-fit        |    0.998 |    0.213 |     ~20800 |
| next-fit         |    0.994 |    0.232 |       ~660 |
| buddy            |    0.364 |    0.364 |        ~40 |
| slab             |        — |    0.082 |        ~32 |
| tcache           |        — |    0.128 |        ~48 |

`—` = external fragmentation does not apply to a size-class allocator (slab,
tcache): every request is one fixed-size block, so "largest contiguous free span"
predicts no failure. See [fragmentation.md](notes/fragmentation.md).

## Comparison 2 — ★ scaling (the headline)

ns/op, pinned (turbo off). tcache vs the single-threaded slab wrapped in one
global mutex (the "obvious" way to go thread-safe, as a control). This is a
different, concurrency-focused harness from Comparison 1, so the single-thread ns
aren't directly comparable between the two tables.

| threads            |    1 |    2 |    4 |    8 |
|--------------------|-----:|-----:|-----:|-----:|
| **tcache**         | 33.3 | 33.2 | 34.9 | 61.9 |
| **slab + 1 mutex** | 91.5 | 1065 | 1342 | 4560 |

tcache is **flat 1→4** (linear per-core. 8 is the hyperthreading ceiling).
slab-plus-lock scales **negatively**. The twist — why a fast path that takes no
lock *still* didn't scale, and how giving each thread its own stat counters
fixed it *and* made the single-thread case 3× faster — is in
[scaling.md](notes/scaling.md).

## Selected lessons

The full lessons are in the per-topic notes. The ones that generalize:

1. **Scalability is a whole-stack property.** A fast path that takes no lock
   still wasn't enough — the bottleneck just moved to the shared stat counters.
   Find *every* shared write on the hot path, not only the obvious lock.
   ([scaling.md](notes/scaling.md))
2. **An atomic read-modify-write is expensive even when no other thread is
   competing for it** — it compiles to a `lock`-prefixed, full-barrier
   instruction (~20–40 cycles), so even the single-threaded path pays. Removing
   the atomic stat counters made the 1-thread case 3× faster. "It's atomic so
   it's cheap" is a myth.
3. **A lower Big-O can run slower.** The buddy allocator has to find a free block
   of the right size class. I replaced its short linear search (≤ ~15 steps) with
   a constant-time bitmap lookup, and it ran **26% slower**. The search was never
   the bottleneck (1–3 steps on this workload), and the bitmap added an
   unpredictable branch to the hot path. Optimize the path that is actually hot,
   and confirm the change by timing the old and new versions head-to-head.
   ([fragmentation.md](notes/fragmentation.md))
4. **RSS is a high-water mark, not a live-allocation count.** In Phase B, freeing
   every block did *not* lower RSS — only the slab's `madvise(MADV_DONTNEED)`
   returned frames. That is why reclamation has to hand pages back explicitly to
   show up at all. ([virtual_memory.md](notes/virtual_memory.md))
5. **Trust a measurement when two independent mechanisms agree** — fault counts ≈
   pagemap present bits. Measured TLB miss rate ≈ cpuid geometry.
6. **An interposed allocator becomes libc's dependency** — it gets called from
   inside the facilities it uses (reentrancy), and must be built `-fno-builtin`.
   ([interposition.md](notes/interposition.md))

## Build

Requires Google Benchmark.

```sh
cmake --preset dev              # configure (Ninja → build/)
cmake --build --preset dev      # build
ctest --preset dev              # correctness
./build/alloc_bench             # throughput / scaling
./build/vm_demo                 # Phase B: demand paging + reclamation
./build/tlb_chase 128M 2m       # Phase C: pointer chase on 2 MiB pages
./build/pmr_demo                # std::pmr adapter over the tcache
scripts/run_tlb_sweep.sh        # Phase C: full pinned sweep + plot
```

Sanitizer builds use the same commands with the `asan` or `tsan` preset in place
of `dev` (each into its own `build/` subdirectory).

The explicit-hugetlb backend needs a reserved pool first:
`sudo sysctl vm.nr_hugepages=64`.

## Layout

```text
include/mem/    public C allocator API (+ the C++ pmr adapter header)
include/vm/     VM inspector API
src/allocator/  allocator backends in C (one file per strategy)
src/vm/         VM inspector in C
tests/          ctest correctness tests (C++ driving the C API)
bench/          Google Benchmark + demo harnesses (C++)
preload/        the LD_PRELOAD malloc shim
scripts/        pinned sweep + plot
notes/          the writeups this README links to
results/        frozen Phase C artifacts (sweep CSV/PNG, 1 GiB perf)
```

## Status

**Complete.** Phases A, B, and C are done, and the tcache is reachable behind
both `malloc` (via `LD_PRELOAD`) and `std::pmr`.
