/**
 * File: vm_inspect.c
 * Author: Rafal Parysz
 * Date: Mon 23 Nov 2026
 *
 * @brief Virtual-memory introspection for this process (see vm/vm_inspect.h). Page-fault
 *        counts come from getrusage(RUSAGE_SELF); region layout / RSS / per-page residency
 *        (from /proc/self/{maps,smaps,pagemap}) land here as the inspector grows.
 */

#include "vm/vm_inspect.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

size_t vm_minor_faults(void)
{
  struct rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  return (size_t) ru.ru_minflt;
}

size_t vm_major_faults(void)
{
  struct rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  return (size_t) ru.ru_majflt;
}

size_t vm_rss_resident_pages(void)
{
  const size_t kFieldsRead = 2;
  int got;
  FILE* f = fopen("/proc/self/statm", "r");

  if (!f)
  {
    return 0;
  }

  long total_pages = 0, resident_pages = 0;

  // Field 1: total pages (throwaway value), Field 2: resident pages
  got = fscanf(f, "%ld %ld", &total_pages, &resident_pages);
  fclose(f);

  if (got != kFieldsRead)
  {
    return 0;
  }

  return resident_pages;
}

bool vm_find_region(const void* addr, vm_region_t* const out)
{
  uintptr_t target = (uintptr_t) addr;
  unsigned long start, end, off, inode;
  char line[512];
  char perms[5];
  int path_pos = -1;
  bool found = false;

  FILE* f = fopen("/proc/self/maps", "r");

  if (!f)
  {
    return false;
  }

  while (fgets(line, sizeof(line), f))
  {
    if (sscanf(line, "%lx-%lx %4s %lx %*x:%*x %lu %n", &start, &end, perms, &off, &inode, &path_pos) >= 5)
    {
      if (target >= start && target < end)
      {
        out->start = start;
        out->end = end;
        out->anonymous = (path_pos < 0) || (line[path_pos] == '\n') || (line[path_pos] == '\0');
        memcpy(out->permissions, perms, sizeof(perms));
        found = true;
        break;
      }
    }
  }

  fclose(f);
  return found;
}

size_t vm_resident_pages_in(const void* addr, size_t len)
{
  size_t resident_cnt = 0, page_size = (size_t) sysconf(_SC_PAGESIZE);
  uintptr_t start = (uintptr_t) addr;
  uintptr_t first_vpn = start / page_size;
  uintptr_t last_vpn = (start + len - 1) / page_size;
  uintptr_t vpn;
  uint64_t entry;
  off_t off;

  int fd = open("/proc/self/pagemap", O_RDONLY);

  if (fd < 0)
  {
    return 0;
  }

  for (vpn = first_vpn; vpn <= last_vpn; vpn++)
  {
    off = (off_t) vpn * sizeof(entry);
    if (pread(fd, &entry, sizeof(entry), off) != (ssize_t) sizeof(entry))
    {
      break;
    }

    if (entry & (1ULL << 63))
    {
      resident_cnt++;
    }
  }

  close(fd);
  return resident_cnt;
}
