#!/usr/bin/env python3
"""
plot_tlb_sweep.py - plot the tlb_chase sweep as the "latency staircase":
ns/hop vs working-set size, one line per page mode (4k / 2m).

Reads the CSV produced by scripts/run_tlb_sweep.sh (columns: mode,ws_bytes,ns_per_hop)
and writes a PNG next to it. On a log-x working-set axis you can read the machine's
memory hierarchy off the curve: the 4k and 2m lines sit on top of each other while the
set fits in the TLB, then split at the L1 dTLB reach (~256 KiB @4K) and again, harder,
at the STLB reach (~6 MiB @4K). Past that the 4k line keeps climbing (page tables spill
cache -> each walk costs more) while 2m plateaus. The gap between them is the TLB tax.

Usage:
  python3 scripts/plot_tlb_sweep.py [results/tlb_sweep_*.csv]
  (no arg -> newest results/tlb_sweep_*.csv)
"""
import csv
import glob
import os
import sys
from collections import defaultdict

import matplotlib

matplotlib.use("Agg")  # headless: write a file, never open a window
import matplotlib.pyplot as plt


def human(n):
    for unit, size in (("GiB", 2**30), ("MiB", 2**20), ("KiB", 2**10)):
        if n >= size:
            return f"{n // size} {unit}"
    return f"{n} B"


def newest_csv():
    files = sorted(glob.glob("results/tlb_sweep_*.csv"), key=os.path.getmtime)
    if not files:
        sys.exit("no results/tlb_sweep_*.csv found - run scripts/run_tlb_sweep.sh first")
    return files[-1]


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else newest_csv()

    series = defaultdict(lambda: ([], []))  # mode -> (xs, ys)
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            xs, ys = series[row["mode"]]
            xs.append(int(row["ws_bytes"]))
            ys.append(float(row["ns_per_hop"]))

    if not series:
        sys.exit(f"{path}: no data rows")

    fig, ax = plt.subplots(figsize=(9, 5.5))

    # Stable, legible colours; 2m drawn on top so the gap reads clearly.
    style = {"4k": ("#d1495b", "o", "4K pages"), "2m": ("#2e7d32", "s", "2M pages (THP)")}
    for mode in sorted(series, reverse=True):  # 4k then 2m
        xs, ys = series[mode]
        # sort by x in case the CSV interleaves modes/sizes
        pts = sorted(zip(xs, ys))
        xs, ys = [p[0] for p in pts], [p[1] for p in pts]
        color, marker, label = style.get(mode, (None, "o", mode))
        ax.plot(xs, ys, marker=marker, color=color, label=label, linewidth=2, markersize=6)

    ax.set_xscale("log", base=2)
    all_x = sorted({x for xs, _ in series.values() for x in xs})
    lo, hi = all_x[0], all_x[-1]
    ticks = [2**k for k in range(lo.bit_length() - 1, hi.bit_length())]
    ax.set_xticks(ticks)
    ax.set_xticklabels([human(t) for t in ticks], rotation=45, ha="right")
    ax.set_xlim(lo / 1.5, hi * 1.5)

    ax.set_xlabel("working set")
    ax.set_ylabel("ns per hop  (random dependent load)")
    ax.set_title("Random pointer chase: TLB cost vs working set\n(i5-8265U, governor=perf, turbo off)")
    ax.grid(True, which="both", alpha=0.25)

    ymax = max(y for _, ys in series.values() for y in ys)

    # The two TLB knees, annotated where the 4k curve peels away from 2m.
    l1_reach = 256 * 2**10  # L1 dTLB 64 x 4K = 256 KiB
    stlb_reach = 6 * 2**20  # STLB 1536 x 4K ~ 6 MiB
    for xpos, text, frac in (
        (l1_reach, "L1 dTLB reach\n(4K: 64x4K = 256 KiB)", 0.55),
        (stlb_reach, "STLB reach\n(4K: 1536x4K ~ 6 MiB)", 0.30),
    ):
        ax.axvline(xpos, ls="--", color="gray", alpha=0.5)
        ax.annotate(
            text,
            xy=(xpos, ymax * frac),
            xytext=(xpos * 2.2, ymax * (frac + 0.18)),
            fontsize=8,
            ha="left",
            arrowprops=dict(arrowstyle="->", color="gray", alpha=0.6),
        )

    ax.legend(loc="upper left", frameon=True)
    fig.tight_layout()

    out = os.path.splitext(path)[0] + ".png"
    fig.savefig(out, dpi=140)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
