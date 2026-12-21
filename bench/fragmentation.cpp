/**
 *
 * File: fragmentation.cpp
 *
 * Author: Rafal Parysz
 * Date: Sun 11 Oct 2026
 *
 * @brief Implementation of fragmentation
 */

#include "mem/allocator.h"
#include <format>
#include <print>
#include <random>
#include <stddef.h>
#include <string>
#include <vector>

static mem_stats_t run(mem_backend_id_t id)
{
  const auto rounds = 20000uz;
  mem_stats_t stats = {};
  std::mt19937 rng(12345);
  std::uniform_int_distribution<size_t> dist(16, 512);
  std::vector<void*> live;

  auto allocator = mem_create(id);
  mem_get_stats(allocator, &stats);
  size_t threshold = 0.8 * stats.bytes_mapped;

  for (;;)
  {
    size_t size = dist(rng);
    void* ptr = mem_alloc(allocator, size);

    if (!ptr)
    {
      break;
    }

    live.push_back(ptr);
    mem_get_stats(allocator, &stats);

    if ((stats.bytes_mapped - stats.total_free) >= threshold)
    {
      break;
    }
  }

  for (auto i{0uz}; i < rounds; i++)
  {
    if (live.empty())
    {
      continue;
    }

    // free one random live block -> makes a hole
    size_t idx = rng() % live.size();
    mem_free(allocator, live[idx]);
    live[idx] = live.back();
    live.pop_back();

    // alloc one -> policy chooses which hole to fill
    size_t size = dist(rng);
    void* ptr = mem_alloc(allocator, size);

    if (ptr)
    {
      live.push_back(ptr);
    }
  }

  mem_get_stats(allocator, &stats);

  for (void* ptr : live)
  {
    mem_free(allocator, ptr);
  }

  mem_destroy(allocator);
  return stats;
}

int main()
{
  typedef struct
  {
    std::string name;
    mem_backend_id_t id;
  } policy_t;

  std::vector<policy_t> policies = {{"first-fit", MEM_BACKEND_ID_FREELIST_FIRSTFIT},
                                    {"best-fit", MEM_BACKEND_ID_FREELIST_BESTFIT},
                                    {"worst-fit", MEM_BACKEND_ID_FREELIST_WORSTFIT},
                                    {"next-fit", MEM_BACKEND_ID_FREELIST_NEXTFIT},
                                    {"buddy", MEM_BACKEND_ID_BUDDY},
                                    {"slab", MEM_BACKEND_ID_SLAB},
                                    {"tcache", MEM_BACKEND_ID_TCACHE}};

  std::print("{:<10} {:>12} {:>14} {:>12} {:>8} {:>9}\n", "policy", "free_blocks", "largest_free", "total_free", "frag", "int_frag");

  for (const auto& policy : policies)
  {
    mem_stats_t stats = run(policy.id);
    std::string frag = (stats.ext_frag_applicable && stats.total_free)
                           ? std::format("{:.3f}", 1.0 - static_cast<double>(stats.largest_free) / stats.total_free)
                           : "n/a";
    double int_frag = stats.bytes_in_use ? 1.0 - static_cast<double>(stats.bytes_requested) / stats.bytes_in_use : 0.0;
    std::print("{:<10} {:>12} {:>14} {:>12} {:>8} {:>9.3f}\n",
               policy.name,
               stats.free_blocks,
               stats.largest_free,
               stats.total_free,
               frag,
               int_frag);
  }

  return 0;
}
