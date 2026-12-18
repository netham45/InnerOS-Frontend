/* Host heap accounting by owner: the census ledger (ps5wl_census.h) read into the profiling and log systems that already exist, not a mechanism of its own.
 *
 *   - pf: HEAP_* records (common/ps5log/pf_kinds_heap.h) through ps5pf_rec_comp, one set per HEAP_PERIOD_NS from the hcpu sampler thread, so heap per context,
 *     thread and module is a series next to the host-CPU, GPU and lock series (pfview "heap" family).
 *   - logs: `fe: heap ...` lines with the 5 s beacon, `host-memory: heap ...` lines with the 15 s memory sample, and the full set at a stall point
 *     (gpud lock stall, main-loop stall) through ps5wl_heap_account_stall.
 * Owner = the gpud/Venus/virgl context id a thread works for (0 = the process); heap bytes are malloc_usable_size of the blocks the owner's threads allocated and
 * still hold, whoever frees them.  Module = the library or executable that holds the allocating call site (the executable is gpud, vkr, vrend and the compositor;
 * libvulkan is RADV, libgallium Zink/GL, libEGL EGL).  Reading takes no lock the hooks take and prints nothing from them; one reader at a time (a concurrent
 * call returns at once). */
#ifndef PS5WL_HEAP_ACCOUNT_H
#define PS5WL_HEAP_ACCOUNT_H

#include <stddef.h>
#include <stdint.h>

#include "ps5wl_census.h"

#define PS5WL_HEAP_PERIOD_NS UINT64_C(2000000000)

/* Emits the pf record set when PS5WL_HEAP_PERIOD_NS has passed since the last one; otherwise returns at once.  now_ns is ps5pf_now_ns() (the pf timeline). */
void ps5wl_heap_account_tick(uint64_t now_ns);

/* `heap:`/`heap-owner:`/`heap-module:` lines (no more than ~20) with level bit 0 clear, plus `heap-thread:`/`heap-site:` with bit 0 set; bit 1 also asks Sony
 * libc for its in-use total (only from a sampler that may wait: never from a watchdog or a stall path).  Returns the lines emitted. */
unsigned ps5wl_heap_account_text(ps5wl_census_emit_fn emit, void *ctx, unsigned level);

/* Level 1 through ps5log, each line prefixed `heap-stall <why>`; for a stall point. */
void ps5wl_heap_account_stall(const char *why);

/* Tests only: forget the peaks and the schedule. */
void ps5wl_heap_account_reset(void);


/* One line for the 5 s beacon: totals and the heaviest owner.  Returns its length (0 when a reader is busy). */
size_t ps5wl_heap_account_summary(char *buf, size_t cap);
#endif
