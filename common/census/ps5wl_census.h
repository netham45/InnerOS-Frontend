/* Allocation census: every malloc-family and anonymous-mmap call of a process attributed to its call site (three return addresses), with live
 * count and live bytes per site, size-class histograms, alloc/free counts, and a periodic report. It is also the ledger behind the host heap accounting
 * (ps5wl_heap_account.c: live bytes per thread, owner and module). On in the compositor builds (-Dalloc_census, default true), host tests preload it; portable C11, no libc allocation, no printing and no blocking from the hooks.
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
/* Registers every object the dynamic loader lists (dl_iterate_phdr), skipping the SDK's libSce and libkernel objects and objects already registered; returns the
 * number added (0 when the loader has no dl_iterate_phdr).  Not async-signal-safe and not for an allocation hook: call it from the periodic report. */
unsigned ps5wl_census_modules_from_loader(void);
/* "census: module name=<n> base=0x<b> end=0x<e> build_id=<hex or ->" for the module at `index` of the table (registration order); 0 when there is none.  The GNU build id is what tells a
 * readout which release's unstripped object a module+offset in the log belongs to (tools/venus-pc-readout.py checks it). */
int ps5wl_census_module_line(unsigned index, char *out, size_t n);
/* pc -> registered module name and offset, no allocation, no lock, no stdio: for a fatal signal handler.  `*name` points into the module table.  0 when no module holds pc. */
int ps5wl_census_pc_module(uintptr_t pc, const char **name, uintptr_t *offset);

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
    uint64_t live_peak;                         /* highest heap_live_bytes seen by any hook */
    uint64_t thread_slots_used, thread_slots_full;
};
void ps5wl_census_totals(struct ps5wl_census_totals *out);
/* Live count/bytes of the site that holds pcs (tests). Returns 0 when no such site. */
int ps5wl_census_site_live(const uintptr_t pcs[PS5WL_CENSUS_DEPTH], int map, uint64_t *live_n, uint64_t *live_bytes, uint64_t *alloc_n, uint64_t *free_n);
/* Tests only: forget everything. */
void ps5wl_census_reset(void);

/* ---- heap accounting by thread, owner and module (the pf/beacon heap lines, common/census/ps5wl_heap_account.c) ----
 * Every hooked heap block is booked to the thread that allocated it (a lock-free slot per pthread_self()), whoever frees it. A thread has an owner id
 * (gpud: the Venus/virgl context it works for, 0 = the process) and a role id (pf THREAD_ROLES); set at the thread's start or when its context
 * changes, and inherited by the threads it starts (ps5wl_census_thread_owner at creation, ps5wl_census_thread_set in the child). Hook cost: one hash
 * probe and a few relaxed atomics; no lock, no allocation, no thread-local. */
void ps5wl_census_thread_set(unsigned owner, unsigned role);   /* role 0 keeps the current role */
unsigned ps5wl_census_thread_owner(void);
/* The calling thread is ending: its slot is freed when nothing it allocated is outstanding, otherwise kept as a `dead` row (owner, role and the bytes its blocks
 * still hold: what a finished thread left behind) until those blocks are freed, so the next thread on the same pthread structure starts from zero. */
void ps5wl_census_thread_exit(void);
struct ps5wl_census_thread_row {
    unsigned slot, owner, role;
    uintptr_t key;                              /* pthread_self() of the thread (| 1 for a dead row) */
    unsigned dead;                              /* 1: the thread has ended; live is what its blocks still hold */
    uint64_t live, peak, alloc_n, alloc_bytes, free_n, xfree_bytes;   /* bytes are malloc_usable_size; xfree = bytes of its blocks freed by another thread */
};
/* Threads that have allocated, up to max rows; returns the count. */
unsigned ps5wl_census_threads(struct ps5wl_census_thread_row *rows, unsigned max);
struct ps5wl_census_module_row {
    char name[48];
    uint64_t live_n, live_bytes, alloc_n;       /* heap blocks whose allocating call site (pc0) lies in the module */
};
/* One row per registered module, in registration order, then "other"; returns the rows written (0 when max is too small). */
unsigned ps5wl_census_modules_live(struct ps5wl_census_module_row *rows, unsigned max);
struct ps5wl_census_site_row {
    uint32_t mod0, mod1;                        /* module index of pc0/pc1, 0xffff when unresolved (offset then holds the raw pc) */
    uint64_t off0, off1, live_n, live_bytes, alloc_n;
};
/* The top_n (<= 32) heap sites by live bytes. */
unsigned ps5wl_census_top_sites(struct ps5wl_census_site_row *rows, unsigned top_n);

#endif
