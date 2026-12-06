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
#include "vm_demo_common.hpp"

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <print>
#include <unistd.h>
#include <vector>

using namespace vmdemo;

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
