cmake_minimum_required(VERSION 3.20)
project(memory_internals C CXX)

# The allocator is C; tests and benchmarks are C++ calling the C API.
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(-O2 -march=native -Wall -Wextra)

# Enable compile command to ease indexing with e.g. clangd
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)

# After configure, symlink compile_commands.json to project root so clangd finds
# it without needing a manual step. Works on Linux/macOS; no-op on Windows.
add_custom_target(
  symlink_compile_commands ALL
  COMMAND
    ${CMAKE_COMMAND} -E create_symlink ${CMAKE_BINARY_DIR}/compile_commands.json
    ${CMAKE_SOURCE_DIR}/compile_commands.json
  COMMENT "Symlinking compile_commands.json to project root")

# Google Benchmark. If configure fails here with "Could not find a package
# configuration file provided by benchmark", install the dev package:
#   Fedora: sudo dnf install google-benchmark-devel
#   Ubuntu: sudo apt install libbenchmark-dev
#   Arch:   sudo pacman -S benchmark
find_package(benchmark REQUIRED)
find_package(GTest REQUIRED)
find_package(Threads REQUIRED)
include(GoogleTest)

# The allocator library (C). Each stage adds a source file here.
add_library(mem_alloc
  src/allocator/allocator.c
  src/allocator/mmap_backend.c
  src/allocator/freelist_backend.c
  src/allocator/buddy_backend.c
  src/allocator/slab_backend.c
  src/allocator/tcache_backend.c)

add_library(vm_inspect
  src/vm/vm_inspect.c
)

add_library(preload_mem SHARED preload/preload_mem.c)

target_link_libraries(mem_alloc PUBLIC Threads::Threads)
target_link_libraries(preload_mem PRIVATE mem_alloc)

# SHARED libs compile with -fPIC automatically, so this is redundant here. Kept
# explicit to document the requirement: a shared object loads at a different
# address in every process (and under ASLR), so its code must be
# position-independent, reaching globals/functions via the GOT/PLT.
set_target_properties(preload_mem PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(preload_mem PRIVATE -fno-builtin)
set_target_properties(mem_alloc PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_include_directories(mem_alloc PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_include_directories(vm_inspect PUBLIC ${CMAKE_SOURCE_DIR}/include)

# Correctness tests (C++, plain asserts, run via ctest).
enable_testing()
add_executable(test_allocator
  tests/test_contract.cpp
  tests/test_mmap.cpp
  tests/test_freelist.cpp
  tests/test_buddy.cpp
  tests/test_slab.cpp
  tests/test_tcache.cpp)
target_link_libraries(test_allocator PRIVATE
  mem_alloc
  GTest::gtest
  GTest::gtest_main)

# Fragmentation comparison accross placement policies
add_executable(fragmentation bench/fragmentation.cpp)
add_executable(alloc_bench bench/alloc_bench.cpp)
add_executable(vm_demo bench/vm_demo.cpp)
add_executable(tcache_vm_demo bench/tcache_vm_demo.cpp)
add_executable(tlb_chase bench/tlb_chase.cpp)
add_executable(slab_huge_demo bench/slab_huge_demo.cpp)
add_executable(pmr_demo bench/pmr_demo.cpp)

target_link_libraries(fragmentation PRIVATE mem_alloc)
target_link_libraries(alloc_bench PRIVATE benchmark::benchmark mem_alloc)
target_link_libraries(vm_demo PRIVATE mem_alloc vm_inspect)
target_link_libraries(tcache_vm_demo PRIVATE mem_alloc vm_inspect)
target_link_libraries(tlb_chase PRIVATE mem_alloc vm_inspect)
target_link_libraries(slab_huge_demo PRIVATE mem_alloc vm_inspect)
target_link_libraries(pmr_demo PRIVATE mem_alloc)

gtest_discover_tests(test_allocator)

