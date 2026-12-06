/**
 *
 * File: vm_demo_common.hpp
 *
 * Author: Rafal Parysz
 * Date: Sun 06 Dec 2026
 *
 * @brief Interface for vm_demo_common
 */

#ifndef VM_DEMO_COMMON_HPP
#define VM_DEMO_COMMON_HPP

#include "vm/vm_inspect.h"
#include <cstddef>
#include <format>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <unistd.h>

namespace vmdemo {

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
inline std::optional<vm_region_t> find_region(const void* addr)
{
  vm_region_t r;
  if (vm_find_region(addr, &r))
  {
    return r;
  }
  return std::nullopt;
}

/** @brief Capture a snapshot; pass the arena region once it is known (nullopt before create). */
inline Snapshot capture(const std::optional<vm_region_t>& arena)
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

inline void print_header()
{
  std::println("(absolute values at each phase; minor/major faults are cumulative since process start;");
  std::println(" arena column = resident / total pages of the arena -- how much of it is backed by RAM)\n");
  std::println("{:<13} {:>13} {:>13} {:>15} {:>20}", "phase", "minor faults", "major faults", "process RSS(pg)", "arena resident/mapped");
}

/** @brief Print a phase's VM metrics; arena shown as a single "resident / total" string so it aligns. */
inline void print_row(std::string_view phase, const Snapshot& s)
{
  std::string arena = std::format("{} / {}", s.arena_resident_pages, s.arena_total_pages);
  std::println("{:<13} {:>13} {:>13} {:>15} {:>20}", phase, s.minor_faults, s.major_faults, s.rss_pages, arena);
}

inline void print_strip(std::string_view title, const vm_region_t& arena)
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
inline Snapshot delta(const Snapshot& before, const Snapshot& after)
{
  return {.minor_faults = after.minor_faults - before.minor_faults,
          .major_faults = after.major_faults - before.major_faults,
          .rss_pages = after.rss_pages - before.rss_pages,
          .arena_resident_pages = after.arena_resident_pages - before.arena_resident_pages,
          .arena_total_pages = after.arena_total_pages - before.arena_total_pages};
}

} // namespace vmdemo

#endif /* VM_DEMO_COMMON_HPP */
