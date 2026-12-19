/**
 *
 * File: pmr_demo.cpp
 *
 * Author: Rafal Parysz
 * Date: Sat 19 Dec 2026
 *
 * @brief Demo: drive a std::pmr::list through TcacheResource so its node allocations
 *        (each small enough for a tcache size class) are served by this project's allocator,
 *        and show the live count rise with inserts and fall back to zero after clear().
 */

#include "mem/allocator.h"
#include "mem/pmr_tcache.hpp"
#include <list>
#include <print>

int main()
{
  meminternals::TcacheResource res; // pmr resource backed by our tcache
  std::pmr::list<int> lst(&res);    // node-based: each node is a small alloc -> tcache

  // Each push_back allocates one list node through the resource -> mem_alloc on the tcache.
  for (auto i{0uz}; i < 1000; ++i)
  {
    lst.push_back(i);
  }

  std::println("pmr::list size={} live_allocations in tcache={}", lst.size(), mem_live_allocations(res.handle()));
  lst.clear();
  std::println("after clear: live_allocations={}", mem_live_allocations(res.handle()));

  return 0;
}
