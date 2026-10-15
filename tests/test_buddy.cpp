#include "mem/allocator.h"
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>

// ---------------------------------------------------------------------------
// buddy-backend-specific tests go here (create state, split orders, XOR merge).
// ---------------------------------------------------------------------------
class BuddyAllocator : public ::testing::Test
{
protected:
  mem_allocator_t* mAllocator = nullptr;

  void SetUp() override
  {
    mAllocator = mem_create(MEM_BACKEND_ID_BUDDY);
    ASSERT_NE(mAllocator, nullptr);
  }

  void TearDown() override
  {
    EXPECT_EQ(mem_live_allocations(mAllocator), 0u);
    mem_destroy(mAllocator);
  }
};

// A fresh arena is a single free block (the whole thing), so there is exactly
// one free block and the largest free span equals the total free span.
TEST_F(BuddyAllocator, CreateHasOneFreeBlock)
{
  mem_stats_t stats{};
  mem_get_stats(mAllocator, &stats);

  EXPECT_EQ(stats.free_blocks, 1u);
  EXPECT_EQ(stats.largest_free, stats.total_free);
  EXPECT_GT(stats.total_free, 0u);
}

// Allocating the smallest size from a fresh arena forces a full split from the
// top order down to order 0, leaving exactly one leftover buddy at each of
// orders 0..13 (14 free blocks) with one order-0 block handed out. A bare TEST
// (not the fixture) because free isn't implemented yet, so live won't hit 0.
TEST(BuddyAllocatorSplit, SmallestAllocSplitsFullLadder)
{
  mem_allocator_t* a = mem_create(MEM_BACKEND_ID_BUDDY);
  ASSERT_NE(a, nullptr);

  void* p = mem_alloc(a, 1);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignof(std::max_align_t), 0u);

  mem_stats_t stats{};
  mem_get_stats(a, &stats);
  EXPECT_EQ(mem_live_allocations(a), 1u);
  EXPECT_EQ(stats.free_blocks, 14u); // one buddy left at each of orders 0..13

  mem_destroy(a);
}

// Two smallest allocations off a fresh arena are the two order-0 buddies from
// the split ladder. Freeing both must merge them back up the entire ladder, so
// the arena collapses to a single free block again (largest == total).
TEST_F(BuddyAllocator, BuddiesRecoalesceToWholeArena)
{
  void* p1 = mem_alloc(mAllocator, 1);
  void* p2 = mem_alloc(mAllocator, 1);
  ASSERT_NE(p1, nullptr);
  ASSERT_NE(p2, nullptr);

  mem_free(mAllocator, p2);
  mem_free(mAllocator, p1); // p1+p2 merge -> cascades up to the full arena

  mem_stats_t stats{};
  mem_get_stats(mAllocator, &stats);
  EXPECT_EQ(stats.free_blocks, 1u);
  EXPECT_EQ(stats.largest_free, stats.total_free);
}

// Merge is conditional: a block whose buddy is still allocated must NOT merge.
// Freeing only one of the two live buddies leaves the arena fragmented (more
// than one free block), proving the merge checks the buddy's state.
TEST_F(BuddyAllocator, NoMergeWhileBuddyAllocated)
{
  void* p1 = mem_alloc(mAllocator, 1);
  void* p2 = mem_alloc(mAllocator, 1);
  ASSERT_NE(p1, nullptr);
  ASSERT_NE(p2, nullptr);

  mem_free(mAllocator, p1); // p2 still live -> buddy not free -> no merge

  mem_stats_t stats{};
  mem_get_stats(mAllocator, &stats);
  EXPECT_GT(stats.free_blocks, 1u); // did not collapse to the whole arena

  mem_free(mAllocator, p2); // clean up so the fixture's live == 0 holds
}
