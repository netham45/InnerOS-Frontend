/* P-MEM allocation counters of the GPU server's per-operation paths (default off).
 *
 * Build with -DPS5WL_GPUD_PMEM_STATS=1 (gpu-server/build.py --pmem-stats): every site below counts, into memory, with relaxed
 * atomics, and one line per site is emitted by ps5wl_pmem_report() on the 15 s diagnostics tick (the PS5 watchdog; a reporter
 * thread on the host test build, GPUD_PMEM_INTERVAL_MS).  Nothing is printed from the hot paths.  With the knob off every macro
 * compiles to nothing.
 *
 * A "site" is one place that used to malloc/free a buffer per request/transfer/submit and now takes it from a pool.  Per site:
 *   ops          requests served (a buffer handed out)
 *   big          of those, requests of at least 64 KiB
 *   req_bytes    sum of the requested sizes (the churn the pool absorbs)
 *   heap_allocs  real heap allocations made for the site (pool growth, requests too large to pool)
 *   heap_frees   real heap frees
 *   live/live_bytes/peak_bytes   heap blocks held now / their bytes / the high-water mark
 * After a session ends (every client gone) heap_allocs == heap_frees and live_bytes == 0; while it runs heap_allocs stays a handful
 * however many ops pass.  Before the pools the same counters read heap_allocs == ops. */
#ifndef PS5WL_PMEM_H
#define PS5WL_PMEM_H

#include <stddef.h>
#include <stdint.h>

#ifndef PS5WL_GPUD_PMEM_STATS
#define PS5WL_GPUD_PMEM_STATS 0
#endif

enum ps5wl_pmem_site {
    PS5WL_PMEM_VTEST_PAYLOAD,        /* vtest.c: the request buffer of one client connection */
    PS5WL_PMEM_VREND_UPLOAD_TEMP,    /* vrend: repack buffer of an upload (transfer_write_iov, scattered guest backing / compressed / bgra) */
    PS5WL_PMEM_VREND_READBACK_TEMP,  /* vrend: bounce buffer of a readpixels read-back into scattered guest backing */
    PS5WL_PMEM_VREND_GETTEX_TEMP,    /* vrend: whole-texture buffer of the glGetTexImage read-back */
    PS5WL_PMEM_VREND_COPY_TEMP,      /* vrend: whole-texture buffer of the copy fallback */
    PS5WL_PMEM_RADV_CS_CHUNK,        /* RADV PS5 winsys: command stream chunks (reported by the DSO, see ps5wl_radv_pmem_stats) */
    PS5WL_PMEM_SITES
};

/* Steps of gpud_core_blob (RESOURCE_CREATE_BLOB of a Venus context) timed under the knob: waiting for the Venus core lock, the
 * resource-record calloc, the host quota reservation (guest SHM blobs only), vkr_renderer_create_resource (vkr's own lookups, its malloc
 * and the export), and publishing the record under cb_lock. R57 had two blobs that held the core lock 15.5 s and 24 s with 2.8 ms of CPU. */
enum ps5wl_pmem_blob_step {
    PS5WL_PMEM_BLOB_LOCK_WAIT,
    PS5WL_PMEM_BLOB_ALLOC,
    PS5WL_PMEM_BLOB_RESERVE,
    PS5WL_PMEM_BLOB_VKR,
    PS5WL_PMEM_BLOB_PUBLISH,
    PS5WL_PMEM_BLOB_STEPS
};

#if PS5WL_GPUD_PMEM_STATS
void ps5wl_pmem_op(unsigned site, size_t bytes);
void ps5wl_pmem_heap_alloc(unsigned site, size_t bytes);
void ps5wl_pmem_heap_free(unsigned site, size_t bytes);
/* Read one site's counters (tests). */
struct ps5wl_pmem_site_counts {
    uint64_t ops, big, req_bytes, heap_allocs, heap_frees, live, live_bytes, peak_bytes;
};
void ps5wl_pmem_site_counts(unsigned site, struct ps5wl_pmem_site_counts *out);
/* One timed blob: per-step and total wall time in ns. Counts, step sums and the slowest blob of the interval (with its steps), reported and
 * reset by ps5wl_pmem_report as "gpud pmem blob ...". */
void ps5wl_pmem_blob(uint32_t ctx, const uint64_t step_ns[PS5WL_PMEM_BLOB_STEPS], uint64_t total_ns);
/* Read the counters (tests): blobs timed, of them total >= 100 ms. */
void ps5wl_pmem_blob_counts(uint64_t *blobs, uint64_t *slow);
void ps5wl_pmem_report(void (*log)(const char *fmt, ...));
#define PS5WL_PMEM_OP(site, bytes) ps5wl_pmem_op((site), (bytes))
#define PS5WL_PMEM_HEAP_ALLOC(site, bytes) ps5wl_pmem_heap_alloc((site), (bytes))
#define PS5WL_PMEM_HEAP_FREE(site, bytes) ps5wl_pmem_heap_free((site), (bytes))
#else
#define PS5WL_PMEM_OP(site, bytes) ((void)0)
#define PS5WL_PMEM_HEAP_ALLOC(site, bytes) ((void)0)
#define PS5WL_PMEM_HEAP_FREE(site, bytes) ((void)0)
#endif

/* The RADV PS5 winsys (Mesa patch 0025) counts its own address-space activity always (plain relaxed atomics, off the hot paths) and hands
 * it out through `void ps5wl_radv_pmem_stats(struct ps5wl_radv_pmem *)`, which the report looks up with dlsym (the console links RADV as
 * a DT_NEEDED DSO of the compositor; the host test preloads the host-model driver). */
struct ps5wl_radv_pmem {
    uint64_t bo_creates, bo_destroys, bo_live, bo_live_bytes;     /* radv_ps5_buffer_create / _destroy (not imports) */
    uint64_t dmem_allocs, dmem_frees;                              /* the platform's direct-memory (or host-model mmap) allocations and releases */
    uint64_t imports, import_bytes;                                /* radv_ps5_buffer_from_ptr */
    uint64_t gpu_grants, gpu_grant_bytes, gpu_grant_failed;        /* radv_ps5_memory_grant_gpu: sceKernelMprotect(GPU read/write) calls */
    uint64_t gpu_revokes;                                          /* GPU access given back (none exist: destroy of an import keeps the grant) */
    uint64_t cs_chunk_allocs, cs_chunk_frees, cs_chunk_reuses;     /* command stream chunks malloc'd, freed, taken from the spare list */
    uint64_t cs_chunk_live_bytes, cs_spare_bytes;                  /* chunk bytes held by streams / parked on spare lists */
    uint64_t submissions, submission_dedicated;                    /* radv_ps5_cs_submit calls / those that needed a dedicated direct-memory range */
    uint64_t gpu_grants_skipped;                                   /* imports of memory a pool granted GPU access to when it was mapped (ps5wl_venus_gpu_granted) */
};

#endif
