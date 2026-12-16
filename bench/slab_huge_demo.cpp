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
 *          - normal slab   -> anon_huge = 0,  kernel_page = 4      (ordinary 4 KiB pages)
 *          - THP slab      -> anon_huge > 0,  kernel_page = 4      (transparent: VMA still 4 KiB base)
 *          - hugetlb slab  -> anon_huge = 0,  kernel_page = 2048   (explicit: the VMA *is* 2 MiB-granular)
 *        (A 1 MiB arena is below the huge-page size and can never go huge, which is why the huge
 *         variants use a larger arena -- see SLAB_HUGE_ARENA_SIZE.)
 *
 *        The hugetlb variant needs a pre-reserved pool or mem_create() returns NULL:
 *            sudo sysctl vm.nr_hugepages=64      # 64 x 2 MiB = 128 MiB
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
    // KernelPageSize = 2048 => explicit hugetlb (2 MiB VMA); else AnonHugePages>0 => THP; else 4 KiB.
    const char* backing = (s.kernel_page_kb >= 2048) ? "explicit hugetlb (2M)"
                          : (s.anon_huge_kb > 0)     ? "THP (2M)"
                                                     : "4K pages";
    std::println("{:<12} size={:>7} kB  rss={:>7} kB  anon_huge={:>7} kB  kernel_page={:>4} kB   -> {}",
                 label,
                 s.size_kb,
                 s.rss_kb,
                 s.anon_huge_kb,
                 s.kernel_page_kb,
                 backing);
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
  probe_backend("slab THP", MEM_BACKEND_ID_SLAB_HUGE);
  probe_backend("slab hugetlb", MEM_BACKEND_ID_SLAB_HUGETLB);
  return 0;
}
