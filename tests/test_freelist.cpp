#include "mem/allocator.h"
#include <gtest/gtest.h>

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
    mAllocator = mem_create(MEM_BACKEND_ID_FREELIST_FIRSTFIT);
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
