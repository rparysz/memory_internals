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

#include <cstddef>
#include <cstring>
#include <print>

namespace {

constexpr std::size_t kIterations = 20000;
constexpr std::size_t kAllocSize = 64;
constexpr std::size_t kPageSize = 4096;

/** @brief All the VM metrics at one instant. arena_* are 0 when no arena is known yet. */
struct Snapshot
{
  std::size_t minor_faults;
  std::size_t major_faults;
  std::size_t rss_pages;
  std::size_t arena_resident_pages;
  std::size_t arena_total_pages;
};

/** @brief Capture a snapshot; pass the arena region once it is known (nullptr before create). */
Snapshot capture(const vm_region_t* arena)
{
  Snapshot s{vm_minor_faults(), vm_major_faults(), vm_rss_resident_pages(), 0, 0};

  if (arena != nullptr)
  {
    const std::size_t len = arena->end - arena->start;
    s.arena_resident_pages = vm_resident_pages_in(reinterpret_cast<void*>(arena->start), len);
    s.arena_total_pages = len / kPageSize;
  }

  return s;
}

void print_header()
{
  std::println("{:<10} {:>9} {:>9} {:>11} {:>14}",
               "phase", "d-minflt", "d-majflt", "d-rss(pg)", "d-arena-res");
}

/** @brief Print the CHANGE each phase caused: after - before, for every metric. Turns the
 *         cumulative fault counters into per-phase deltas so they line up with the (snapshot)
 *         RSS/arena numbers -- all four columns then read as "what this phase did". */
void print_delta(const char* phase, const Snapshot& before, const Snapshot& after)
{
  std::println("{:<10} {:>9} {:>9} {:>11} {:>14}",
               phase,
               after.minor_faults - before.minor_faults,
               after.major_faults - before.major_faults,
               after.rss_pages - before.rss_pages,
               after.arena_resident_pages - before.arena_resident_pages);
}

} // namespace

int main()
{
  // Snapshot before the allocator exists (no arena yet).
  const Snapshot baseline = capture(nullptr);

  // Create the allocator and locate its arena from a probe allocation (a pointer INTO it).
  mem_allocator_t* a = mem_create(MEM_BACKEND_ID_SLAB);
  void* probe = mem_alloc(a, kAllocSize);

  vm_region_t arena = {};
  const bool found = vm_find_region(probe, &arena);
  const vm_region_t* arena_ptr = found ? &arena : nullptr;

  const Snapshot after_create = capture(arena_ptr);

  // Touch the arena: each first-written page faults in a zeroed frame (minor fault).
  for (std::size_t i = 0; i < kIterations; i++)
  {
    void* p = mem_alloc(a, kAllocSize);
    if (p != nullptr)
    {
      std::memset(p, 0xAB, kAllocSize);
    }
  }

  const Snapshot after_fill = capture(arena_ptr);

  print_header();
  print_delta("create", baseline, after_create);   // mmap the arena (mapped, barely resident)
  print_delta("fill", after_create, after_fill);    // touch it -> pages fault in

  if (found)
  {
    std::println("\narena VMA [{:#x}, {:#x}) {} {} {} KiB ({} pages)",
                 arena.start,
                 arena.end,
                 arena.permissions,
                 arena.anonymous ? "anon" : "file",
                 (arena.end - arena.start) / 1024,
                 after_fill.arena_total_pages);
  }

  mem_destroy(a);
  return 0;
}
