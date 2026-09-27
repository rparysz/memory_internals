// Google Benchmark harness for the allocator stages -- C++ driving the C API.
// Fill in as you implement.
//
// Baseline questions to answer for Stage 1:
//   - cost of a single mem_alloc()+mem_free() across sizes (16 B .. 1 MiB)
//   - how badly one-mmap-per-alloc scales vs glibc malloc (add a baseline that
//     just calls ::malloc/::free for reference)
//   - allocation throughput under a churn loop (alloc N, free N, repeat)

#include "mem/allocator.h"

#include <benchmark/benchmark.h>

// TODO: register benchmarks. Example skeleton:
//
// static void BM_MemAlloc(benchmark::State& state)
// {
//   mem_allocator* a = mem_create();
//   const size_t n = static_cast<size_t>(state.range(0));
//   for (auto _ : state)
//   {
//     void* p = mem_alloc(a, n);
//     benchmark::DoNotOptimize(p);
//     mem_free(a, p);
//   }
//   mem_destroy(a);
// }
// BENCHMARK(BM_MemAlloc)->RangeMultiplier(4)->Range(16, 1 << 20);

BENCHMARK_MAIN();
