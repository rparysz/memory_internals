#!/usr/bin/env bash
#
# run_bench.sh - run the allocator benchmarks under a pinned-down environment so
# the numbers are reproducible (esp. the multithreaded scaling sweep).
#
# What it controls:
#   - CPU governor -> performance   (no DVFS ramp mid-measurement)
#   - Turbo boost  -> OFF           (all cores run at one steady freq, so a
#                                    1-thread run can't boost above an 8-thread run
#                                    and fake a scaling cliff)
#   - ASLR         -> OFF           (stable addresses; our magic is address-derived)
#   - Google Benchmark repetitions + aggregates (mean/median/stddev, not one noisy shot)
#
# The privileged knobs (governor, turbo, ASLR) are set via sudo and RESTORED on exit
# via a trap, whatever happens. The benchmark itself runs as you, not root.
#
# Usage:
#   scripts/run_bench.sh                # all benchmarks
#   scripts/run_bench.sh '_mt'          # only the multithreaded scaling ones
#   scripts/run_bench.sh 'tcache|slab'  # filter regex passed to the binary
#
# Topology note: this box is 4 physical cores / 8 logical (hyperthreading), so
# threads:8 puts 2 threads on each core (shared L1/L2 + execution units). Read the
# 4->8 step with that in mind; true per-core scaling tops out at 4.

set -euo pipefail

FILTER="${1:-.*}"
BIN="build/alloc_bench"
REPS="${REPS:-10}"

cd "$(dirname "$0")/.."

# Results go to results/ with a timestamped name so runs don't clobber each other.
RESULT_DIR="${RESULT_DIR:-results}"
mkdir -p "$RESULT_DIR"
OUT="${OUT:-$RESULT_DIR/bench_$(date +%Y%m%d_%H%M%S).json}"

# --- build first (dev preset) ---
cmake --build build >/dev/null

if [[ ! -x "$BIN" ]]; then
  echo "error: $BIN not found (build failed?)" >&2
  exit 1
fi

# --- sysfs/proc paths ---
GOV_FILES=(/sys/devices/system/cpu/cpu*/cpufreq/scaling_governor)
NO_TURBO=/sys/devices/system/cpu/intel_pstate/no_turbo        # intel_pstate
BOOST=/sys/devices/system/cpu/cpufreq/boost                   # acpi-cpufreq / amd
ASLR=/proc/sys/kernel/randomize_va_space

# --- save current state so the trap can restore it ---
SAVED_GOV="$(cat "${GOV_FILES[0]}")"
SAVED_TURBO=""; [[ -w "$NO_TURBO" || -r "$NO_TURBO" ]] && SAVED_TURBO="$(cat "$NO_TURBO" 2>/dev/null || true)"
SAVED_BOOST=""; [[ -r "$BOOST" ]] && SAVED_BOOST="$(cat "$BOOST" 2>/dev/null || true)"
SAVED_ASLR="$(cat "$ASLR")"

write_priv() { # write_priv <value> <file>
  echo "$1" | sudo tee "$2" >/dev/null
}

restore() {
  echo "restoring environment..." >&2
  for f in "${GOV_FILES[@]}"; do write_priv "$SAVED_GOV" "$f"; done
  [[ -n "$SAVED_TURBO" ]] && write_priv "$SAVED_TURBO" "$NO_TURBO"
  [[ -n "$SAVED_BOOST" ]] && write_priv "$SAVED_BOOST" "$BOOST"
  write_priv "$SAVED_ASLR" "$ASLR"
}
trap restore EXIT

# --- pin the environment ---
echo "setting governor=performance, turbo=off, aslr=off..." >&2
for f in "${GOV_FILES[@]}"; do write_priv performance "$f"; done
[[ -e "$NO_TURBO" ]] && write_priv 1 "$NO_TURBO"   # intel: 1 = turbo OFF
[[ -e "$BOOST"    ]] && write_priv 0 "$BOOST"      # amd/acpi: 0 = boost OFF
write_priv 0 "$ASLR"

# --- run ---
echo "running: $BIN  filter='$FILTER'  reps=$REPS" >&2
"$BIN" \
  --benchmark_filter="$FILTER" \
  --benchmark_repetitions="$REPS" \
  --benchmark_report_aggregates_only=true \
  --benchmark_out="$OUT" \
  --benchmark_out_format=json

echo "wrote $OUT" >&2
