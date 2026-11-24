/* P-MEM counters and report (default off; see include/ps5wl_pmem.h). The whole file is empty unless PS5WL_GPUD_PMEM_STATS=1. */
#include "ps5wl_pmem.h"

#if PS5WL_GPUD_PMEM_STATS

#include "ps5wl_gpu_budget.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef PS5WL_PS5
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif

struct site_counters {
    _Atomic uint64_t ops, big, req_bytes, heap_allocs, heap_frees, live, live_bytes, peak_bytes;
};
static struct site_counters sites[PS5WL_PMEM_SITES];
static const char *const site_names[PS5WL_PMEM_SITES] = {
    "vtest-payload", "vrend-upload-temp", "vrend-readback-temp", "vrend-gettex-temp", "vrend-copy-temp", "radv-cs-chunk",
};

#define RELAXED memory_order_relaxed

void ps5wl_pmem_op(unsigned site, size_t bytes)
{
    if (site >= PS5WL_PMEM_SITES) return;
    atomic_fetch_add_explicit(&sites[site].ops, 1, RELAXED);
    atomic_fetch_add_explicit(&sites[site].req_bytes, bytes, RELAXED);
    if (bytes >= 65536) atomic_fetch_add_explicit(&sites[site].big, 1, RELAXED);
}

void ps5wl_pmem_heap_alloc(unsigned site, size_t bytes)
{
    if (site >= PS5WL_PMEM_SITES) return;
    struct site_counters *s = &sites[site];
    atomic_fetch_add_explicit(&s->heap_allocs, 1, RELAXED);
    atomic_fetch_add_explicit(&s->live, 1, RELAXED);
    uint64_t live = atomic_fetch_add_explicit(&s->live_bytes, bytes, RELAXED) + bytes;
    uint64_t peak = atomic_load_explicit(&s->peak_bytes, RELAXED);
    while (live > peak && !atomic_compare_exchange_weak_explicit(&s->peak_bytes, &peak, live, RELAXED, RELAXED)) {}
}

void ps5wl_pmem_heap_free(unsigned site, size_t bytes)
{
    if (site >= PS5WL_PMEM_SITES) return;
    struct site_counters *s = &sites[site];
    atomic_fetch_add_explicit(&s->heap_frees, 1, RELAXED);
    atomic_fetch_sub_explicit(&s->live, 1, RELAXED);
    atomic_fetch_sub_explicit(&s->live_bytes, bytes, RELAXED);
}

void ps5wl_pmem_site_counts(unsigned site, struct ps5wl_pmem_site_counts *out)
{
    memset(out, 0, sizeof(*out));
    if (site >= PS5WL_PMEM_SITES) return;
    const struct site_counters *s = &sites[site];
    out->ops = atomic_load_explicit(&s->ops, RELAXED);
    out->big = atomic_load_explicit(&s->big, RELAXED);
    out->req_bytes = atomic_load_explicit(&s->req_bytes, RELAXED);
    out->heap_allocs = atomic_load_explicit(&s->heap_allocs, RELAXED);
    out->heap_frees = atomic_load_explicit(&s->heap_frees, RELAXED);
    out->live = atomic_load_explicit(&s->live, RELAXED);
    out->live_bytes = atomic_load_explicit(&s->live_bytes, RELAXED);
    out->peak_bytes = atomic_load_explicit(&s->peak_bytes, RELAXED);
}

/* The process's address-space map: entries, and of the anonymous ones those up to 256 KiB (the never-returned class of R43t). */
struct vm_counts {
    uint64_t entries, anon, anon_small, anon_small_bytes, anon_bytes;
    int status;
};

#ifdef PS5WL_PS5
static void vm_count(struct vm_counts *out)
{
    memset(out, 0, sizeof(*out));
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, getpid()};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > SIZE_MAX / 2) { out->status = errno ? errno : EPROTO; return; }
    size += size / 2;
    /* One grow-only buffer for every report (a map of 10,000 entries is ~12 MB): a malloc/free of that size every 15 s would itself be the
     * churn this file counts. Only the report thread calls this. */
    static char *entries;
    static size_t entries_cap;
    if (entries_cap < size) {
        char *grown = realloc(entries, size);
        if (!grown) { out->status = ENOMEM; return; }
        entries = grown;
        entries_cap = size;
    }
    if (sysctl(mib, 4, entries, &size, NULL, 0)) { out->status = errno ? errno : EPROTO; return; }
    size_t offset = 0;
    while (offset < size) {
        const size_t minimum = offsetof(struct kinfo_vmentry, kve_path);
        if (size - offset < minimum) break;
        const struct kinfo_vmentry *e = (const void *)(entries + offset);
        if (e->kve_structsize < (int)minimum || (size_t)e->kve_structsize > size - offset || e->kve_end < e->kve_start) break;
        uint64_t span = e->kve_end - e->kve_start;
        out->entries++;
        if (e->kve_type == KVME_TYPE_DEFAULT || e->kve_type == KVME_TYPE_SWAP) {
            out->anon++;
            out->anon_bytes += span;
            if (span <= 256u * 1024u) { out->anon_small++; out->anon_small_bytes += span; }
        }
        offset += (size_t)e->kve_structsize;
    }
    if (offset != size) out->status = EPROTO;
    /* the buffer stays for the next report */
}
#else
static void vm_count(struct vm_counts *out)
{
    memset(out, 0, sizeof(*out));
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) { out->status = errno ? errno : ENOENT; return; }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        unsigned long long a, b;
        char perms[8] = "", rest[400] = "";
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %399[^\n]", &a, &b, perms, rest) < 3) continue;
        out->entries++;
        const char *path = rest;
        while (*path == ' ') path++;
        if (!*path) {            /* no path: anonymous */
            uint64_t span = b - a;
            out->anon++;
            out->anon_bytes += span;
            if (span <= 256u * 1024u) { out->anon_small++; out->anon_small_bytes += span; }
        }
    }
    fclose(f);
}
#endif

static void report_budget(void (*log)(const char *fmt, ...))
{
    struct ps5wl_gpu_budget_snapshot s;
    memset(&s, 0, sizeof(s));
    ps5wl_gpu_budget_snapshot(&s);
    log("gpud pmem budget direct_live=%llu direct_limit=%llu flexible_delta=%llu flexible_estimate=%llu live[radv=%llu venus_pool=%llu venus_slice=%llu virgl_pool=%llu virgl_backing=%llu venus_shm=%llu] refused[radv=%llu venus_pool=%llu venus_slice=%llu virgl_pool=%llu virgl_backing=%llu venus_shm=%llu]",
        (unsigned long long)s.direct_live_bytes, (unsigned long long)s.direct_limit_bytes,
        (unsigned long long)s.flexible_delta_bytes, (unsigned long long)s.flexible_estimate_bytes,
        (unsigned long long)s.live[PS5WL_GPU_BUDGET_RADV_BO], (unsigned long long)s.live[PS5WL_GPU_BUDGET_VENUS_POOL],
        (unsigned long long)s.live[PS5WL_GPU_BUDGET_VENUS_SLICE], (unsigned long long)s.live[PS5WL_GPU_BUDGET_VIRGL_POOL],
        (unsigned long long)s.live[PS5WL_GPU_BUDGET_VIRGL_BACKING], (unsigned long long)s.live[PS5WL_GPU_BUDGET_VENUS_SHM],
        (unsigned long long)s.refused[PS5WL_GPU_BUDGET_RADV_BO], (unsigned long long)s.refused[PS5WL_GPU_BUDGET_VENUS_POOL],
        (unsigned long long)s.refused[PS5WL_GPU_BUDGET_VENUS_SLICE], (unsigned long long)s.refused[PS5WL_GPU_BUDGET_VIRGL_POOL],
        (unsigned long long)s.refused[PS5WL_GPU_BUDGET_VIRGL_BACKING], (unsigned long long)s.refused[PS5WL_GPU_BUDGET_VENUS_SHM]);
}

void ps5wl_pmem_report(void (*log)(const char *fmt, ...))
{
    struct ps5wl_pmem_site_counts c;
    for (unsigned i = 0; i < PS5WL_PMEM_RADV_CS_CHUNK; i++) {
        ps5wl_pmem_site_counts(i, &c);
        log("gpud pmem site=%s ops=%llu big=%llu req_bytes=%llu heap_allocs=%llu heap_frees=%llu live=%llu live_bytes=%llu peak_bytes=%llu",
            site_names[i], (unsigned long long)c.ops, (unsigned long long)c.big, (unsigned long long)c.req_bytes,
            (unsigned long long)c.heap_allocs, (unsigned long long)c.heap_frees, (unsigned long long)c.live,
            (unsigned long long)c.live_bytes, (unsigned long long)c.peak_bytes);
    }
    void (*radv_stats)(struct ps5wl_radv_pmem *) = (void (*)(struct ps5wl_radv_pmem *))dlsym(RTLD_DEFAULT, "ps5wl_radv_pmem_stats");
    if (radv_stats) {
        struct ps5wl_radv_pmem r;
        memset(&r, 0, sizeof(r));
        radv_stats(&r);
        log("gpud pmem radv bo_creates=%llu bo_destroys=%llu bo_live=%llu bo_live_bytes=%llu dmem_allocs=%llu dmem_frees=%llu imports=%llu import_bytes=%llu gpu_grants=%llu gpu_grant_bytes=%llu gpu_grant_failed=%llu gpu_grants_skipped=%llu gpu_revokes=%llu submissions=%llu submission_dedicated=%llu",
            (unsigned long long)r.bo_creates, (unsigned long long)r.bo_destroys, (unsigned long long)r.bo_live,
            (unsigned long long)r.bo_live_bytes, (unsigned long long)r.dmem_allocs, (unsigned long long)r.dmem_frees,
            (unsigned long long)r.imports, (unsigned long long)r.import_bytes, (unsigned long long)r.gpu_grants,
            (unsigned long long)r.gpu_grant_bytes, (unsigned long long)r.gpu_grant_failed, (unsigned long long)r.gpu_grants_skipped,
            (unsigned long long)r.gpu_revokes,
            (unsigned long long)r.submissions, (unsigned long long)r.submission_dedicated);
        log("gpud pmem site=radv-cs-chunk ops=%llu allocs=%llu frees=%llu reuses=%llu live_bytes=%llu spare_bytes=%llu",
            (unsigned long long)(r.cs_chunk_allocs + r.cs_chunk_reuses), (unsigned long long)r.cs_chunk_allocs,
            (unsigned long long)r.cs_chunk_frees, (unsigned long long)r.cs_chunk_reuses,
            (unsigned long long)r.cs_chunk_live_bytes, (unsigned long long)r.cs_spare_bytes);
    }
    report_budget(log);
    struct vm_counts v;
    vm_count(&v);
    log("gpud pmem vm_map status=%d entries=%llu anon=%llu anon_bytes=%llu anon_le256k=%llu anon_le256k_bytes=%llu",
        v.status, (unsigned long long)v.entries, (unsigned long long)v.anon, (unsigned long long)v.anon_bytes,
        (unsigned long long)v.anon_small, (unsigned long long)v.anon_small_bytes);
}

#endif /* PS5WL_GPUD_PMEM_STATS */
