/* Allocation census: every malloc-family and anonymous-mmap call of a process attributed to its call site (three return addresses), with live
 * count and live bytes per site, size-class histograms, alloc/free counts, and a periodic report. Default-off diagnostic (the compositor builds
 * it with -Dalloc_site_profile=true, host tests preload it); portable C11, no libc allocation, no printing and no blocking from the hooks.
 *
 * Why it exists (R43t/R45): the process's anonymous map grew by ~10,000 regions of ~120 KiB that no gpud/RADV/Zink counter owned. The census says
 * which call site holds the live bytes, and the sum of live usable bytes against the process's anonymous bytes says whether the regions are live
 * (a leak: sum ~ anon) or freed-but-retained by the allocator (sum << anon).
 *
 * Hot path: alloc = one lock-free site lookup + a few relaxed atomics + one short try-locked insert into a 64-way sharded pointer table; free =
 * one try-locked delete + atomics. When a shard lock stays busy for ~16k pauses (~1 ms: its holder was descheduled or is taking a first-touch page fault) the event is DROPPED and counted (missed_lock): a dropped alloc makes
 * a later free "unmatched" (harmless), a dropped free leaves a stale entry (inflates live until its address is reused: replaced). Drops are reported. */
#ifndef PS5WL_CENSUS_H
#define PS5WL_CENSUS_H

#include <stddef.h>
#include <stdint.h>

#define PS5WL_CENSUS_DEPTH 3
#define PS5WL_CENSUS_CLASSES 32

/* Frame-pointer walk from `frame` (the hook's own frame: frame[0] = caller's frame, frame[1] = return address into the caller). Fills pcs[0..2],
 * zeroes what it cannot reach. Best effort: stops at a frame that does not lie 8..64 KiB above the previous one, is unaligned or null. Code built
 * without frame pointers ends the walk early (or yields an unrelated value: sites are then merged by that value, reported as is). */
void ps5wl_census_walk(uintptr_t frame, uintptr_t pcs[PS5WL_CENSUS_DEPTH]);

/* Heap block returned by malloc/calloc/realloc/posix_memalign/... `usable` = malloc_usable_size (the allocator's real block size; pass req when unknown). */
void ps5wl_census_alloc(const void *ptr, size_t usable, const uintptr_t pcs[PS5WL_CENSUS_DEPTH]);
void ps5wl_census_free(const void *ptr);
/* Anonymous mmap / munmap (munmap may cut a mapping: the rest stays attributed to the original site). */
void ps5wl_census_map(const void *addr, size_t len, const uintptr_t pcs[PS5WL_CENSUS_DEPTH]);
void ps5wl_census_unmap(const void *addr, size_t len);

/* Module table for pc -> module+offset (copy of name). [base, end). Up to 64 modules. */
void ps5wl_census_module(const char *name, uintptr_t base, uintptr_t end);
/* ELF image at `ehdr` (e.g. &__ehdr_start): registers it under DT_SONAME or `fallback`, end = highest PT_LOAD end. 0 on success. */
int ps5wl_census_module_from_elf(const void *ehdr, const char *fallback);

typedef void (*ps5wl_census_emit_fn)(void *ctx, const char *line);
/* Optional symbolizer: write "module+0xoffset" or a symbol name for pc into out; return nonzero when it did. Default: the module table. */
typedef int (*ps5wl_census_resolve_fn)(void *ctx, uintptr_t pc, char *out, size_t out_size);

/* One report: totals, size-class histogram, then the top `top_n` (<= 32) sites by live bytes, by growth since the previous report, by alloc
 * count since the previous report and by cross-thread freed bytes since the previous report (top-xfree: heap blocks freed by another thread
 * than the one that allocated them; an allocator that keeps such a block in the freeing thread's cache never gives it back to the allocating
 * thread). Single reporter at a time (a concurrent call returns 0 without output). Returns the number of lines. */
unsigned ps5wl_census_report(ps5wl_census_emit_fn emit, void *ctx, ps5wl_census_resolve_fn resolve, unsigned top_n);

struct ps5wl_census_totals {
    uint64_t live_n, live_bytes, alloc_n, alloc_bytes, free_n, free_bytes;
    uint64_t map_live_n, map_live_bytes;
    uint64_t missed_lock, table_full, site_full, unmatched_free, replaced, sites_used;
    uint64_t xfree_n, xfree_bytes;
};
void ps5wl_census_totals(struct ps5wl_census_totals *out);
/* Live count/bytes of the site that holds pcs (tests). Returns 0 when no such site. */
int ps5wl_census_site_live(const uintptr_t pcs[PS5WL_CENSUS_DEPTH], int map, uint64_t *live_n, uint64_t *live_bytes, uint64_t *alloc_n, uint64_t *free_n);
/* Tests only: forget everything. */
void ps5wl_census_reset(void);

#endif
