#!/usr/bin/env bash
#
# run_tlb_sweep.sh - sweep the tlb_chase pointer-chase bench across working-set
# sizes, for both 4 KiB and 2 MiB (THP) pages, under a pinned-down environment.
#
# Produces TWO artifacts in results/:
#   1. a CSV (mode,ws_bytes,ns_per_hop) - the "latency staircase": plot ns/hop vs
#      working set (log x) and you read your own cache hierarchy off the knees
#      (L1 ~1ns shelf, L2 ~4ns, L3 ~15ns, then the DRAM plateau ~80ns). The 4k and
#      2m curves split once the set passes the STLB reach (~6 MiB @4K) - that gap
#      is the TLB tax, isolated.
#   2. a perf log for the largest size (default 1G), 4k vs 2m, with the page-walk
#      counters - the mechanism proof (walks ~1100x fewer on 2m) that the stopwatch
#      alone understates (DRAM latency is the floor huge pages can't lower).
#
# Why the pinned environment (same knobs as run_bench.sh):
#   - governor=performance + turbo=off : one steady frequency, so ns/hop across
#                                        sizes is comparable (no DVFS ramp, no boost
#                                        that favours the short small-set runs).
#   - aslr=off                         : reproducibility / consistency with run_bench
#                                        (addresses don't affect this bench itself).
# Privileged knobs are set via sudo and RESTORED on exit via a trap. The bench runs
# as you, not root.
#
# Usage:
#   scripts/run_tlb_sweep.sh                         # default size list + 1G perf
#   scripts/run_tlb_sweep.sh 64K 1M 64M 256M 1G      # custom size list
#   SIZES="4M 128M 1G" scripts/run_tlb_sweep.sh      # via env
#   PERF_SIZE=512M scripts/run_tlb_sweep.sh          # which size gets the perf pass
#   NO_PERF=1 scripts/run_tlb_sweep.sh               # skip the perf pass
#
# Note: the bench prints its smaps proof line (page backing) to stderr, so the CSV
# on stdout stays clean. Watch stderr to confirm anon_huge flips 0 -> full on 2m.

set -euo pipefail

cd "$(dirname "$0")/.."

BIN="build/tlb_chase"

# Size list: small sets expose the cache tiers, large sets bust the TLB.
if [[ $# -gt 0 ]]; then
  read -r -a SIZE_LIST <<< "$*"
else
  read -r -a SIZE_LIST <<< "${SIZES:-64K 256K 1M 4M 16M 64M 128M 256M 512M 1G}"
fi
PERF_SIZE="${PERF_SIZE:-1G}"

PERF_EVENTS="cycles,instructions,dTLB-load-misses,dtlb_load_misses.walk_completed,dtlb_load_misses.walk_pending"

# --- build first (dev preset), like run_bench.sh ---
cmake --build build >/dev/null
if [[ ! -x "$BIN" ]]; then
  echo "error: $BIN not found (build failed?)" >&2
  exit 1
fi

RESULT_DIR="${RESULT_DIR:-results}"
mkdir -p "$RESULT_DIR"
TS="$(date +%Y%m%d_%H%M%S)"
CSV="${CSV:-$RESULT_DIR/tlb_sweep_${TS}.csv}"
PERFLOG="$RESULT_DIR/tlb_perf_${PERF_SIZE}_${TS}.txt"

# --- sysfs/proc paths (same as run_bench.sh) ---
GOV_FILES=(/sys/devices/system/cpu/cpu*/cpufreq/scaling_governor)
NO_TURBO=/sys/devices/system/cpu/intel_pstate/no_turbo        # intel_pstate
BOOST=/sys/devices/system/cpu/cpufreq/boost                   # acpi-cpufreq / amd
ASLR=/proc/sys/kernel/randomize_va_space

SAVED_GOV="$(cat "${GOV_FILES[0]}")"
SAVED_TURBO=""; [[ -r "$NO_TURBO" ]] && SAVED_TURBO="$(cat "$NO_TURBO" 2>/dev/null || true)"
SAVED_BOOST=""; [[ -r "$BOOST" ]] && SAVED_BOOST="$(cat "$BOOST" 2>/dev/null || true)"
SAVED_ASLR="$(cat "$ASLR")"

write_priv() { echo "$1" | sudo tee "$2" >/dev/null; }

restore() {
  echo "restoring environment..." >&2
  for f in "${GOV_FILES[@]}"; do write_priv "$SAVED_GOV" "$f"; done
  [[ -n "$SAVED_TURBO" ]] && write_priv "$SAVED_TURBO" "$NO_TURBO"
  [[ -n "$SAVED_BOOST" ]] && write_priv "$SAVED_BOOST" "$BOOST"
  write_priv "$SAVED_ASLR" "$ASLR"
}
trap restore EXIT

echo "setting governor=performance, turbo=off, aslr=off..." >&2
for f in "${GOV_FILES[@]}"; do write_priv performance "$f"; done
[[ -e "$NO_TURBO" ]] && write_priv 1 "$NO_TURBO"   # intel: 1 = turbo OFF
[[ -e "$BOOST"    ]] && write_priv 0 "$BOOST"      # amd/acpi: 0 = boost OFF
write_priv 0 "$ASLR"

# --- the sweep: ns/hop CSV ---
echo "mode,ws_bytes,ns_per_hop" > "$CSV"
echo "sweeping sizes: ${SIZE_LIST[*]}  (4k + 2m each) -> $CSV" >&2
for sz in "${SIZE_LIST[@]}"; do
  "$BIN" "$sz"     >> "$CSV"   # 4k (stderr proof shows on terminal)
  "$BIN" "$sz" 2m  >> "$CSV"   # 2m (THP)
done
echo "wrote $CSV" >&2

# --- the perf pass for the largest size (mechanism proof) ---
if [[ -z "${NO_PERF:-}" ]] && command -v perf >/dev/null 2>&1; then
  echo "perf pass @ $PERF_SIZE (4k vs 2m) -> $PERFLOG" >&2
  {
    echo "=== tlb_chase $PERF_SIZE 4k ==="
    perf stat -e "$PERF_EVENTS" "$BIN" "$PERF_SIZE"    >/dev/null
    echo
    echo "=== tlb_chase $PERF_SIZE 2m ==="
    perf stat -e "$PERF_EVENTS" "$BIN" "$PERF_SIZE" 2m >/dev/null
  } >"$PERFLOG" 2>&1
  echo "wrote $PERFLOG" >&2
else
  echo "skipping perf pass (NO_PERF set or perf not found)" >&2
fi
