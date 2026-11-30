/**
 * File: vm_demo.cpp
 * Author: Rafal Parysz
 * Date: Mon 24 Nov 2026
 *
 * @brief Phase B demo: watch demand paging turn a slab allocator's mapped-but-untouched
 *        arena into resident physical pages. Snapshots the process's VM state (page faults,
 *        RSS, and arena-specific resident pages) at three phases and prints one table, so
 *        you can read across: minor faults climb, major stays 0, RSS climbs, and the arena
 *        goes from mapped-but-cold to fully resident -- the same number confirmed four ways.
 */

#include "mem/allocator.h"
#include "vm/vm_inspect.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

/** @brief All the VM metrics at one instant. arena_* are 0 when no arena is known yet. */
struct Snapshot
{
  std::size_t minor_faults;
  std::size_t major_faults;
  std::size_t rss_pages;
  std::size_t arena_resident_pages;
  std::size_t arena_total_pages;
};

struct Phase
{
  std::string label;
  Snapshot snapshot;
};

/** @brief C++ wrapper over the C vm_find_region (bool + out-param): return the region, or nullopt. */
std::optional<vm_region_t> find_region(const void* addr)
{
  vm_region_t r;
  if (vm_find_region(addr, &r))
  {
    return r;
  }
  return std::nullopt;
}

/** @brief Capture a snapshot; pass the arena region once it is known (nullopt before create). */
Snapshot capture(const std::optional<vm_region_t>& arena)
{
  Snapshot s{.minor_faults = vm_minor_faults(),
             .major_faults = vm_major_faults(),
             .rss_pages = vm_rss_resident_pages(),
             .arena_resident_pages = 0,
             .arena_total_pages = 0};
  const std::size_t kPageSize = sysconf(_SC_PAGESIZE);

  if (arena.has_value())
  {
    const std::size_t len = arena->end - arena->start;
    s.arena_resident_pages = vm_resident_pages_in(reinterpret_cast<void*>(arena->start), len);
    s.arena_total_pages = len / kPageSize;
  }

  return s;
}

void print_header()
{
  std::println("(absolute values at each phase; minor/major faults are cumulative since process start;");
  std::println(" arena column = resident / total pages of the arena -- how much of it is backed by RAM)\n");
  std::println("{:<13} {:>13} {:>13} {:>15} {:>20}", "phase", "minor faults", "major faults", "process RSS(pg)", "arena resident/mapped");
}

/** @brief Print a phase's VM metrics; arena shown as a single "resident / total" string so it aligns. */
void print_row(std::string_view phase, const Snapshot& s)
{
  std::string arena = std::format("{} / {}", s.arena_resident_pages, s.arena_total_pages);
  std::println("{:<13} {:>13} {:>13} {:>15} {:>20}", phase, s.minor_faults, s.major_faults, s.rss_pages, arena);
}

void print_strip(std::string_view title, const vm_region_t& arena)
{
  constexpr std::size_t kLineLen = 64;
  const std::size_t page_size = sysconf(_SC_PAGESIZE);
  const std::size_t len = arena.end - arena.start;
  std::string map(len / page_size, '?');
  const std::size_t n = vm_residency_map(reinterpret_cast<void*>(arena.start), len, map.data(), map.size());

  std::println("\n{} (# = resident page, . = not):", title);

  for (auto i{0uz}; i < n; i += kLineLen)
  {
    std::println("  {:>4}: {}", i, std::string_view(map).substr(i, std::min<std::size_t>(kLineLen, n - 1)));
  }
}

/** @brief Field-by-field after - before (for the summary "delta" row). */
Snapshot delta(const Snapshot& before, const Snapshot& after)
{
  return {.minor_faults = after.minor_faults - before.minor_faults,
          .major_faults = after.major_faults - before.major_faults,
          .rss_pages = after.rss_pages - before.rss_pages,
          .arena_resident_pages = after.arena_resident_pages - before.arena_resident_pages,
          .arena_total_pages = after.arena_total_pages - before.arena_total_pages};
}

} // namespace

int main()
{
  constexpr std::size_t kIterations = 20000;
  constexpr std::size_t kAllocSize = 64;

  // Snapshot before the allocator exists (no arena yet).
  const Snapshot baseline = capture(std::nullopt);

  // Create the allocator and locate its arena from a probe allocation (a pointer INTO it).
  mem_allocator_t* a = mem_create(MEM_BACKEND_ID_SLAB);

  void* probe = mem_alloc(a, kAllocSize);

  const std::optional<vm_region_t> arena = find_region(probe);
  print_strip("after create", *arena);

  const Snapshot after_create = capture(arena);
  std::vector<void*> ptrs;
  ptrs.reserve(kIterations + 1);
  ptrs.push_back(probe);

  // Touch the arena: each first-written page faults in a zeroed frame (minor fault).
  for (std::size_t i = 0; i < kIterations; i++)
  {
    void* p = mem_alloc(a, kAllocSize);
    if (p != nullptr)
    {
      std::memset(p, 0xAB, kAllocSize);
      ptrs.push_back(p);
    }
  }

  const Snapshot after_fill = capture(arena);
  print_strip("after fill", *arena);

  for (void* p : ptrs)
  {
    mem_free(a, p);
  }

  const Snapshot after_free = capture(arena);
  print_strip("after free", *arena);

  const std::array phases{
      Phase{"baseline", baseline},                 // before the allocator exists (no arena)
      Phase{"after create", after_create},         // arena mmap'd: mapped, barely resident
      Phase{"after fill", after_fill},             // arena touched: pages faulted in
      Phase{"after free", after_free},             // arena free'd: pages returned
      Phase{"delta", delta(baseline, after_free)}, // summary: net change over the run
  };

  print_header();
  for (const auto& [label, snapshot] : phases)
  {
    print_row(label, snapshot);
  }

  if (arena.has_value())
  {
    std::println("\narena VMA [{:#x}, {:#x}) {} {} {} KiB ({} pages)",
                 arena->start,
                 arena->end,
                 arena->permissions,
                 arena->anonymous ? "anon" : "file",
                 (arena->end - arena->start) / 1024,
                 after_fill.arena_total_pages);
  }

  mem_destroy(a);
  return 0;
}
