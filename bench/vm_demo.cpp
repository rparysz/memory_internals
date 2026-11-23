/**
 *
 * File: vm_demo.cpp
 *
 * Author: Rafal Parysz
 * Date: Mon 23 Nov 2026
 *
 * @brief Implementation of vm_demo
 */

#include "mem/allocator.h"
#include "vm/vm_inspect.h"
#include <cstddef>
#include <cstring>
#include <print>
#include <stddef.h>
#include <unistd.h>

int main()
{
  constexpr size_t kInterations = 20000;
  constexpr size_t kAllocSize = 64;

  std::size_t min0 = vm_minor_faults();
  std::size_t maj0 = vm_major_faults();
  std::size_t resi_pages0 = vm_rss_resident_pages();
  std::size_t resi_bytes0 = resi_pages0 * sysconf(_SC_PAGESIZE);

  std::println("baseline - resident pages = {}, resident bytes = {}, minor faults = {}, major faults = {}", resi_pages0, resi_bytes0, min0, maj0);

  auto* a = mem_create(MEM_BACKEND_ID_SLAB);

  for (auto i{0uz}; i < kInterations; i++)
  {
    auto* p = mem_alloc(a, kAllocSize);

    if (p)
    {
      std::memset(p, 0xAB, kAllocSize);
    }
  }

  std::size_t min1 = vm_minor_faults();
  std::size_t maj1 = vm_major_faults();
  std::size_t resi_pages1 = vm_rss_resident_pages();
  std::size_t resi_bytes1 = resi_pages1 * sysconf(_SC_PAGESIZE);

  std::println("after fill - resident pages = {}, resident bytes = {}, minor faults = {}, major faults = {}",
               resi_pages1 - resi_pages0,
               resi_bytes1 - resi_bytes0,
               min1 - min0,
               maj1 - maj0);
}
