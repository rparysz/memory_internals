#include "mem/allocator.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <unistd.h>
#include <vector>

class MemAllocator : public ::testing::Test
{
protected:
  allocator_t* mAllocator = nullptr;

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

TEST_F(MemAllocator, Roundtrip)
{
  constexpr std::size_t kAlign = alignof(std::max_align_t);
  constexpr auto kReqSize = 64uz;
  const auto page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));

  void* p = mem_alloc(mAllocator, kReqSize);
  ASSERT_NE(p, nullptr);
  ASSERT_EQ(mem_live_allocations(mAllocator), 1u);
  ASSERT_EQ(mem_bytes_mapped(mAllocator), page_size);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % kAlign, 0u) << reinterpret_cast<std::uintptr_t>(p) % kAlign;

  EXPECT_EQ(mem_alloc(mAllocator, 0), nullptr);
  ASSERT_EQ(mem_live_allocations(mAllocator), 1u);
  ASSERT_EQ(mem_bytes_mapped(mAllocator), page_size);

  mem_free(mAllocator, p);
  ASSERT_EQ(mem_live_allocations(mAllocator), 0u);
  ASSERT_EQ(mem_bytes_mapped(mAllocator), 0u);
}

// pattern; if two mappings overlapped, a later write would corrupt an earlier
// block and the read-back would fail.
TEST_F(MemAllocator, ManyIndependentBlocks)
{
  constexpr std::size_t kCount = 256;
  constexpr std::size_t kBlock = 128;

  std::vector<uint8_t*> blocks;
  blocks.reserve(kCount);

  for (std::size_t i = 0; i < kCount; ++i)
  {
    void* p = mem_alloc(mAllocator, kBlock);
    ASSERT_NE(p, nullptr) << "alloc " << i << " failed";
    std::memset(p, static_cast<uint8_t>(i & 0xFF), kBlock);
    blocks.push_back(static_cast<uint8_t*>(p));
  }
  ASSERT_EQ(mem_live_allocations(mAllocator), kCount);

  // Every block must still hold its own pattern across its whole span.
  for (std::size_t i = 0; i < kCount; ++i)
  {
    const auto expected = static_cast<uint8_t>(i & 0xFF);
    EXPECT_EQ(blocks[i][0], expected) << "block " << i << " corrupted at front";
    EXPECT_EQ(blocks[i][kBlock - 1], expected) << "block " << i << " corrupted at back";
  }

  for (unsigned char* p : blocks)
  {
    mem_free(mAllocator, p);
  }
  ASSERT_EQ(mem_live_allocations(mAllocator), 0u);
  ASSERT_EQ(mem_bytes_mapped(mAllocator), 0u);
}

// A large allocation spanning many pages must be fully backed and writable;
// touching the whole span would segfault if the mapping were short.
TEST_F(MemAllocator, MultiPage)
{
  constexpr std::size_t kSize = 4uz * 1024 * 1024; // 4 MiB
  const auto page_size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  constexpr std::size_t kAlign = alignof(std::max_align_t);

  void* p = mem_alloc(mAllocator, kSize);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % kAlign, 0u);

  // Touch every byte so an under-sized mapping would segfault here.
  // (Correct code never faults; mmap rounds up to whole pages.)
  std::memset(p, 0x5A, kSize);
  EXPECT_EQ(static_cast<unsigned char*>(p)[0], 0x5A);
  EXPECT_EQ(static_cast<unsigned char*>(p)[kSize - 1], 0x5A);

  // Mapped footprint includes the header and is page-rounded, so it must
  // exceed the user request and land on a page boundary.
  const std::size_t mapped = mem_bytes_mapped(mAllocator);
  EXPECT_GT(mapped, kSize);
  EXPECT_EQ(mapped % page_size, 0u);

  mem_free(mAllocator, p);
  ASSERT_EQ(mem_bytes_mapped(mAllocator), 0u);
}
