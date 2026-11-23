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
#include <stdio.h>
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
  FILE* f = fopen("/proc/self/statm", "r");

  if (!f)
  {
    return 0;
  }

  long total_pages = 0, resident_pages = 0;

  // Field 1: total pages (throwaway value), Field 2: resident pages
  int got = fscanf(f, "%ld %ld", &total_pages, &resident_pages);
  fclose(f);

  if (got != kFieldsRead)
  {
    return 0;
  }

  return resident_pages;
}
