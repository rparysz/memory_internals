#include "mem/allocator.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <mutex>
#include <queue>
#include <random>
#include <set>
#include <thread>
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
    mAllocator = mem_create(MEM_BACKEND_ID_TCACHE);
    ASSERT_NE(mAllocator, nullptr);
  }

  void TearDown() override
  {
    mem_destroy(mAllocator);
  }

  mem_allocator_t* mAllocator = nullptr;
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
    void* p = mem_alloc(mAllocator, 64);
    ASSERT_NE(p, nullptr);
    EXPECT_TRUE(seen.insert(p).second) << "block re-issued while still live";
  }

  for (void* p : seen)
  {
    mem_free(mAllocator, p);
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
    auto* p = static_cast<unsigned char*>(mem_alloc(mAllocator, kSize));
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
    mem_free(mAllocator, p);
  }
}

// Crossing CACHE_CAP (64) on free forces flush_to_central. The second wave
// must succeed by reusing the flushed/central blocks (no OOM, no leak).
TEST_F(TcacheTest, FlushThenReuse)
{
  std::vector<void*> v;
  for (int i = 0; i < 200; i++)
  {
    void* p = mem_alloc(mAllocator, 48);
    ASSERT_NE(p, nullptr);
    v.push_back(p);
  }

  for (void* p : v)
  {
    mem_free(mAllocator, p); // > CACHE_CAP of frees -> drains to central in batches
  }

  // Second wave: blocks must come back from central, not fresh arena carves.
  for (int i = 0; i < 200; i++)
  {
    ASSERT_NE(mem_alloc(mAllocator, 48), nullptr);
  }
}

// Size-class limits: 0 and anything above MAX_CLASS_SIZE (512) are rejected;
// the exact top class and the smallest class are served.
TEST_F(TcacheTest, RejectZeroAndOversize)
{
  EXPECT_EQ(mem_alloc(mAllocator, 0), nullptr);
  EXPECT_EQ(mem_alloc(mAllocator, 513), nullptr);
  EXPECT_NE(mem_alloc(mAllocator, 512), nullptr); // top class exactly fits
  EXPECT_NE(mem_alloc(mAllocator, 1), nullptr);   // rounds up to the smallest class
}

// A double free must be a safe no-op (the is_free guard), never corruption of
// the thread list. After it, the allocator must keep working.
TEST_F(TcacheTest, DoubleFreeIsSafe)
{
  void* p = mem_alloc(mAllocator, 32);
  ASSERT_NE(p, nullptr);
  mem_free(mAllocator, p);
  mem_free(mAllocator, p); // guarded: refused without re-listing the block

  std::set<void*> seen;
  for (int i = 0; i < 50; i++)
  {
    void* q = mem_alloc(mAllocator, 32);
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
      void* p = mem_alloc(mAllocator, size_dist(rng));
      if (p)
      {
        live.push_back(p);
      }
    }
    else
    {
      std::size_t idx = rng() % live.size();
      mem_free(mAllocator, live[idx]);
      live[idx] = live.back();
      live.pop_back();
    }
  }

  for (void* p : live)
  {
    mem_free(mAllocator, p);
  }
}

TEST_F(TcacheTest, ConcurrentChurn)
{
  constexpr std::size_t kThreads = 8;
  constexpr std::size_t kIters = 50000;
  std::vector<std::thread> threads;
  std::atomic<std::size_t> total_allocs{0}, total_frees{0};

  struct Block
  {
    std::uint8_t* p;
    std::size_t n;
  };

  for (auto t{0uz}; t < kThreads; t++)
  {
    threads.emplace_back(
        [&, t]
        {
          std::mt19937 rng(1000 + t);
          std::uniform_int_distribution<std::size_t> sz(1, 512);
          const std::uint8_t pattern = static_cast<std::uint8_t>(t & 0xFF);
          std::vector<Block> live;
          std::size_t allocs = 0, frees = 0;

          auto verifyAndFree = [&](const Block& b)
          {
            bool ok = true;
            for (auto i{0uz}; i < b.n; i++)
            {
              if (b.p[i] != pattern)
              {
                ok = false;
              }
            }

            EXPECT_TRUE(ok) << "block content clobbered -> allocator handed it to two threads";
            mem_free(mAllocator, b.p);
            frees++;
          };

          for (auto i{0uz}; i < kIters; i++)
          {
            if (live.empty() || (rng() & 1))
            {
              std::size_t n = sz(rng);
              auto* p = static_cast<std::uint8_t*>(mem_alloc(mAllocator, n));
              if (p)
              {
                std::memset(p, t & 0xFF, n);
                live.push_back({p, n});
                allocs++;
              }
            }
            else
            {
              std::size_t idx = rng() % live.size();
              verifyAndFree(live[idx]);
              live[idx] = live.back();
              live.pop_back();
            }
          }

          for (const auto& block : live)
          {
            verifyAndFree(block);
          }

          total_allocs += allocs;
          total_frees += frees;
        });
  }

  for (auto& th : threads)
  {
    th.join();
  }

  EXPECT_EQ(total_allocs.load(), total_frees.load());
}

// A block allocated by one thread is freed by ANOTHER (producer -> consumer via a
// shared queue). free() lands the block in the FREEING thread's cache, so this proves
// that cross-thread hand-off and reclamation stay correct and uncorrupted. The producer
// stamps a known pattern; the consumer verifies it before freeing (catches aliasing).
TEST_F(TcacheTest, CrossThreadFree)
{
  constexpr std::size_t kBlocks = 20000;
  constexpr std::size_t kSize = 64;
  constexpr std::uint8_t kPattern = 0xAB;

  std::mutex m;
  std::queue<std::uint8_t*> q;
  std::atomic<bool> done{false};
  std::atomic<std::size_t> produced{0}, consumed{0};

  std::thread producer(
      [&]
      {
        for (auto i{0uz}; i < kBlocks; i++)
        {
          auto* p = static_cast<std::uint8_t*>(mem_alloc(mAllocator, kSize));
          if (p)
          {
            std::memset(p, kPattern, kSize);
            {
              std::lock_guard<std::mutex> lk(m);
              q.push(p);
            }
            produced++;
          }
        }
        done = true;
      });

  std::thread consumer(
      [&]
      {
        for (;;)
        {
          std::uint8_t* p = nullptr;
          {
            std::lock_guard<std::mutex> lk(m);
            if (!q.empty())
            {
              p = q.front();
              q.pop();
            }
          }

          if (p)
          {
            bool ok = true;
            for (auto i{0uz}; i < kSize; i++)
            {
              if (p[i] != kPattern)
              {
                ok = false;
                break;
              }
            }
            EXPECT_TRUE(ok) << "cross-thread block clobbered";
            mem_free(mAllocator, p);
            consumed++;
          }
          else if (done.load())
          {
            // No work in hand and producer is finished: stop once the queue is truly drained.
            std::lock_guard<std::mutex> lk(m);
            if (q.empty())
            {
              break;
            }
          }
        }
      });

  producer.join();
  consumer.join();

  EXPECT_EQ(produced.load(), consumed.load());
}

// Waves of short-lived threads that each alloc/free then EXIT, so every thread fires its
// cache_destructor (flush -> unregister -> os_unmap) while new threads concurrently
// register_cache. This is the sharpest stress of the per-thread-cache lifetime machinery
// and the registry. Correctness is proven by the sanitizers (TSan: no race on the
// registry; ASan: no leak/use-after-free) plus not crashing across all waves.
TEST_F(TcacheTest, ThreadsComeAndGo)
{
  constexpr std::size_t kWaves = 20;
  constexpr std::size_t kThreadsPerWave = 8;
  constexpr std::size_t kPerThread = 2000;

  for (auto wave{0uz}; wave < kWaves; wave++)
  {
    std::vector<std::thread> ts;

    for (auto t{0uz}; t < kThreadsPerWave; t++)
    {
      ts.emplace_back(
          [&]
          {
            std::vector<void*> live;
            for (auto i{0uz}; i < kPerThread; i++)
            {
              if (void* p = mem_alloc(mAllocator, 64))
              {
                live.push_back(p);
              }
            }
            for (void* p : live)
            {
              mem_free(mAllocator, p);
            }
            // thread exits here -> cache_destructor runs on its thread_cache
          });
    }

    for (auto& th : ts)
    {
      th.join();
    }
  }
}
