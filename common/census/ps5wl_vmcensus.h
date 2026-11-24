/* Census of the process's vm_map ENTRIES (not of the allocations behind them): what the entries are, how they sit next to each other, and which
 * ones are new since the previous sample. It tells a leaked allocation apart from a region split by mprotect or by a per-operation mapping call:
 * allocations show up as new entries of mostly one kind that are NOT adjacent to a sibling of different attributes; splits show up as runs of
 * adjacent entries whose protection/flags/backing alternate. Portable (the compositor feeds it from KERN_PROC_VMMAP / kinfo_vmentry, host tests from
 * /proc/self/maps); default-off diagnostic, one report per 15 s from the diagnostics worker, no allocation (static snapshot of the previous sample). */
#ifndef PS5WL_VMCENSUS_H
#define PS5WL_VMCENSUS_H

#include <stddef.h>
#include <stdint.h>

#define PS5WL_VMCENSUS_MAX_ENTRIES 32768u

struct ps5wl_vm_entry {
    uint64_t start, end, offset;
    uint32_t prot, max_prot;       /* bit0 read, bit1 write, bit2 exec (FreeBSD VM_PROT_*) */
    uint32_t type;                 /* kve_type (FreeBSD: 1 default, 2 vnode, 3 swap, 4 device, 5 phys, 8 mgtdevice) or 0 anonymous / 2 file from /proc/maps */
    uint32_t flags;                /* kve_flags (COW, NEEDS_COPY, GUARD, ...) */
    uint64_t resident_bytes;
    uint32_t has_path;             /* backed by a named object */
    uint32_t ref_count, shadow_count;   /* VM object ref/shadow counts (kve_ref_count/kve_shadow_count); 0 when unknown */
    uint64_t private_bytes;        /* kve_private_resident in bytes */
};

typedef void (*ps5wl_vmcensus_emit_fn)(void *ctx, const char *line);

/* `e` sorted by start. Emits: totals; the entry histogram by size class x prot x type x flags (top 16 cells by count); runs of adjacent entries
 * (gap 0) by protection pair (top 12); the gap-size histogram; and for the entries whose start was not in the previous sample (new), the newest
 * `dump_n` (<= 64, by highest address) with start/end/len/prot/maxprot/type/flags/offset/resident and the gaps to both neighbours. The first call
 * has no previous sample and reports all entries as new only in aggregate. Returns lines emitted. */
unsigned ps5wl_vmcensus_report(const struct ps5wl_vm_entry *e, size_t n, uint64_t page_size, unsigned dump_n,
                               ps5wl_vmcensus_emit_fn emit, void *ctx);
void ps5wl_vmcensus_reset(void);

#endif
