# The Scaling Story — Notes

★ The strongest single result in the project. The `tcache` backend's fast path
is thread-local and takes no lock — and it *still* didn't scale, until a shared
counter on the hot path was found and killed.

## The measurement

ns/op, real-time, pinned (governor `performance`, **turbo off ~1.6 GHz**, ASLR
off), taken from the saved run `results/bench_20261115_114025.json`. `tcache` vs
the single-threaded `slab` wrapped in one global mutex — the "obvious" way to
make a fast allocator thread-safe, as a control.

| threads | 1 | 2 | 4 | 8 |
|---------|----:|----:|----:|----:|
| **tcache** | 33.3 | 33.2 | 34.9 | 61.9 |
| **slab + 1 mutex** | 91.5 | 1065 | 1342 | 4560 |

tcache is **flat from 1→4 threads** (linear per-core scaling. 8 is the
hyperthreading ceiling — only 4 physical cores). slab-plus-lock exhibits
**negative scaling**: the global lock serializes everything, and contention makes
it *worse* with more threads. tcache's advantage goes from **2.7× (1 thread) to
38× (4) to 74× (8)**.

> Read 1→4 for real per-core scaling. Treat 8 as oversubscription. Hyperthreading
> caps real scaling at the physical core count.

## The twist: the lockless fast path still didn't scale

Before the fix, tcache read **105 / 550 / 929 / 1658** — it did *not* scale,
despite a thread-local fast path that takes no lock. There was no lock to blame.

**The cause was the statistics counters.** Every alloc+free did ~6 atomic
read-modify-writes on **3 shared counters** — the orchestrator's
`mem_allocations` and `bytes_requested`, plus the backend's `bytes_in_use`. All
three live on cache lines shared by every thread, so every op triggered MESI
cache-line bouncing (a read-for-ownership round-trip per RMW). This is the exact
physics of the `false_sharing` cache benchmark — except it's **true sharing**
(the threads really do all write the same counter), which you can't pad away.

## The fix: give each thread its own counters

- **Every backend self-accounts. The orchestrator becomes a pure aggregator** with
  no hot shared counter.
- tcache gives **each thread its own private copy** of all three counters,
  inside `thread_cache_t`, as **signed** `int64`. (Splitting one shared counter
  into per-thread copies like this is called *sharding*.) Signed matters: a
  cross-thread free decrements a counter the allocating thread incremented, so a
  thread's local count can legitimately go negative. It reads as a clean `−N`,
  and when `get_stats` adds every thread's counter together the pluses and
  minuses cancel exactly, so the total is always right.
- `get_stats` sums the live-thread registry plus a `retired` accumulator — a
  dying thread folds its final counts into `retired` in its TSD destructor, under
  the lock, so exiting threads don't lose their contribution.

**Result:** flat 1→4 scaling (table above) — *and* the single-thread case got
**3× faster** (105 → 33 ns), because atomics cost even when uncontended.

## Lessons

1. **Thread scalability is a whole-stack property.** Fixing the allocator lock
   just moved the bottleneck to the stat counters. Find *every* shared write on
   the hot path, not just the obvious lock.
2. **Atomics cost even uncontended.** Removing them made the 1-thread case 3×
   faster. A seq-cst atomic RMW is a `lock`-prefixed full-barrier instruction
   (~20–40 cyc). "It's atomic so it's cheap" is a myth.
3. **A passing test doesn't prove a race absent.** The MT benchmark itself once
   violated the quiesce-before-destroy contract (thread 0 called `mem_destroy`
   while GB worker threads were still firing TSD destructors) — intermittent,
   passed for a while, then segfaulted at threads=8. Run under TSan and stress
   thread counts. The fix was to create the shared allocator once and leak it (the
   OS reclaims at exit).

## References

- **Source**: `src/allocator/tcache_backend.c`, `src/allocator/allocator.c`
- **Bench**: `bench/alloc_bench.cpp` (the MT sweep)
- **Related**: the `false_sharing` benchmark in
  [`cache_benchmarks`](https://github.com/rparysz/cache_benchmarks/blob/main/notes/false_sharing.md) — same
  cache-coherence physics, contrived there, true-shared here.
