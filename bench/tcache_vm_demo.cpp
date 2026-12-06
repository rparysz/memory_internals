/**
 *
 * File: tcache_vm_demo.cpp
 *
 * Author: Rafal Parysz
 * Date: Sun 06 Dec 2026
 *
 * @brief Implementation of tcache_vm_demo
 */

#include "mem/allocator.h"
#include "vm/vm_inspect.h"
#include "vm_demo_common.hpp"
#include <cstddef>
#include <cstring>
#include <latch>
#include <optional>
#include <thread>
#include <vector>

using namespace vmdemo;

struct Shared
{
  mem_allocator_t* allocator;
  void* arena_probe = nullptr;
  std::optional<vm_region_t> arena;
  Snapshot after_fill{};
  std::latch filled{1};
  std::latch go_free{1};
};

void worker(Shared& shared)
{
  constexpr std::size_t kIterations = 20000;
  constexpr std::size_t kAllocSize = 64;
  std::vector<void*> ptrs;
  ptrs.reserve(kIterations);

  for (auto i{0uz}; i < kIterations; i++)
  {
    void* p = mem_alloc(shared.allocator, kAllocSize);

    if (p)
    {
      std::memset(p, 0xAB, kAllocSize);
      ptrs.push_back(p);
    }
  }

  shared.arena_probe = ptrs.front();
  shared.arena = find_region(shared.arena_probe);
  shared.after_fill = capture(shared.arena);

  shared.filled.count_down();
  shared.go_free.wait();

  for (void* ptr : ptrs)
  {
    mem_free(shared.allocator, ptr);
  }
}

int main()
{
  const Snapshot baseline = capture(std::nullopt);
  mem_allocator_t* a = mem_create(MEM_BACKEND_ID_TCACHE);
  Shared shared;

  shared.allocator = a;
  std::thread t(worker, std::ref(shared));

  shared.filled.wait();
  const Snapshot after_fill = capture(shared.arena);
  print_strip("after fill", shared.arena.value());

  shared.go_free.count_down();
  t.join();

  const Snapshot after_exit = capture(shared.arena);
  print_strip("after worker exit", shared.arena.value());

  const std::array phases{
      Phase{"baseline", baseline},
      Phase{"after fill", after_fill},
      Phase{"after exit", after_exit},
      Phase{"delta", delta(baseline, after_exit)},
  };

  print_header();
  for (const auto& [label, snap] : phases)
  {
    print_row(label, snap);
  }

  mem_destroy(shared.allocator);
}
