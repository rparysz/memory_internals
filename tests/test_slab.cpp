#include "mem/allocator.h"
#include <gtest/gtest.h>

// ---------------------------------------------------------------------------
// slab / size-class backend tests. Increment 1 can only check create/destroy
// (slabs carve lazily on first alloc, stats not wired yet); round-trip and
// refill coverage arrives via the contract suite once alloc/free exist.
// ---------------------------------------------------------------------------
TEST(SlabAllocator, CreateDestroy)
{
  mem_allocator_t* a = mem_create(MEM_BACKEND_ID_SLAB);
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(mem_live_allocations(a), 0u);
  mem_destroy(a);
}
