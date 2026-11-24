/**
 * File: vm_inspect.h
 * Author: Rafal Parysz
 * Date: Mon 23 Nov 2026
 *
 * @brief Virtual-memory introspection for THIS process. Reads the kernel's own view of our
 *        address space -- getrusage() for page-fault counts now, and (later) /proc/self/{maps,
 *        smaps,pagemap} for region layout, RSS and per-page residency -- so an experiment can
 *        watch demand paging turn the allocator's mapped-but-untouched arena into resident
 *        physical pages (mapped >> RSS until the pages are first touched).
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

typedef struct
{
  uintptr_t start;
  uintptr_t end;
  char permissions[5];
  bool anonymous;
} vm_region_t;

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
 * @brief [TODO:description]
 *
 * @param addr [TODO:parameter]
 * @param out [TODO:parameter]
 * @return [TODO:return]
 */
bool vm_find_region(const void* addr, vm_region_t* const out);

/**
 * @brief [TODO:description]
 *
 * @param addr [TODO:parameter]
 * @param len [TODO:parameter]
 * @return [TODO:return]
 */
size_t vm_resident_pages_in(const void* addr, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* VM_INSPECT_H */
