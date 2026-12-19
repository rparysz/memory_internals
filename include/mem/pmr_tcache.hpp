/**
 *
 * File: pmr_tcache.hpp
 *
 * Author: Rafal Parysz
 * Date: Sat 19 Dec 2026
 *
 * @brief A std::pmr::memory_resource backed by this project's tcache allocator.
 */

#ifndef MEM_PMR_TCACHE_HPP
#define MEM_PMR_TCACHE_HPP

#include "mem/allocator.h"
#include <cstddef>
#include <memory_resource>
#include <new>

namespace meminternals {

/**
 * @brief std::pmr::memory_resource that routes small requests to the tcache allocator.
 *        Small, <=16-byte-aligned requests go to the tcache; everything else to an upstream
 *        resource. pmr passes the size+alignment back to do_deallocate, so the same predicate
 *        routes both ends -- no per-block header needed (unlike the C free() shim).
 */
class TcacheResource : public std::pmr::memory_resource
{
public:
  /** @brief Create the backing tcache; @p upstream serves what the tcache cannot. */
  explicit TcacheResource(std::pmr::memory_resource* upstream = std::pmr::new_delete_resource())
      : mAlloc(mem_create(MEM_BACKEND_ID_TCACHE))
      , mUpstream(upstream)
  {
    if (mAlloc == nullptr)
    {
      throw std::bad_alloc();
    }
  }

  /** @brief Release the backing tcache allocator. */
  ~TcacheResource() override
  {
    mem_destroy(mAlloc);
  }

  TcacheResource(const TcacheResource&) = delete;
  TcacheResource operator=(const TcacheResource&) = delete;

  /** @brief The backing tcache handle, for inspecting its stats (e.g. mem_live_allocations). */
  mem_allocator_t* handle() const
  {
    return mAlloc;
  }

private:
  static constexpr std::size_t kMaxSmall = 512;                       ///< largest request the tcache serves
  static constexpr std::size_t kMaxAlign = alignof(std::max_align_t); ///< alignment the tcache guarantees (16)
  mem_allocator_t* mAlloc;                                            ///< the backing tcache allocator
  std::pmr::memory_resource* mUpstream;                               ///< fallback for non-fitting requests

  /** @brief True if the request fits the tcache: small enough and within its 16-byte alignment. */
  bool ours(std::size_t bytes, std::size_t align)
  {
    return bytes <= kMaxSmall && align <= kMaxAlign;
  }

  /** @brief Serve from the tcache when ours(), else forward upstream. Throws bad_alloc on failure. */
  void* do_allocate(std::size_t bytes, std::size_t align) override
  {
    if (ours(bytes, align))
    {
      void* p = mem_alloc(mAlloc, bytes);
      if (p == nullptr)
      {
        throw std::bad_alloc();
      }

      return p;
    }

    return mUpstream->allocate(bytes, align);
  }

  /** @brief Route the free to wherever do_allocate got it, by the same ours() test. */
  void do_deallocate(void* p, std::size_t bytes, std::size_t align) override
  {
    if (ours(bytes, align))
    {
      mem_free(mAlloc, p);
    }
    else
    {
      mUpstream->deallocate(p, bytes, align);
    }
  }

  /** @brief Stateful resource: equal only to itself (memory from it is freeable only by it). */
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
  {
    return this == &other;
  }
};
} // namespace meminternals

#endif /* MEM_PMR_TCACHE_HPP */
