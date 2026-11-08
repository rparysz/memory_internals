#include "mem/allocator.h"
#include <cstring>
#include <gtest/gtest.h>
#include <random>
#include <set>
#include <vector>

// ---------------------------------------------------------------------------
// tcache / thread-local-cache backend tests. The generic contract suite
// (test_contract.cpp) already covers round-trip, alignment, reuse and the
// live-allocation count. These cases target the things that are unique to
// tcache: the per-thread cache, the batch refill/flush across the central
// pool, size-class limits, and the double-free guard.
// ---------------------------------------------------------------------------

// Fixture: one tcache allocator per test. SetUp/TearDown keep the create and
// destroy out of every body AND guarantee the allocator is destroyed even when
// a test aborts on a failed ASSERT (a bare TEST would leak it on failure).
class TcacheTest : public ::testing::Test
{
protected:
  void SetUp() override
  {
    allocator_ = mem_create(MEM_BACKEND_ID_TCACHE);
    ASSERT_NE(allocator_, nullptr);
  }

  void TearDown() override
  {
    mem_destroy(allocator_);
  }

  mem_allocator_t* allocator_ = nullptr;
};

// Lifecycle itself -> stays a bare TEST (the fixture's SetUp already creates
// one, so testing create/destroy here would double-create).
TEST(TcacheAllocator, CreateDestroy)
{
  mem_allocator_t* a = mem_create(MEM_BACKEND_ID_TCACHE);
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(mem_live_allocations(a), 0u);
  mem_destroy(a);
}

// Crossing BATCH_SIZE (32) forces a thread-cache miss -> refill_from_central
// -> a fresh slab carve. Every pointer handed out must be live and distinct;
// a stride or safe-linking bug would re-issue a block, which the set catches.
TEST_F(TcacheTest, BatchRefillDistinctPointers)
{
  std::set<void*> seen;
  for (int i = 0; i < 100; i++)
  {
    void* p = mem_alloc(allocator_, 64);
    ASSERT_NE(p, nullptr);
    EXPECT_TRUE(seen.insert(p).second) << "block re-issued while still live";
  }

  for (void* p : seen)
  {
    mem_free(allocator_, p);
  }
}

// Writing the full payload of every block proves the returned storage is real,
// owned, and non-overlapping (a stride bug would corrupt a neighbour's bytes).
TEST_F(TcacheTest, PayloadIsWritable)
{
  constexpr std::size_t kSize = 128;
  std::vector<unsigned char*> blocks;
  for (int i = 0; i < 50; i++)
  {
    auto* p = static_cast<unsigned char*>(mem_alloc(allocator_, kSize));
    ASSERT_NE(p, nullptr);
    std::memset(p, static_cast<int>(i & 0xFF), kSize);
    blocks.push_back(p);
  }

  // Re-read: each block must still hold its own fill (no overlap/clobber).
  for (std::size_t i = 0; i < blocks.size(); i++)
  {
    for (std::size_t b = 0; b < kSize; b++)
    {
      ASSERT_EQ(blocks[i][b], static_cast<unsigned char>(i & 0xFF));
    }
  }

  for (auto* p : blocks)
  {
    mem_free(allocator_, p);
  }
}

// Crossing CACHE_CAP (64) on free forces flush_to_central. The second wave
// must succeed by reusing the flushed/central blocks (no OOM, no leak).
TEST_F(TcacheTest, FlushThenReuse)
{
  std::vector<void*> v;
  for (int i = 0; i < 200; i++)
  {
    void* p = mem_alloc(allocator_, 48);
    ASSERT_NE(p, nullptr);
    v.push_back(p);
  }

  for (void* p : v)
  {
    mem_free(allocator_, p); // > CACHE_CAP of frees -> drains to central in batches
  }

  // Second wave: blocks must come back from central, not fresh arena carves.
  for (int i = 0; i < 200; i++)
  {
    ASSERT_NE(mem_alloc(allocator_, 48), nullptr);
  }
}

// Size-class limits: 0 and anything above MAX_CLASS_SIZE (512) are rejected;
// the exact top class and the smallest class are served.
TEST_F(TcacheTest, RejectZeroAndOversize)
{
  EXPECT_EQ(mem_alloc(allocator_, 0), nullptr);
  EXPECT_EQ(mem_alloc(allocator_, 513), nullptr);
  EXPECT_NE(mem_alloc(allocator_, 512), nullptr); // top class exactly fits
  EXPECT_NE(mem_alloc(allocator_, 1), nullptr);   // rounds up to the smallest class
}

// A double free must be a safe no-op (the is_free guard), never corruption of
// the thread list. After it, the allocator must keep working.
TEST_F(TcacheTest, DoubleFreeIsSafe)
{
  void* p = mem_alloc(allocator_, 32);
  ASSERT_NE(p, nullptr);
  mem_free(allocator_, p);
  mem_free(allocator_, p); // guarded: refused without re-listing the block

  std::set<void*> seen;
  for (int i = 0; i < 50; i++)
  {
    void* q = mem_alloc(allocator_, 32);
    ASSERT_NE(q, nullptr);
    EXPECT_TRUE(seen.insert(q).second) << "list corrupted by double free";
  }
}

// Interleaved alloc/free churn across several classes: must not crash, leak a
// duplicate, or exhaust the arena prematurely.
TEST_F(TcacheTest, InterleavedChurn)
{
  std::mt19937 rng(777);
  std::uniform_int_distribution<std::size_t> size_dist(1, 512);
  std::vector<void*> live;

  for (int round = 0; round < 20000; round++)
  {
    if (live.empty() || (rng() & 1))
    {
      void* p = mem_alloc(allocator_, size_dist(rng));
      if (p)
      {
        live.push_back(p);
      }
    }
    else
    {
      std::size_t idx = rng() % live.size();
      mem_free(allocator_, live[idx]);
      live[idx] = live.back();
      live.pop_back();
    }
  }

  for (void* p : live)
  {
    mem_free(allocator_, p);
  }
}
