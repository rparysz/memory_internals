/**
 *
 * File: tlb_chase.cpp
 *
 * Author: Rafal Parysz
 * Date: Sun 13 Dec 2026
 *
 * @brief Implementation of tlb_chase
 */

#include "vm/vm_inspect.h"
#include <cstddef>
#include <ratio>
#include <sys/mman.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <print>
#include <random>
#include <string_view>
#include <vector>

// One node per cache line: the chase touches a fresh line (and, spread over the working
// set, a fresh page) each hop. 64 B node => hop count == line count.
struct alignas(64) Node
{
  Node* next;
};
static_assert(sizeof(Node) == 64);

static void* map_4k(std::size_t n)
{
  void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
}

static void* map_2m(std::size_t n)
{
  void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  if (p == MAP_FAILED)
    return nullptr;
  madvise(p, n, MADV_HUGEPAGE); // same THP path your os_mmap_huge proved
  return p;
}

// Link every node into one big loop, in random order: shuffle the indices,
// then point each node at the next, wrapping the last back to the first.
// A shuffle of all indices + ring-linking always yields a single loop through
// every node, so the chase can't shortcut, branch, or repeat a node early.
static void build_cycle(Node* nodes, std::size_t n, std::uint64_t seed)
{
  std::vector<std::size_t> order(n);
  std::iota(order.begin(), order.end(), 0);
  std::mt19937_64 rng(seed);
  std::shuffle(order.begin(), order.end(), rng);

  for (auto k{0uz}; k < n; ++k)
  {
    // ring: last wraps to first. Also first-touches each page.
    nodes[order[k]].next = &nodes[order[(k + 1) % n]];
  }
}

static Node* chase(Node* start, std::size_t steps)
{
  Node* p = start;
  for (auto i{0uz}; i < steps; ++i)
  {
    p = p->next;
  }
  return p;
}

static std::size_t parse_size(std::string_view s)
{
  std::size_t mult = 1;

  if (!s.empty())
  {
    switch (s.back())
    {
      case 'K':
      case 'k':
        mult = 1024ull;
        break;
      case 'M':
      case 'm':
        mult = 1024ull * 1024;
        break;
      case 'G':
      case 'g':
        mult = 1024ull * 1024 * 1024;
        break;
      default:
        break;
    }

    if (mult != 1)
    {
      s.remove_suffix(1);
    }
  }

  std::size_t n = 0;
  for (char c : s)
  {
    if (c < '0' || c > '9')
    {
      break;
    }

    n = n * 10 + std::size_t(c - '0');
  }

  return n * mult;
}

int main(int argc, char** argv)
{
  // usage: tlb_chase [size e.g. 128M] [2m|4k]   (size first, mode second)
  const std::size_t workingSet = (argc > 1) ? parse_size(argv[1]) : 128ull * 1024 * 1024;
  const std::size_t kNumNodes = workingSet / sizeof(Node);

  const bool huge = (argc > 2 && std::string_view(argv[2]) == "2m");
  constexpr std::size_t kSteps = 500'000'000; // fixed -> equal work at every size
  void* arena = huge ? map_2m(workingSet) : map_4k(workingSet);
  if (arena == nullptr)
  {
    std::perror("mmap failed");
    return 1;
  }

  // Node is trivial => implicit-lifetime (C++23): reinterpret over the bytes is well-defined
  Node* nodes = reinterpret_cast<Node*>(arena);
  build_cycle(nodes, kNumNodes, 0xC0FFEE);

  // Prove what we're actually running on (to stderr, so stdout stays clean CSV).
  vm_smaps_t s;
  if (vm_smaps_for(arena, &s))
  {
    std::println(stderr,
                 "[{}] size={} kB  rss={} kB  anon_huge={} kB  kernel_page={} kB",
                 huge ? "2m" : "4k",
                 s.size_kb,
                 s.rss_kb,
                 s.anon_huge_kb,
                 s.kernel_page_kb);
  }

  Node* volatile sink = chase(nodes, kNumNodes);
  (void) sink;

  auto t0 = std::chrono::steady_clock::now();
  sink = chase(nodes, kSteps);
  auto t1 = std::chrono::steady_clock::now();

  double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
  // CSV on stdout: mode,working_set_bytes,ns_per_hop
  std::println("{},{},{:.2f}", huge ? "2m" : "4k", workingSet, ns / kSteps);

  return 0;
}
