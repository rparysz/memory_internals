# TLB & Huge Pages — Notes

Phase C: *stress it.* Back memory with 2 MiB pages, confirm it with the Phase B
inspector, and measure the TLB-miss reduction on a pointer-chasing workload. The
TLB geometry this predicts against is in
[hardware_background.md](hardware_background.md).

## The benchmark

`bench/tlb_chase.cpp` — a **random single-cycle pointer chase**. One
`alignas(64) Node { Node* next; }` per cache line. `build_cycle` shuffles the
indices and ring-links them into **one random Hamiltonian cycle** — one shuffled
loop through every node exactly once, back to the start, so the chase can't
short-cycle through the same few pages. Why that shape:

- **Random** defeats the prefetcher and scatters TLB pressure across every page of
  the working set. A sequential link would be a valid cycle too, but the
  prefetcher plus 64-nodes-per-page locality would hide the TLB effect entirely.
- **One node per cache line** means each hop is a fresh line, so a hop is a
  dependent load — the CPU can't start the next until this one retires.
- `map_4k` vs `map_2m` (`madvise(MADV_HUGEPAGE)`) is selected by argv, so the two
  runs differ *only* in page size.

> **DCE gotcha.** The sink must be `Node* volatile sink` (a *volatile pointer*).
> Written `volatile Node*` (pointer to volatile) the optimizer deleted the whole
> chase as dead code → 0 ms. The `volatile` has to apply to the variable the loop
> writes, or the loop has no observable effect.

## Result 1 — the counters (128 MiB, 500 M hops)

`perf stat -e cycles,instructions,dTLB-load-misses,dtlb_load_misses.walk_completed,dtlb_load_misses.walk_pending`:

| | 4K | 2M | ratio |
|--|----:|----:|------:|
| ns/hop | 128.1 | 98.8 | −23% |
| walk_completed | 479,798,049 | 440,195 | **~1100× fewer** |
| walk_pending (cyc) | 24,374,986,627 | 14,801,448 | ~1650× fewer |
| cycles | 101.9 B | 78.8 B | Δ23.1 B ≈ the walk tax |
| instructions | 1,132,880,785 | 1,132,833,251 | identical (clean control) |

Pinned turbo-off, same as the rest of the suite. The walk, cycle, and
instruction rows are **counts**, so they don't move with clock — the whole
cross-check below is clock-independent. The counters are the takeaway. The
ns/hop row (nanoseconds per hop — how long one memory jump takes) just shows the
−23 % drop in the time each hop takes.

★ **The headline cross-check.** This is the number the whole phase was built to
test. From `cpuid` we read the **STLB capacity: 1536 entries** (shared across 4K
and 2M). The 128 MiB working set at 4 KiB is **32,768 pages** — far more than 1536
can hold, and the chase touches them in random order, so almost no translation is
still cached by the time a page is revisited. The chance a given hop finds its
page in the TLB is therefore about 1536 / 32768, which makes the **predicted miss
rate 1 − 1536/32768 = 95.3 %**. The **measured** rate is just the completed page
walks divided by the hops: 479,798,049 / 500,000,000 = **95.96 %**. The two agree
**to within ~1 %** — the hardware did exactly what the geometry said it would. On
2M pages the walk rate drops to ~0.09 % (cold-start noise). Identical instruction
counts confirm the two runs do the same work — the only difference is the walks.

**Why each hop is only 23 % faster** even though the walks dropped ~1100×: the
random chase misses the 6 MB LLC on *every* hop, so each hop still waits the full
~70 ns for DRAM — a fixed cost huge pages cannot remove. All huge pages take away
is the extra time spent walking the page table, and here that walk time is small
next to the fixed ~70 ns wait, so the measured time barely moves. The real proof
is the **counters** (walks gone ~1100×), not the elapsed time. That saving grows
when the walk time is a bigger share of each hop — at 1 GiB the page tables spill
out of cache and each walk costs far more, so the speedup widens (see the 1 GiB
amplify below).

## Result 2 — the staircase sweep

`scripts/run_tlb_sweep.sh` + `scripts/plot_tlb_sweep.py`, pinned (governor
`performance`, turbo off ~1.6 GHz, same pinning as Result 1).

![TLB sweep — ns/hop vs working set, 4K vs 2M](../results/tlb_sweep_20261215_190817.png)

| working set | 4K (ns) | 2M (ns) | Δ |
|-------------|--------:|--------:|----:|
| 64 K  | 7.64  | 7.68  | overlap (fits L2) |
| 256 K | 13.35 | 12.67 | overlap |
| 1 M   | 28.14 | 28.31 | overlap (within STLB reach) |
| **4 M**   | 49.54 | 31.62 | **−36 %** ← first split |
| **16 M**  | 107.6 | 89.4  | **−17 %** ← STLB knee |
| 64 M  | 119.7 | 94.2  | −21 % |
| 128 M | 133.3 | 102.4 | −23 % |
| 256 M | 147.1 | 101.1 | −31 % |
| 512 M | 146.0 | 102.7 | −30 % |
| 1 G   | 156.9 | 114.0 | −27 % |

**Two knees, not one.** The TLB is the chip's cache of recent address
translations (virtual → physical). There are two levels: a small, fast **L1 dTLB**
and a larger shared **STLB** (~1536 entries, about 6 MiB of reach with 4K pages).
Up to 1 MiB the 4K and 2M curves overlap — every translation the chase needs fits
in the STLB, so page size does not matter yet.

The **first split at 4 MiB** is the L1 dTLB filling up: its ~256 KiB reach is long
exceeded, so by 4 MiB almost every hop misses it and pays the extra hop down to
the STLB (~7 cycles). 2M pages dodge that.

The **big split at ≥ 16 MiB** is the STLB filling up: past its ~6 MiB reach the 4K
working set no longer fits, so translations keep getting evicted and nearly every
hop misses and has to walk the page table out in memory. A 2M page covers 512×
more memory per entry, so the same working set still fits and skips the walk.

Beyond DRAM the **4K line keeps climbing** (120 → 157 ns) while 2M flattens
(~90–114 ns): with 4K pages the page tables themselves grow so large they fall out
of the L2 cache, so each walk now reads its entries from slower memory and costs
more. 2M pages need far smaller tables that stay cached, so that extra cost never
shows up. This is the amplify effect, visible in the curve.

## Result 3 — 1 GiB amplify, and why hugetlb exists

`perf` at 1 GiB (`results/tlb_perf_1G_20261215_190817.txt`):

| metric | 4K | 2M |
|--------|----:|----:|
| time to finish (`wall`) | 83.5 s | 58.1 s (**−30 %**, vs −23 % @ 128 MiB — the gap widened as predicted) |
| page-table walks (`walk_completed`) | 525,032,142 | 36,299,449 (14.5× fewer) |
| cycles spent walking (`walk_pending`) | 49.2 B (37.7 % of all cycles) | 3.27 B (3.6 %) |

Read it as: 4K takes 83.5 s to finish, 2M takes 58.1 s (−30 %). The reason is in
the row below — 2M does **14.5× fewer page-table walks**, and spends about a tenth
as many cycles walking — so the 1 GiB working set makes the huge-page win bigger
than it was at 128 MiB (−30 % vs −23 %).

★ **Partial THP collapse.** At 1 GiB, `AnonHugePages` = 1,001,472 of 1,048,576 kB
— only **95.5 % huge**. About 46 MiB stayed 4K-backed, and that residue produced
most of the 36.3 M leftover 2M-run walks. **THP is best-effort and collapses
incompletely at scale** — which is the direct argument for the explicit
`MAP_HUGETLB` path: a reserved pool is guaranteed, with no partial collapse.

## Result 4 — the huge-page-backed arena

The payoff: wire 2 MiB pages into a real allocator arena and confirm it *from
inside the allocator* with the Phase B smaps reader. Chose **slab** (not tcache) —
this is a qualitative "does the inspector see huge pages" check, so threading
buys nothing and slab is the cleaner proof. The same one-line `mmap` swap would
apply verbatim to tcache's arena, which is separate code mapped the same way and
still 4 KiB today. Two new backend ids, `SLAB_HUGE` (THP) and
`SLAB_HUGETLB` (explicit). `bench/slab_huge_demo.cpp` touches ~3 MiB, then reads
`vm_smaps_for` on its own arena:

```text
slab 4K       anon_huge=   0   kernel_page=   4   -> 4K pages
slab THP      anon_huge=4096   kernel_page=   4   -> THP (2M)          (rss=4096)
slab hugetlb  anon_huge=   0   kernel_page=2048   -> explicit hugetlb  (rss=0)
```

The fingerprint from `/proc/self/smaps`: THP shows `AnonHugePages > 0` with
`KernelPageSize = 4`. Explicit hugetlb shows `KernelPageSize = 2048` with
`AnonHugePages = 0`. Normal is both-default. (`AnonHugePages` is the *bytes* of the
VMA that are huge-backed, not a page size.)

★ **THP vs hugetlb — the lessons:**

- **THP pages count in RSS (rss=4096). Hugetlb pages do not (rss=0).** hugetlb is
  tracked separately (`Private_Hugetlb` in smaps). `KernelPageSize = 2048` is the
  hugetlb tell — not RSS. The demo touches ~3 MiB first, so those pages *are*
  resident. RSS still reads 0 because hugetlb is excluded from it, not because
  nothing was touched.
- **Why `vm.nr_hugepages` must be pre-reserved:** a 2 MiB page needs 512 physically
  contiguous, 2 MiB-aligned 4K frames, which are hard to find once RAM fragments.
  So the pool is reserved up front (ideally at boot) and is *dedicated* (removed
  from normal `malloc` until released with `=0`). THP needs no reservation because
  it's opportunistic.
- **hugetlb is "reserve or die":** no 4K fallback. If the reserved hugepage pool
  can't cover the arena, `mmap` fails and `mem_create` returns NULL — the program
  refuses to start rather than quietly running on 4K pages and losing the TLB
  performance huge pages exist for. THP is the opposite: it silently falls back to
  4K instead.

## References

- **Source**: `bench/tlb_chase.cpp`, `bench/slab_huge_demo.cpp`,
  `src/allocator/backend.h` (the `os_mmap_huge` / `os_mmap_hugetlb` arena maps),
  `src/vm/vm_inspect.c` (`vm_smaps_for`)
- **Scripts**: `scripts/run_tlb_sweep.sh`, `scripts/plot_tlb_sweep.py`
- **Results**: `results/tlb_sweep_20261215_190817.{csv,png}`,
  `results/tlb_perf_1G_20261215_190817.txt`
- **Related**: Drepper §4 (TLB, huge pages). Intel SDM Vol. 3A §4.5.
