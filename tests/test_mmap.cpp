#include "mem/allocator.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// mmap-backend-specific: one mmap per allocation, so bytes_mapped tracks the
// page-rounded footprint and a 4 MiB request is fine (no fixed arena cap).
// ---------------------------------------------------------------------------
class MmapAllocator : public ::testing::Test
{
protected:
  mem_allocator_t* mAllocator = nullptr;

  void SetUp() override
  {
    mAllocator = mem_create(MEM_BACKEND_ID_MMAP);
    ASSERT_NE(mAllocator, nullptr);
  }

  void TearDown() override
  {
    EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
    mem_destroy(mAllocator);
  }
};

TEST_F(MmapAllocator, BytesMappedIsPageSize)
{
  const auto page_size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));

  void* p = mem_alloc(mAllocator, 64);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(mem_bytes_mapped(mAllocator), page_size); // 64 + header rounds to one page

  mem_free(mAllocator, p);
  EXPECT_EQ(mem_bytes_mapped(mAllocator), 0u);
}

TEST_F(MmapAllocator, MultiPage)
{
  constexpr std::size_t kSize = 4uz * 1024 * 1024; // 4 MiB
  const auto page_size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  constexpr std::size_t kAlign = alignof(std::max_align_t);

  void* p = mem_alloc(mAllocator, kSize);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % kAlign, 0u);

  // Touch every byte so an under-sized mapping would segfault here.
  std::memset(p, 0x5A, kSize);
  EXPECT_EQ(static_cast<uint8_t*>(p)[0], 0x5A);
  EXPECT_EQ(static_cast<uint8_t*>(p)[kSize - 1], 0x5A);

  const std::size_t mapped = mem_bytes_mapped(mAllocator);
  EXPECT_GT(mapped, kSize);
  EXPECT_EQ(mapped % page_size, 0u);

  mem_free(mAllocator, p);
  EXPECT_EQ(mem_bytes_mapped(mAllocator), 0u);
}
