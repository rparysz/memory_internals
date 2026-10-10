#include "mem/allocator.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <unistd.h>
#include <vector>

// ---------------------------------------------------------------------------
// Contract suite: runs against EVERY backend. Only backend-agnostic behaviour
// goes here (valid, aligned, non-overlapping, freeable). Anything whose value
// depends on the strategy (e.g. bytes_mapped) lives in a per-backend fixture.
// ---------------------------------------------------------------------------
class AllocatorParamTest : public ::testing::TestWithParam<mem_backend_id_t>
{
protected:
  mem_allocator_t* mAllocator = nullptr;

  void SetUp() override
  {
    mAllocator = mem_create(GetParam());
    ASSERT_NE(mAllocator, nullptr);
  }

  void TearDown() override
  {
    EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
    mem_destroy(mAllocator);
  }
};

INSTANTIATE_TEST_SUITE_P(Backends,
                         AllocatorParamTest,
                         ::testing::Values(MEM_BACKEND_ID_MMAP, MEM_BACKEND_ID_FREELIST),
                         [](const auto& info)
                         {
                           switch (info.param)
                           {
                             case MEM_BACKEND_ID_MMAP:
                               return "mmap";
                             case MEM_BACKEND_ID_FREELIST:
                               return "freelist";
                             default:
                               return "unknown";
                           }
                         });

TEST_P(AllocatorParamTest, Roundtrip)
{
  constexpr std::size_t kAlign = alignof(std::max_align_t);
  constexpr std::size_t kReqSize = 64;

  void* p = mem_alloc(mAllocator, kReqSize);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % kAlign, 0u);
  ASSERT_EQ(mem_live_allocations(mAllocator), 1u);

  // The whole requested span must be writable (would fault / corrupt otherwise).
  std::memset(p, 0xAB, kReqSize);
  EXPECT_EQ(static_cast<uint8_t*>(p)[0], 0xAB);
  EXPECT_EQ(static_cast<uint8_t*>(p)[kReqSize - 1], 0xAB);

  mem_free(mAllocator, p);
  EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
}

TEST_P(AllocatorParamTest, ZeroSizeReturnsNull)
{
  EXPECT_EQ(mem_alloc(mAllocator, 0), nullptr);
  EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
}

TEST_P(AllocatorParamTest, FreeNullIsNoop)
{
  void* p = mem_alloc(mAllocator, 32);
  ASSERT_NE(p, nullptr);

  mem_free(mAllocator, nullptr); // must be a no-op
  EXPECT_EQ(mem_live_allocations(mAllocator), 1u);

  mem_free(mAllocator, p);
  EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
}

// Many blocks live at once must not alias. Each gets a distinct byte pattern;
// if two blocks overlapped, a later write would corrupt an earlier one and the
// read-back would fail. (256 x 128 B = 32 KB of payload — fits the freelist's
// 1 MiB arena.)
TEST_P(AllocatorParamTest, ManyIndependentBlocks)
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

  for (std::size_t i = 0; i < kCount; ++i)
  {
    const auto expected = static_cast<uint8_t>(i & 0xFF);
    EXPECT_EQ(blocks[i][0], expected) << "block " << i << " corrupted at front";
    EXPECT_EQ(blocks[i][kBlock - 1], expected) << "block " << i << " corrupted at back";
  }

  for (uint8_t* p : blocks)
  {
    mem_free(mAllocator, p);
  }
  EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
}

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

// ---------------------------------------------------------------------------
// freelist-backend-specific: exercises the reuse + double-free machinery that
// only the arena allocator has (the mmap backend munmaps on free instead).
// ---------------------------------------------------------------------------
class FreelistAllocator : public ::testing::Test
{
protected:
  mem_allocator_t* mAllocator = nullptr;

  void SetUp() override
  {
    mAllocator = mem_create(MEM_BACKEND_ID_FREELIST);
    ASSERT_NE(mAllocator, nullptr);
  }

  void TearDown() override
  {
    EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
    mem_destroy(mAllocator);
  }
};

// Freeing the same pointer twice must be rejected (is_free / magic), without
// double-decrementing the live count. Two blocks are live so the second free
// reaches the backend (the orchestrator only short-circuits at live == 0).
TEST_F(FreelistAllocator, DoubleFreeRejected)
{
  void* p1 = mem_alloc(mAllocator, 64);
  void* p2 = mem_alloc(mAllocator, 64);
  ASSERT_NE(p1, nullptr);
  ASSERT_NE(p2, nullptr);
  ASSERT_EQ(mem_live_allocations(mAllocator), 2u);

  mem_free(mAllocator, p1);
  EXPECT_EQ(mem_live_allocations(mAllocator), 1u);

  mem_free(mAllocator, p1); // double free — rejected, count unchanged
  EXPECT_EQ(mem_live_allocations(mAllocator), 1u);

  mem_free(mAllocator, p2);
  EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
}

// After freeing a block, allocating the same size should hand the block back
// (LIFO free list -> first-fit finds the just-freed block), proving reuse
// rather than growth.
TEST_F(FreelistAllocator, BlockReuse)
{
  void* p1 = mem_alloc(mAllocator, 100);
  ASSERT_NE(p1, nullptr);

  mem_free(mAllocator, p1);

  void* p2 = mem_alloc(mAllocator, 100);
  EXPECT_EQ(p2, p1) << "freed block was not reused";

  mem_free(mAllocator, p2);
}

TEST_F(FreelistAllocator, ForwardCoalesce)
{
  void* a = mem_alloc(mAllocator, 100);
  void* b = mem_alloc(mAllocator, 100);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);

  mem_free(mAllocator, b);
  mem_free(mAllocator, a);

  void* big = mem_alloc(mAllocator, 180);
  EXPECT_EQ(big, a) << "a+b did not coalesce";
  mem_free(mAllocator, big);
}

TEST_F(FreelistAllocator, BackwardCoalesce)
{
  void* a = mem_alloc(mAllocator, 100);
  void* b = mem_alloc(mAllocator, 100);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);

  mem_free(mAllocator, a);
  mem_free(mAllocator, b);

  void* big = mem_alloc(mAllocator, 180);
  EXPECT_EQ(big, a) << "a+b did not coalesce";
  mem_free(mAllocator, big);
}

TEST_F(FreelistAllocator, CoalesceReducesFreeBlocks)
{
  mem_stats_t before, after;
  mem_get_stats(mAllocator, &before); // 1 big free block

  void* a = mem_alloc(mAllocator, 100);
  void* b = mem_alloc(mAllocator, 100);
  mem_free(mAllocator, b);
  mem_free(mAllocator, a); // a+b should merge

  mem_get_stats(mAllocator, &after);
  EXPECT_EQ(after.free_blocks, before.free_blocks) << "freed blocks did not coalesce back into the arena";
}
