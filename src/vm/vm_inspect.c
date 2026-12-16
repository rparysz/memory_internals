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

static bool is_resident(uint64_t entry)
{
  return (entry & (1ULL << 63));
}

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

    if (is_resident(entry))
    {
      resident_cnt++;
    }
  }

  close(fd);
  return resident_cnt;
}

size_t vm_residency_map(const void* addr, size_t len, char* out, size_t out_cap)
{
  const size_t page_size = (size_t) sysconf(_SC_PAGESIZE);
  uintptr_t first_vpn = (uintptr_t) addr / page_size;
  uintptr_t last_vpn = ((uintptr_t) addr + len - 1) / page_size;
  uintptr_t vpn;
  uint64_t entry;
  size_t n = 0;

  int fd = open("/proc/self/pagemap", O_RDONLY);
  if (fd < 0)
  {
    return 0;
  }

  for (vpn = first_vpn; vpn <= last_vpn && n < out_cap; vpn++, n++)
  {
    if (pread(fd, &entry, sizeof(entry), (off_t) vpn * sizeof(entry)) != (ssize_t) sizeof(entry))
    {
      break;
    }

    out[n] = is_resident(entry) ? '#' : '.';
  }

  close(fd);
  return n;
}

bool vm_smaps_for(const void* addr, vm_smaps_t* const out)
{
  uintptr_t target = (uintptr_t) addr;
  unsigned long start, end;
  char line[512];
  bool in_target = false, found = false;
  size_t val;

  FILE* f = fopen("/proc/self/smaps", "r");
  if (!f)
  {
    return false;
  }

  memset(out, 0, sizeof(*out));

  while (fgets(line, sizeof(line), f))
  {
    if (sscanf(line, "%lx-%lx", &start, &end) == 2)
    {
      if (in_target)
      {
        break;
      }

      in_target = (target >= start && target < end);
      if (in_target)
      {
        found = true;
      }
      continue;
    }

    if (!in_target)
    {
      continue;
    }

    if (sscanf(line, "Size: %zu kB", &val) == 1)
    {
      out->size_kb = val;
    }
    else if (sscanf(line, "Rss: %zu kB", &val) == 1)
    {
      out->rss_kb = val;
    }
    else if (sscanf(line, "AnonHugePages: %zu kB", &val) == 1)
    {
      out->anon_huge_kb = val;
    }
    else if (sscanf(line, "KernelPageSize: %zu kB", &val) == 1)
    {
      out->kernel_page_kb = val;
    }
  }

  fclose(f);
  return found;
}
