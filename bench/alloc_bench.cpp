// Allocation speed across placement policies + buddy.
//
// The third axis next to external/internal fragmentation: how expensive is the
// alloc hot path? best-fit/worst-fit scan the whole free list (O(n)); first-fit
// early-returns; next-fit resumes from a rover; buddy splits/merges (O(log)).
//
// Measured with Google Benchmark so warmup, iteration count, and variance are
// handled for us. The arena is pre-fragmented in SETUP (untimed); only the
// alloc+free round-trip is in the timed loop.

#include "mem/allocator.h"
#include <benchmark/benchmark.h>
#include <cstddef>
#include <mutex>
#include <random>
#include <vector>

// One benchmark body, captured once per backend id (see registrations below).
static void bm_alloc_free(benchmark::State& state, mem_backend_id_t id)
{
  mem_allocator_t* a = mem_create(id);
  if (a == nullptr)
  {
    state.SkipWithError("mem_create failed");
    return;
  }

  std::mt19937 rng(12345);
  std::uniform_int_distribution<std::size_t> dist(16, 512);

  // --- UNTIMED SETUP: pre-fragment the arena to a representative state, so the
  //     timed alloc actually exercises find_block against a populated free list.
  //     TUNE THIS to match the fragmentation bench's workload (fill to ~70-80%,
  //     then churn). Left deliberately simple for you to shape.
  std::vector<void*> live;

  // Fill to ~80% of the arena (same shape as the fragmentation bench), leaving
  // the live set allocated so the arena stays occupied during the timed loop.
  constexpr double kFillTarget = 0.80;

  for (;;)
  {
    void* p = mem_alloc(a, dist(rng));
    if (p == nullptr)
    {
      break; // arena full
    }
    live.push_back(p);

    mem_stats_t s{};
    mem_get_stats(a, &s);
    double used = static_cast<double>(s.bytes_mapped - s.total_free);
    if (used >= kFillTarget * s.bytes_mapped)
    {
      break;
    }
  }

  // Interleaved free-one / alloc-one churn: scatters the free space into many
  // holes (a populated free list) without draining the live set, so the timed
  // alloc below actually exercises the policy's search.
  for (int i = 0; i < 20000; i++)
  {
    if (!live.empty())
    {
      std::size_t idx = rng() % live.size();
      mem_free(a, live[idx]);
      live[idx] = live.back();
      live.pop_back();
    }

    void* p = mem_alloc(a, dist(rng));
    if (p != nullptr)
    {
      live.push_back(p);
    }
  }

  // --- TIMED: one alloc + free round-trip per iteration. The alloc pays the
  //     policy's search cost; the immediate free keeps the arena in steady
  //     state. DoNotOptimize stops the compiler eliding the call.
  for (auto _ : state)
  {
    std::size_t sz = dist(rng);
    void* p = mem_alloc(a, sz);
    benchmark::DoNotOptimize(p);
    if (p != nullptr)
    {
      mem_free(a, p);
    }
  }

  mem_destroy(a);
}

BENCHMARK_CAPTURE(bm_alloc_free, first_fit, MEM_BACKEND_ID_FREELIST_FIRSTFIT);
BENCHMARK_CAPTURE(bm_alloc_free, best_fit, MEM_BACKEND_ID_FREELIST_BESTFIT);
BENCHMARK_CAPTURE(bm_alloc_free, worst_fit, MEM_BACKEND_ID_FREELIST_WORSTFIT);
BENCHMARK_CAPTURE(bm_alloc_free, next_fit, MEM_BACKEND_ID_FREELIST_NEXTFIT);
BENCHMARK_CAPTURE(bm_alloc_free, buddy, MEM_BACKEND_ID_BUDDY);
BENCHMARK_CAPTURE(bm_alloc_free, slab, MEM_BACKEND_ID_SLAB);
BENCHMARK_CAPTURE(bm_alloc_free, tcache, MEM_BACKEND_ID_TCACHE);

// ---------------------------------------------------------------------------
// Scaling: the whole reason the thread cache exists.
//
// One allocator is SHARED by N threads, each doing a fixed-size alloc/free in a
// tight loop (steady state: the block bounces in the thread cache, so tcache
// never touches its central lock after warmup). Google Benchmark runs the body
// on N threads (->Threads(n)) and reports aggregate throughput; UseRealTime()
// makes it wall-clock (not summed CPU), which is what "does it scale" needs.
//
//   tcache          -> lock-free per thread; per-op time ~flat as N rises (scales)
//   slab + 1 mutex  -> the naive "make a fast allocator thread-safe" baseline:
//                      every call serializes on one global lock (degrades with N)
//
// Expect tcache to be a touch SLOWER at 1 thread (no contention to amortise), and
// to pull ahead as N grows -- the crossover is the result.
//
// NOTE: only tcache is thread-safe internally; the slab is made safe here ONLY by
// the external mutex, purely as a comparison baseline.
// ---------------------------------------------------------------------------

// NOTE: the allocator is created once and deliberately NOT destroyed. Tearing it down
// inside the benchmark would have thread 0 call mem_destroy while the other worker threads
// are still exiting and firing their TSD destructors -- a data race that violates the
// quiesce-before-destroy contract (see mem_create docs) and segfaults intermittently.
// thread 0 cannot join the other GB threads, so the safe choice is to leak it (the OS
// reclaims at process exit).
static void bm_tcache_mt(benchmark::State& state)
{
  static mem_allocator_t* alloc = nullptr;

  if (state.thread_index() == 0 && alloc == nullptr)
  {
    alloc = mem_create(MEM_BACKEND_ID_TCACHE);
  }

  for (auto _ : state)
  {
    void* p = mem_alloc(alloc, 64);
    benchmark::DoNotOptimize(p);
    mem_free(alloc, p);
  }
}
BENCHMARK(bm_tcache_mt)->Threads(1)->Threads(2)->Threads(4)->Threads(8)->UseRealTime();

static void bm_slab_global_lock_mt(benchmark::State& state)
{
  static mem_allocator_t* alloc = nullptr;
  static std::mutex m;

  if (state.thread_index() == 0 && alloc == nullptr)
  {
    alloc = mem_create(MEM_BACKEND_ID_SLAB);
  }

  for (auto _ : state)
  {
    void* p;
    {
      std::lock_guard<std::mutex> lk(m);
      p = mem_alloc(alloc, 64);
    }
    benchmark::DoNotOptimize(p);
    {
      std::lock_guard<std::mutex> lk(m);
      mem_free(alloc, p);
    }
  }
}
BENCHMARK(bm_slab_global_lock_mt)->Threads(1)->Threads(2)->Threads(4)->Threads(8)->UseRealTime();

BENCHMARK_MAIN();
