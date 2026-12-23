# Hardware Background

Reference notes for the test machine. Useful context while reading the
deep-dives — especially the TLB geometry, which the Phase C huge-page work
predicts against.

## Test CPU: Intel Core i5-8265U

| Property | Value |
|----------|-------|
| Marketing name | Core i5-8265U (Whiskey Lake) |
| Core microarchitecture | **Skylake** (same core, different uncore/process) |
| Cores / threads | 4 / 8 |
| Base / boost clock | 1.6 GHz / 3.9 GHz |

All Phase A scaling and Phase C sweep runs are **pinned**: CPU governor set to
`performance`, **turbo off** (clock parked near 1.6 GHz), ASLR disabled
(`setarch -R`), and the process bound to one core. Turbo-off makes the
per-hop/per-op numbers repeatable but higher than a turbo-on run, so an absolute
ns figure only means something read next to the clock it was taken at. An early
turbo-on buddy run read ~19 ns, the same op pinned at 1.6 GHz reads ~40 ns — not
a regression, just a different clock. The sweep script
`scripts/run_tlb_sweep.sh` sets and restores these conditions.

## Cache hierarchy

| Level | Size | Line | Notes |
|-------|------|------|-------|
| L1d | 32 KB per core | 64 B | private per core |
| L2 | 256 KB per core | 64 B | private per core |
| L3 (LLC) | 6 MB shared | 64 B | shared across all cores |
| RAM | DDR4, dual channel | — | ~70–90 ns round-trip (measured via pointer chasing) |

The L3 (6 MB) is the **last-level cache (LLC)**. The Phase C pointer chase
misses it on essentially every hop once the working set exceeds 6 MB, so each
hop pays full DRAM latency — this is the fixed cost huge pages *cannot* lower,
and the reason the TLB win shows up in the walk counters far more than in the
elapsed time.

## TLB geometry (from `cpuid`)

The number that drives the whole Phase C experiment. Read directly off this
CPU's `cpuid` leaves:

| Structure | Entries × page size | Reach |
|-----------|---------------------|-------|
| L1 dTLB | 64 × 4 KiB | 256 KiB |
| L1 dTLB | 32 × 2 MiB | 64 MiB |
| L2 STLB (shared / unified) | 1536 (shared 4K/2M) | 6 MiB @ 4 KiB, 3 GiB @ 2 MiB |

Two levels of TLB: a small split L1 (**dTLB** for data, a separate **iTLB** for
instructions) and a larger **STLB** (second-level, unified — it caches both data
and instruction translations). "Reach" = entries × page size = how much address
space the TLB can map before it starts missing and the CPU must walk the page
tables.

The headline prediction: the STLB's 4 KiB reach is **6 MiB**. A working set
bigger than that thrashes the STLB on 4 KiB pages, and every miss triggers a
page-table walk. Switching to 2 MiB pages multiplies the same 1536 entries'
reach to **3 GiB** — so the walks should nearly vanish. Phase C measures exactly
that (see [tlb_hugepages.md](tlb_hugepages.md)).

## x86-64 page-table walk

When a translation misses both TLB levels, the hardware walks a 4-level radix
tree to turn a virtual address into a physical one:

```text
PML4  →  PDPT  →  PD  →  PT  →  4 KiB page      (4 memory loads)
(level 4) (3)     (2)    (1)
```

- **PML4** — Page Map Level 4 (top).
- **PDPT** — Page Directory Pointer Table.
- **PD** — Page Directory.
- **PT** — Page Table (its entries point at 4 KiB pages).

A **huge page** stops the walk early by setting the **PS (page size) bit**: PS at
the **PD** level makes that entry point directly at a **2 MiB** page (walk ends in
3 loads, no PT), and PS at the **PDPT** level gives a **1 GiB** page (2 loads).
Fewer levels per walk *and* one TLB entry covering 512× more address space —
both effects reduce TLB pressure.

## References

- **cpuid** — `cpuid -1 | grep -iA4 TLB`, or the raw leaves, for the table above.
- Drepper, *What Every Programmer Should Know About Memory* (2007), §4 (virtual
  memory / TLB), lwn.net/Articles/250967.
- Intel 64 and IA-32 Architectures Software Developer's Manual, Vol. 3A §4.5
  (4-level paging).
- Sibling project [`cache_benchmarks`](https://github.com/rparysz/cache_benchmarks) — the same
  Skylake-core laptop characterized on the *cache* side (this project is the
  *virtual-memory* side of the same machine).
