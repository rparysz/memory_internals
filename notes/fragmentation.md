# Fragmentation & Single-Thread Speed — Notes

Phase A, the space-and-speed comparison across backends. For what each backend
*is*, see [allocators.md](allocators.md).

## What is measured

- **External fragmentation** — `1 − (largest_free / total_free)`. High means free
  space is shattered into small pieces: there is room, but not in one span.
- **Internal fragmentation** — wasted bytes *inside* handed-out blocks (header +
  alignment + size-class rounding) as a fraction of bytes in use.
- **Single-thread speed** — ns per alloc/free pair on a mixed 16–512 B workload.

**The honest caveat up front: no single fragmentation number is fair across
allocator families.** A coalescing free list and a size-class slab fragment in
completely different ways, and the metric even depends on *how you count the
uncarved arena tail*. So the *fragmentation* columns are best read as a backend
against itself across changes, not as a ranking of one family against another.
The *speed* column is the exception — it is the same ns/op workload under the same
pinned conditions, so it is directly comparable across backends.

## Fragmentation + speed (header-inclusive convention)

| Policy / backend | ext-frag | int-frag | speed (ns) |
|------------------|---------:|---------:|-----------:|
| first-fit  | 0.996 | 0.225 | ~58 |
| best-fit   | 0.108 | 0.235 | ~1180 |
| worst-fit  | 0.998 | 0.213 | ~20800 |
| next-fit   | 0.994 | 0.232 | ~660 |
| buddy      | 0.364 | 0.364 | ~40 |
| slab       | — | 0.082 | ~32 |
| tcache     | — | 0.128 | ~48 |

Speed is ns per alloc/free pair, single-thread and pinned (turbo off, ~1.6 GHz) —
the same regime as every other timing in the suite, taken from the saved run
`results/bench_20261115_145009.json`. tcache reads ~48 ns here but 33.3 ns in the
[scaling notes](scaling.md) — same pinned clock, different harness. This is the
`bm_alloc_free` microbench, scaling uses the `bm_tcache_mt` harness.

### Reading it

- **best-fit** earns the lowest external fragmentation (0.108 — it keeps free
  space consolidated) and pays for it with an O(n) scan (~1180 ns). **worst-fit**
  is the cautionary tale: it loses almost everything (0.998) *and* is the slowest
  (~20800 ns) — here fragmentation *is* the slowness, since every alloc wades
  through a shattered list. This is the OSTEP free-space result, reproduced.
- **slab** and **tcache** win internal fragmentation (0.082 / 0.128) because fixed
  size classes waste little and the header is tiny. Their **external** fragmentation
  is reported as **—**, because the metric does not apply to a size-class allocator.
  External fragmentation measures one risk: *are there enough free bytes, but no
  single region big enough to satisfy a request?* That failure only exists when you
  cut a variable-size request out of one contiguous span — which is exactly what the
  free-list backends do, and exactly why best-fit (keeps spans whole) can serve a
  large request where worst-fit (shatters them) cannot. slab and tcache never
  assemble a request from a span: every request is rounded to a fixed class and
  served as one same-size block, or a fresh slab is carved from the un-carved tail.
  So for slab and tcache a small "largest contiguous free region" can never fail an
  allocation the way it can for a coalescing allocator — they serve each request as
  one fixed slot, never by fitting it into a region. The number therefore warns of
  no real risk, and since it measures nothing these allocators actually do, it gives
  nothing to compare them on either. The raw number is ambiguous anyway — it
  swings between ~0.8 and ~1.0 depending only on whether the un-carved tail is
  counted as one span — so `get_stats` reports it as N/A for these backends, and
  the table shows `—`.

## Two results worth keeping

### Header shrink — the glibc fd-in-chunk trick (measured win)

A *free* block's payload is dead space, so the free-list link can live *there*
instead of in the header. The header then stores only what a *live* block needs.
Applied across all four free-list backends:

| Backend | int-frag before → after |
|---------|------------------------|
| slab   | 0.129 → 0.082 (~37% less) |
| tcache | 0.128 → 0.081 |
| buddy  | 0.364 → 0.311 (pow2 rounding dominates, so smaller win) |
| freelist (first-fit) | 0.225 → 0.183 |

A *naive* bit-packing attempt (folding flags into spare header bits) saved
**zero** — 16-byte alignment absorbs byte-level savings. The real win was moving
the link out of the header entirely.

### Buddy's O(1) find was *slower* than the O(15) scan (measured regression)

The buddy find-order loop was replaced with an O(1) bitmap + `__builtin_ctz`.
Clean pinned A/B (turbo off, CV < 0.5 %): **linear scan 40.1 ns vs bitmap
50.5 ns — ~26 % slower.** Reverted. Why: the find was never the bottleneck on a
16–512 B workload (low orders stay populated, so the scan is 1–3 iterations),
and the bitmap added bookkeeping — including an *unpredictable* branch in the
always-hot unlink path (~15–20 cyc per mispredict) — that swamped the scan it
replaced.

> **Lesson.** A lower Big-O can be slower in practice. Optimize the path that is
> actually hot — the one that runs most often — not the one that merely *looks*
> worst in Big-O terms, and confirm the change by timing the old and new versions
> head-to-head.

## References

- **Source**: `src/allocator/{freelist,buddy,slab}_backend.c`
- **Bench**: `bench/fragmentation.cpp`, `bench/alloc_bench.cpp`
- **Related**: OSTEP ch. 17. CS:APP §9.9.
