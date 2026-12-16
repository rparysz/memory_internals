/**
 * File: slab_huge_demo.cpp
 * Author: Rafal Parysz
 * Date: Tue 16 Dec 2026
 *
 * @brief Phase C / G1 confirmation: prove the slab allocator's arena is actually backed by
 *        2 MiB transparent huge pages when created as MEM_BACKEND_ID_SLAB_HUGE, read from the
 *        INSIDE of the running allocator via vm_smaps_for (not from a synthetic mmap).
 *
 *        For each variant we allocate+touch a few MiB of blocks (THP collapses lazily, only on
 *        fault, and only across 2 MiB-aligned regions), then locate the arena VMA from a probe
 *        pointer and read its smaps fields. The tell:
 *          - normal slab  -> anon_huge = 0,  kernel_page = 4     (ordinary 4 KiB pages)
 *          - huge slab    -> anon_huge > 0,  kernel_page = 4     (THP: transparent, so the VMA
 *                                                                 still reports a 4 KiB base size)
 *        (A 1 MiB arena is below the huge-page size and can never go huge, which is why the huge
 *         variant uses a larger arena -- see SLAB_HUGE_ARENA_SIZE.)
 */

#include "mem/allocator.h"
#include "vm/vm_inspect.h"

#include <cstddef>
#include <cstring>
#include <print>
#include <vector>

namespace
{

// Allocate+touch up to kMaxBlocks blocks so a 2 MiB-aligned span of the arena faults in and can
// collapse to a huge page. Blocks are 256 B; the loop stops early when the arena is exhausted.
constexpr std::size_t kBlockSize = 256;
constexpr std::size_t kMaxBlocks = 12000; // ~3 MiB touched (enough to cover one aligned 2 MiB page)

void probe_backend(const char* label, mem_backend_id_t id)
{
  mem_allocator_t* a = mem_create(id);
  if (a == nullptr)
  {
    std::println("{:<12} mem_create failed", label);
    return;
  }

  std::vector<void*> ptrs;
  ptrs.reserve(kMaxBlocks);
  void* probe = nullptr;

  for (std::size_t i = 0; i < kMaxBlocks; i++)
  {
    void* p = mem_alloc(a, kBlockSize);
    if (p == nullptr)
    {
      break; // arena exhausted (normal slab's 1 MiB fills well before kMaxBlocks)
    }
    std::memset(p, 0xAB, kBlockSize); // first-touch -> fault the page in
    if (probe == nullptr)
    {
      probe = p;
    }
    ptrs.push_back(p);
  }

  vm_smaps_t s{};
  if (probe != nullptr && vm_smaps_for(probe, &s))
  {
    std::println("{:<12} size={:>7} kB  rss={:>7} kB  anon_huge={:>7} kB  kernel_page={} kB   -> {}",
                 label,
                 s.size_kb,
                 s.rss_kb,
                 s.anon_huge_kb,
                 s.kernel_page_kb,
                 s.anon_huge_kb > 0 ? "HUGE (THP)" : "4K pages");
  }
  else
  {
    std::println("{:<12} vm_smaps_for failed (probe={})", label, probe);
  }

  for (void* p : ptrs)
  {
    mem_free(a, p);
  }
  mem_destroy(a);
}

} // namespace

int main()
{
  std::println("slab arena page backing, read via vm_smaps_for from inside the allocator:\n");
  probe_backend("slab 4K", MEM_BACKEND_ID_SLAB);
  probe_backend("slab HUGE", MEM_BACKEND_ID_SLAB_HUGE);
  return 0;
}
