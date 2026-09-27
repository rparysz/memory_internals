#include "mem/allocator.h"
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>

class MemAllocator : public ::testing::Test
{
protected:
  mem_allocator* mAllocator = nullptr;

  void SetUp() override
  {
    mAllocator = mem_create();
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

  void* p = mem_alloc(mAllocator, kReqSize);
  ASSERT_NE(p, nullptr);
  ASSERT_EQ(mem_live_allocations(mAllocator), 1u);
  ASSERT_EQ(mem_bytes_mapped(mAllocator), kReqSize);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % kAlign, 0u);

  EXPECT_EQ(mem_alloc(mAllocator, 0), nullptr);
  ASSERT_EQ(mem_live_allocations(mAllocator), 1u);
  ASSERT_EQ(mem_bytes_mapped(mAllocator), kReqSize);

  mem_free(mAllocator, p);
}
