# memory_internals

Building memory management from scratch on Linux, then observing and stressing it —
one address space seen three ways.

- **Phase A — Allocator (C).** A `malloc`/`free` built up in stages: `mmap`-per-allocation
  baseline → arena + free list → coalescing + placement policies (first/best/worst/next
  fit) → segregated size classes → buddy allocator → thread-local caches. Written in C
  (a `mem_`-prefixed API, the way real allocators are written); tested and benchmarked
  from C++. Compared against `glibc` / `jemalloc` / `mimalloc`, with fragmentation and
  throughput measured across policies.
- **Phase B — Virtual Memory Inspector.** Walk `/proc/self/maps`, `/smaps`, `/pagemap`
  to see the allocator's mappings, resident vs virtual size, physical page frames,
  demand paging, and CoW after `fork` — pointed at the Phase A allocator.
- **Phase C — TLB & huge pages.** Back the allocator with 2 MiB pages, confirm with the
  Phase B inspector, and measure the TLB-miss reduction on a pointer-chasing workload
  (`perf stat -e dTLB-load-misses`).

## Build

Requires Google Benchmark (`sudo dnf install google-benchmark-devel`).

```sh
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build        # correctness
./build/bench_mmap_allocator  # benchmarks
```

## Layout

```
include/mem/    public C headers (the allocator interface)
src/allocator/  allocator implementation in C (one file per stage)
tests/          ctest correctness tests (C++ driving the C API)
bench/          Google Benchmark harnesses (C++ driving the C API)
notes/          per-stage analysis + perf numbers
```

## Status

Phase A, Stage 1 (mmap-per-allocation) — in progress.
