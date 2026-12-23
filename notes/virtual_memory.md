# Virtual Memory Inspector — Notes

Phase B: *watch it.* An in-process inspector that reads the kernel's own
accounting of this program's address space — so the allocator and the inspector
run in the **same process**, and you watch an allocator's mappings become
physical pages in real time.

## What it reads

Four sources, each a different view of the page-fault machinery from userspace
(`src/vm/vm_inspect.c`):

| Source | What it gives |
| -------- | --------------- |
| `getrusage(RUSAGE_SELF)` | `ru_minflt` / `ru_majflt` — cumulative minor / major page faults |
| `/proc/self/statm` field 2 | resident pages (whole-process RSS) |
| `/proc/self/maps` | the VMAs. `vm_find_region(ptr)` locates the region containing a pointer |
| `/proc/self/pagemap` | 8 bytes per page, indexed by `VPN = addr >> 12`. Bit 63 = present (resident) |

Notes learned building it: the pagemap PFN field (bits 0–54) reads as zero
without root (a rowhammer mitigation), but the **present bit works unprivileged**,
which is all the residency check needs. The pagemap offset is `VPN * 8`. For a
stack/heap address like `0x7f…` that offset is ~270 billion, so the `off_t` must
be 64-bit or it silently overflows.

## Result 1 — demand paging, cross-checked two ways

Fill 20 000 × 64 B into a slab's 1 MiB (256-page) arena. Per-phase deltas:

| phase | Δminflt | Δmajflt | Δrss (pg) | Δarena-resident |
|-------|--------:|--------:|----------:|----------------:|
| create | 7 | 0 | 19 | 1 |
| fill   | 256 | 0 | 271 | 255 |

★ **The cross-check**: `Δminflt` (256) ≈ `Δarena-resident` (255) — two *independent*
kernel accounting paths (fault counting via `getrusage` vs present bits via
pagemap) converge to within one. The off-by-one is the probe page already
resident from the create row (1 + 255 = 256). `majflt = 0` confirms no disk —
these are demand-zero anonymous pages.

What it nails:

- **mapped (VMA, virtual) ≫ RSS (resident, physical)** until first touch. `create`
  maps 256 pages but makes ~0 resident. Touching them in `fill` faults them in.
- **Faults are page-granular, not allocation-granular**: 20 000 allocs produce
  ~256 faults, because many small allocs share each 4 KiB page.
- The arena VMA is one anonymous `rw-p` region (read/write, no-exec, private).

## Result 2 — reclamation actually drops RSS

The SLUB slab returns fully-drained slabs with `madvise(MADV_DONTNEED)`.
`vm_demo` gained a free-all phase:

| phase | arena resident / mapped | process RSS (pg) | minor faults |
|-------|------------------------:|-----------------:|-------------:|
| after fill | 256 / 256 | 1250 | 441 |
| after free | 0 / 256 | 994 | 441 |

Freeing every block drains every slab → each hits `active == 0` →
`madvise(MADV_DONTNEED)` → frames returned. Confirmed three independent ways:
arena-resident (256 → 0), process RSS
(1250 → 994 = **−256, exactly the arena**), and the arithmetic. **Minor faults stay
441** — a cumulative counter never falls. The proof that reclamation happened is
residency/RSS dropping *while* the fault count holds flat. An earlier version
without `madvise` stayed 256/256.

## Result 3 — tcache reclamation needs a thread to *exit*

The tcache central pool is the same SLUB design, so it reclaims too — but a block
parked in a *live* thread cache pins its slab (`active > 0`), so `free()` alone
doesn't fully drain. A threaded demo (`bench/tcache_vm_demo.cpp`: worker fills,
frees all, then **exits**. Main snapshots across the join):

| phase | arena resident / mapped | process RSS (pg) | minor faults |
|-------|------------------------:|-----------------:|-------------:|
| after fill | 256 / 256 | 1278 | 456 |
| after worker exit | 0 / 256 | 1028 | 458 |

Thread exit runs the TSD destructor → `flush_all_to_central` → every block
returns home → every slab drains → all `madvise`'d (arena 256 → 0, RSS −250 ≈ the
arena). This is **best-case by construction**: a long-lived server thread holding
its cache would reclaim far less. That caveat *is* the lesson — reclamation in a
per-thread-cache allocator is coupled to thread lifetime.

## Lessons

- **RSS is a high-water mark, not a live-allocation count.** A userspace `free`
  (free-list push) does *not* lower RSS — only `munmap` or
  `madvise(MADV_DONTNEED)` returns frames to the kernel. RSS tracks pages ever
  *touched* (the working set). This is *why* the reclamation work had to call
  `madvise` to matter — and why Phase B is the tool that can finally *prove* it.
- **Trust a measurement when two independent mechanisms agree.** Fault counts and
  pagemap present bits converged on ~256 to within one.

## References

- **Source**: `src/vm/vm_inspect.c`, `include/vm/vm_inspect.h`
- **Demos**: `bench/vm_demo.cpp`, `bench/tcache_vm_demo.cpp`,
  `bench/vm_demo_common.hpp` (shared snapshot/strip helpers)
- **Related**: OSTEP ch. 13–21 (virtualizing memory). `man 5 proc` (maps,
  smaps, pagemap).
