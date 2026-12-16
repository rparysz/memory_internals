/**
 * File: vm_inspect.h
 * Author: Rafal Parysz
 * Date: Mon 23 Nov 2026
 *
 * @brief Virtual-memory introspection for THIS process. Reads the kernel's own view of our
 *        address space -- getrusage() for page-fault counts, /proc/self/statm for RSS,
 *        /proc/self/maps for region (VMA) layout, and /proc/self/pagemap for per-page residency --
 *        so an experiment can watch demand paging turn the allocator's mapped-but-untouched arena
 *        into resident physical pages (mapped >> RSS until the pages are first touched).
 */

#ifndef VM_INSPECT_H
#define VM_INSPECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief One mapped memory region (a VMA) as reported by /proc/self/maps. */
typedef struct
{
  uintptr_t start;     ///< region start (inclusive, page-aligned virtual address)
  uintptr_t end;       ///< region end (exclusive)
  char permissions[5]; ///< "rwxp" flags + NUL (e.g. "rw-p"): read/write/exec/private-vs-shared
  bool anonymous;      ///< true if the region has no backing file (blank pathname in maps)
} vm_region_t;

/** @brief Per-VMA page-size facts from /proc/self/smapcs (all sizes in KiB). */
typedef struct
{
  size_t size_kb;        ///< Virtual size of the VMA
  size_t rss_kb;         ///< Resident bytes of it
  size_t anon_huge_kb;   ///< THP backed bytes (>0 => transparent huge pages)
  size_t kernel_page_kb; ///< 4 for 4 KiB pages, 2048 for explicit hugetlb 2 MiB
} vm_smaps_t;

/**
 * @brief Cumulative MINOR page faults this process has taken: a first-touch access to a
 *        mapped-but-not-resident page that the kernel services WITHOUT disk I/O -- e.g.
 *        demand-zero for our anonymous mmap arena (do_anonymous_page hands over a fresh
 *        zeroed frame). Snapshot before/after an operation; the delta is roughly the number
 *        of distinct 4 KiB pages first-touched.
 * @return the process's cumulative minor-fault count (getrusage ru_minflt).
 */
size_t vm_minor_faults(void);

/**
 * @brief Cumulative MAJOR page faults: faults the kernel could only service with DISK I/O
 *        (a file-backed page read, or a swap-in). For a purely anonymous, unswapped arena
 *        this stays ~0 -- so minor rising while major stays flat is the proof that demand
 *        paging happened with no disk involved.
 * @return the process's cumulative major-fault count (getrusage ru_majflt).
 */
size_t vm_major_faults(void);

/**
 * @brief This process's resident set size in PAGES -- the count of its pages that currently have
 *        a physical frame (the "resident" field of /proc/self/statm). Compared against the mapped
 *        size it shows demand paging: mapped >> resident until pages are first touched. Page-
 *        granular, so a snapshot delta around an operation lines up with vm_minor_faults().
 * @return the number of resident pages (0 on read failure).
 */
size_t vm_rss_resident_pages(void);

/**
 * @brief Find the VMA in /proc/self/maps that contains @p addr -- e.g. pass a live allocation to
 *        learn which region (and how big) your allocator's arena is, located from the inside.
 * @param addr a virtual address to locate (any pointer into the region).
 * @param out  filled with the containing region's bounds, perms and anon flag when found.
 * @return true if a containing region was found (and @p out filled); false otherwise.
 */
bool vm_find_region(const void* addr, vm_region_t* const out);

/**
 * @brief Count the pages in [@p addr, @p addr + @p len) that are RESIDENT right now, read from
 *        /proc/self/pagemap (the present bit, bit 63, of each page's entry). Unlike statm this is
 *        scoped to exactly this range -- over the arena it reads the arena's own residency with no
 *        whole-process noise. O(pages in range): one pread per page.
 * @param addr start of the range (need not be page-aligned; rounded down to its page).
 * @param len  length of the range in bytes.
 * @return the number of resident pages in the range (0 on read failure).
 */
size_t vm_resident_pages_in(const void* addr, size_t len);

/**
 * @brief Write a residency map of [@p addr, @p addr + @p len): one char per page -- '#' if the page
 *        is resident, '.' if not (the same present bit as vm_resident_pages_in, recorded per page
 *        rather than counted). Output is NOT NUL-terminated; the caller provides and sizes @p out.
 * @param addr    start of the range (rounded down to its page).
 * @param len     length of the range in bytes.
 * @param out     caller buffer that receives one char per page.
 * @param out_cap capacity of @p out (pages beyond it are skipped).
 * @return the number of pages written (<= out_cap).
 */
size_t vm_residency_map(const void* addr, size_t len, char* out, size_t out_cap);

/**
 * @brief Read the smaps fields of the VMA containt @p addr: its size, resident bytes and the
 *        two page-size tells - anonimous huge pages (THP collapsed this range) and kernel
 *        page size (2048 => the mapping is explicit hugetlb 2 MiB). Call after touching the
 *        region, since THP collapse and residency only happen on fault.
 * @param addr a virtual address inside the region
 * @param out filled with the region's smaps field when found
 * @return true if a containing VM A was found (and @p out filled) or false otherwise.
 */
bool vm_smaps_for(const void* addr, vm_smaps_t* const out);

#ifdef __cplusplus
}
#endif

#endif /* VM_INSPECT_H */
