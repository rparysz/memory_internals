#include "mem/allocator.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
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
                         ::testing::Values(MEM_BACKEND_ID_MMAP,
                                           MEM_BACKEND_ID_FREELIST_BESTFIT,
                                           MEM_BACKEND_ID_FREELIST_FIRSTFIT,
                                           MEM_BACKEND_ID_FREELIST_WORSTFIT,
                                           MEM_BACKEND_ID_BUDDY,
                                           MEM_BACKEND_ID_SLAB,
                                           MEM_BACKEND_ID_TCACHE),
                         [](const auto& info)
                         {
                           switch (info.param)
                           {
                             case MEM_BACKEND_ID_MMAP:
                               return "mmap";
                             case MEM_BACKEND_ID_FREELIST_FIRSTFIT:
                               return "freelist_first_fit";
                             case MEM_BACKEND_ID_FREELIST_BESTFIT:
                               return "freelist_best_fit";
                             case MEM_BACKEND_ID_FREELIST_WORSTFIT:
                               return "freelist_worst_fit";
                             case MEM_BACKEND_ID_BUDDY:
                               return "buddy";
                             case MEM_BACKEND_ID_SLAB:
                               return "slab";
                             case MEM_BACKEND_ID_TCACHE:
                               return "tcache";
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
