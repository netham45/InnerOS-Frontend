#ifndef PS5WL_MMAP_CENSUS_H
#define PS5WL_MMAP_CENSUS_H
/* Live anonymous mappings made by code linked into the ps5wl executable (compositor, gpud, wlroots, libwayland: --wrap=mmap/munmap), by size class and by
 * caller (module + offset).  Mappings made inside shared objects or libc (Mesa, RADV, the SDK malloc) do not pass through the wrapper; the vmmap sampler
 * therefore also asks which of its regions overlap a recorded mapping (cover), and the rest is reported as unrecorded. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5WL_MMAP_CENSUS_SLOTS 32768u
#define PS5WL_MMAP_CENSUS_CLASSES 8u

/* Takes a consistent copy of the live table (sorted by address) for one sample. */
void ps5wl_mmap_census_begin(void);
/* True if [start, end) overlaps a mapping of the snapshot. */
bool ps5wl_mmap_census_cover(uint64_t start, uint64_t end);
/* One log line each: totals by size class, and the top callers; frees the snapshot. */
void ps5wl_mmap_census_log(void);

/* Test hooks (the wrappers call them): record / forget a mapping made by the caller at pc. */
void ps5wl_mmap_census_add(void *addr, size_t len, void *pc);
void ps5wl_mmap_census_remove(void *addr, size_t len);

#endif
