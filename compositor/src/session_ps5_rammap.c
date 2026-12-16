/* PS5 in-place virgl backing: the gpud and the compositor share one native
 * process, but the gpud archive is built without a dependency on the core's
 * mutable ABI. This adapter is compiled against the sealed core receipt. */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
#include "ps5wl_gpud.h"
#include "ps5wl_rammap.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

extern int ps5wl_core_ctl(unsigned op, void *args);

/* The packed arena's bitmap is process-wide and larger than the PS5 worker's
 * stack. Serialize its accounting with the gpud watcher, which polls HALT. */
static struct {
    pthread_mutex_t lock;
    struct ps5wl_rammap_budget budget;
    uint64_t guest_ram_bytes;
} rammap = {.lock = PTHREAD_MUTEX_INITIALIZER};

/* R2: the adapter's own ledger for the frontend beacon (fe: rammap).  Relaxed atomics, written around the calls and never under a lock the beacon takes:
 * attach/detach counts, failures, latency including the wait for rammap.lock, an attach or detach still running and its age, and the budget as of the
 * last call.  The core's view (mapped_bytes, mappings, windows, page-table pages, barrier state) comes from the ctl ledger in session_ps5_sys.c. */
static struct {
    atomic_ullong att, att_fail, att_us_sum, att_us_max, att_wait_us_max;
    atomic_ullong det, det_fail, det_us_sum, det_us_max;
    atomic_ullong inflight_since_ns;   /* 0 = idle; the oldest of the calls inside the adapter is not tracked: the latest start wins */
    atomic_uint inflight, budget_maps;
    atomic_ullong budget_bytes;
} rammap_fe;

static uint64_t rammap_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void rammap_max(atomic_ullong *to, unsigned long long v)
{
    unsigned long long seen = atomic_load_explicit(to, memory_order_relaxed);
    while (v > seen && !atomic_compare_exchange_weak_explicit(to, &seen, v, memory_order_relaxed, memory_order_relaxed)) {}
}

static void rammap_log(const char *fmt, ...)
{
    /* Thousands of tiny guest-backed resources are normal in stock KDE;
     * never emit a successful per-resource line into the console log. */
    if (!strncmp(fmt, "ps5wl rammap: attach %u runs", 28)) return;
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    size_t n = strlen(text);
    if (n && text[n - 1] == '\n') text[n - 1] = '\0';
    wlr_log(WLR_INFO, "%s", text);
}

/* RAMMAP windows are page tables the core owns: it points the PDPE of one 1 GiB-aligned GiB of this process at a page directory of its own, and edits 4 KiB PTEs there. Sony's VM map knows nothing about
 * them, so before a window is opened the process must hold its VA (nothing else, Mesa, RADV, libc, thread stacks, may take it): the whole arena (the windows and the GiB that holds the anchor beside them) is
 * RESERVED once with sceKernelReserveVirtualRange (what RADV uses for its own windows: an entry with no backing and no budget charge), 1 GiB aligned. Each window's GiB is given back (ps5wl_session_rammap_release)
 * just before that window's FIRST open; the core inserts its own vm entry over it (protection NONE: mprotect / madvise / fork-copy cannot make Sony walk into its tables, and a fault in a gap fails cleanly),
 * keeps it across HALT and drops it at process exit. Nothing may munmap or mremap a window's range meanwhile. */
extern int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
static pthread_mutex_t reserve_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned reserved_n;
unsigned long long ps5wl_session_rammap_reserve(unsigned long long bytes, unsigned long long align)
{
    unsigned long long result = 0;
    pthread_mutex_lock(&reserve_lock);
    if (bytes && align && !(align & (align - 1)) && !(bytes & (align - 1))) {
        void *at = NULL;
        if (sceKernelReserveVirtualRange(&at, (size_t)bytes, 0, (size_t)align) == 0 && at &&
            !((uintptr_t)at & (align - 1))) {
            reserved_n++;
            result = (uintptr_t)at;
        }
    }
    pthread_mutex_unlock(&reserve_lock);
    if (!result)
        wlr_log(WLR_ERROR, "ps5wl rammap: VA reservation of %llu bytes (alignment %llu) refused (reserved ranges so far: %u)",
                bytes, align, reserved_n);
    return result;
}

/* The window's GiB goes back just before its first WINDOW_OPEN: the core then inserts its own vm entry over the range (object-less, protection NONE), which proves nothing else holds it. */
extern int32_t sceKernelMunmap(void *address, size_t length);
static int ps5wl_session_rammap_release(unsigned long long va, unsigned long long bytes)
{
    return sceKernelMunmap((void *)(uintptr_t)va, (size_t)bytes) == 0 ? 0 : -EIO;
}

static const struct ps5wl_rammap_ops core_ops = {
    .ctl = ps5wl_core_ctl,
    .log = rammap_log,
    .reserve = ps5wl_session_rammap_reserve,
    .release = ps5wl_session_rammap_release,
};

static int gpud_rammap_attach(void *opaque,
                             const struct ps5wl_gpud_rammap_run *runs,
                             unsigned nruns, void **addresses, void **token)
{
    (void)opaque;
    if (!runs || !addresses || !token || !nruns ||
        nruns > PS5WL_RAMMAP_MAX_RUNS) return -EINVAL;
    *token = NULL;
    struct ps5wl_run *frames = calloc(nruns, sizeof(*frames));
    struct ps5wl_rammap_res *res = calloc(1, sizeof(*res));
    if (!frames || !res) {
        free(frames);
        free(res);
        return -ENOMEM;
    }
    for (unsigned i = 0; i < nruns; ++i) {
        frames[i].off = runs[i].offset;
        frames[i].len = runs[i].length;
    }
    const uint64_t t0 = rammap_now_ns();
    atomic_fetch_add_explicit(&rammap_fe.inflight, 1, memory_order_relaxed);
    atomic_store_explicit(&rammap_fe.inflight_since_ns, t0, memory_order_relaxed);
    pthread_mutex_lock(&rammap.lock);
    const uint64_t t1 = rammap_now_ns();
    int rc = ps5wl_rammap_attach(&core_ops, &rammap.budget,
                                 rammap.guest_ram_bytes, frames, nruns,
                                 res, addresses);
    atomic_store_explicit(&rammap_fe.budget_maps, rammap.budget.maps, memory_order_relaxed);
    atomic_store_explicit(&rammap_fe.budget_bytes, rammap.budget.bytes, memory_order_relaxed);
    pthread_mutex_unlock(&rammap.lock);
    const uint64_t t2 = rammap_now_ns();
    if (atomic_fetch_sub_explicit(&rammap_fe.inflight, 1, memory_order_relaxed) == 1)
        atomic_store_explicit(&rammap_fe.inflight_since_ns, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&rammap_fe.att, 1, memory_order_relaxed);
    if (rc) atomic_fetch_add_explicit(&rammap_fe.att_fail, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&rammap_fe.att_us_sum, (t2 - t0) / 1000u, memory_order_relaxed);
    rammap_max(&rammap_fe.att_us_max, (t2 - t0) / 1000u);
    rammap_max(&rammap_fe.att_wait_us_max, (t1 - t0) / 1000u);
    free(frames);
    if (rc && !res->live) {
        free(res);
        return rc;
    }
    *token = res;
    return rc; /* even a failed MAP can leave windows for this resource */
}

static int gpud_rammap_detach(void *opaque, void *token)
{
    (void)opaque;
    if (!token) return -EINVAL;
    const uint64_t t0 = rammap_now_ns();
    atomic_fetch_add_explicit(&rammap_fe.inflight, 1, memory_order_relaxed);
    atomic_store_explicit(&rammap_fe.inflight_since_ns, t0, memory_order_relaxed);
    pthread_mutex_lock(&rammap.lock);
    int rc = ps5wl_rammap_detach(&core_ops, &rammap.budget, token);
    atomic_store_explicit(&rammap_fe.budget_maps, rammap.budget.maps, memory_order_relaxed);
    atomic_store_explicit(&rammap_fe.budget_bytes, rammap.budget.bytes, memory_order_relaxed);
    pthread_mutex_unlock(&rammap.lock);
    const uint64_t t2 = rammap_now_ns();
    if (atomic_fetch_sub_explicit(&rammap_fe.inflight, 1, memory_order_relaxed) == 1)
        atomic_store_explicit(&rammap_fe.inflight_since_ns, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&rammap_fe.det, 1, memory_order_relaxed);
    if (rc) atomic_fetch_add_explicit(&rammap_fe.det_fail, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&rammap_fe.det_us_sum, (t2 - t0) / 1000u, memory_order_relaxed);
    rammap_max(&rammap_fe.det_us_max, (t2 - t0) / 1000u);
    if (!rc) free(token);
    return rc; /* a failed UNMAP retains the token and its guest-page pin */
}

/* The `rammap` line of the frontend beacon (printed behind "fe: "): the adapter's budget and latency ledger plus the core's own RAMMAP counters from the
 * ctl ledger (session_ps5_sys.c; absent in a host test, then the core fields read 0). */
extern unsigned long long ps5wl_fe_ctl_rammap_reply(unsigned long long *mapped_bytes, unsigned *nmaps, unsigned *nwindows,
                                                    unsigned *pt_pages, unsigned *quiesce) __attribute__((weak));
int ps5wl_fe_rammap_lines(char *buf, size_t cap);
int ps5wl_fe_rammap_lines(char *buf, size_t cap)
{
    unsigned long long core_bytes = 0, replies = 0;
    unsigned core_maps = 0, windows = 0, ptpages = 0, q = 0;
    if (ps5wl_fe_ctl_rammap_reply)
        replies = ps5wl_fe_ctl_rammap_reply(&core_bytes, &core_maps, &windows, &ptpages, &q);
    const uint64_t now = rammap_now_ns();
    const uint64_t since = atomic_load_explicit(&rammap_fe.inflight_since_ns, memory_order_relaxed);
    return snprintf(buf, cap,
        "rammap maps=%u mib=%llu win=%u ptpages=%u q=%u replies=%llu budget_maps=%u budget_mib=%llu"
        " att=%llu/%llu/%llu/%llu/%llu det=%llu/%llu/%llu/%llu infl=%u/%llu",
        core_maps, core_bytes >> 20, windows, ptpages, q, replies,
        atomic_load_explicit(&rammap_fe.budget_maps, memory_order_relaxed),
        atomic_load_explicit(&rammap_fe.budget_bytes, memory_order_relaxed) >> 20,
        atomic_load_explicit(&rammap_fe.att, memory_order_relaxed), atomic_load_explicit(&rammap_fe.att_fail, memory_order_relaxed),
        atomic_load_explicit(&rammap_fe.att_us_sum, memory_order_relaxed), atomic_load_explicit(&rammap_fe.att_us_max, memory_order_relaxed),
        atomic_load_explicit(&rammap_fe.att_wait_us_max, memory_order_relaxed),
        atomic_load_explicit(&rammap_fe.det, memory_order_relaxed), atomic_load_explicit(&rammap_fe.det_fail, memory_order_relaxed),
        atomic_load_explicit(&rammap_fe.det_us_sum, memory_order_relaxed), atomic_load_explicit(&rammap_fe.det_us_max, memory_order_relaxed),
        atomic_load_explicit(&rammap_fe.inflight, memory_order_relaxed),
        since && now > since ? (unsigned long long)((now - since) / 1000000u) : 0ull);
}

static int gpud_rammap_query(void *opaque, unsigned *state)
{
    (void)opaque;
    return ps5wl_rammap_quiesce_state(&core_ops, state);
}

static int gpud_rammap_done(void *opaque)
{
    (void)opaque;
    return ps5wl_rammap_quiesce_done(&core_ops);
}

static int gpud_rammap_fail(void *opaque)
{
    (void)opaque;
    return ps5wl_rammap_quiesce_fail(&core_ops);
}

static unsigned gpud_rammap_live(void *opaque)
{
    (void)opaque;
    pthread_mutex_lock(&rammap.lock);
    unsigned live = rammap.budget.maps;
    pthread_mutex_unlock(&rammap.lock);
    return live;
}

/* The core released guest RAM (QUERY ENXIO: lkl_host_mem_release revoked every
 * export before freeing the frame table). Bookkeeping only, never a ctl call:
 * an UNMAP could only answer ENOENT and the library would keep the window. */
static void gpud_rammap_forget(void *opaque, void *token)
{
    (void)opaque;
    if (!token) return;
    pthread_mutex_lock(&rammap.lock);
    ps5wl_rammap_forget_after_halt(token);
    pthread_mutex_unlock(&rammap.lock);
    free(token);
}

static void gpud_rammap_released(void *opaque)
{
    (void)opaque;
    pthread_mutex_lock(&rammap.lock);
    ps5wl_rammap_budget_reset_after_halt(&rammap.budget);
    pthread_mutex_unlock(&rammap.lock);
}

/* BOOT creates the guest frame table inside its blocking ctl call. The
 * preflight must run on another thread: QUERY is ENXIO until those frames
 * exist; the core gates virgl's FIRST kernel probe on GET_PARAM 0x10A1. */
static struct {
    pthread_t worker;
    atomic_bool cancel;
    bool started;
    int result;
    uint64_t guest_ram_bytes;
} preflight;

static void *rammap_boot_worker(void *unused)
{
    (void)unused;
    struct timespec now, delay = {.tv_nsec = 50000000};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const time_t deadline = now.tv_sec + 900; /* same bounded cold BOOT phase */
    unsigned attempts = 0, state = 0;
    int rc;
    do {
        if (atomic_load(&preflight.cancel)) {
            preflight.result = -ECANCELED;
            return NULL;
        }
        rc = ps5wl_rammap_quiesce_state(&core_ops, &state);
        if (rc != -ENXIO) break;
        ++attempts;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec >= deadline) {
            preflight.result = -ETIMEDOUT;
            wlr_log(WLR_ERROR, "RAMMAP frame table unavailable throughout 900 s BOOT phase; refusing virgl");
            return NULL;
        }
        nanosleep(&delay, NULL);
    } while (true);
    if (rc) {
        preflight.result = rc;
        wlr_log(WLR_ERROR, "RAMMAP readiness QUERY failed rc=%d after %u ENXIO polls", rc, attempts);
        return NULL;
    }
    /* BOOT may have failed after QUERY observed a ready frame table. Do not
     * start new mappings against a table the core is tearing down. */
    if (atomic_load(&preflight.cancel)) {
        preflight.result = -ECANCELED;
        return NULL;
    }
    struct ps5wl_rammap_selftest test = {0};
    pthread_mutex_lock(&rammap.lock);                     /* the arena and its windows are the budget's: serialized with attach/detach and the watcher */
    rc = ps5wl_rammap_selftest(&core_ops, &rammap.budget, preflight.guest_ram_bytes, &test);
    pthread_mutex_unlock(&rammap.lock);
    if (!rc && (!test.ok || test.leaked_maps)) rc = -EIO;
    if (!rc) rc = ps5wl_rammap_quiesce_arm(&core_ops);
    if (!rc) {
        static const struct ps5wl_gpud_rammap_ops ops = {
            .attach = gpud_rammap_attach,
            .detach = gpud_rammap_detach,
            .query = gpud_rammap_query,
            .done = gpud_rammap_done,
            .fail = gpud_rammap_fail,
            .live = gpud_rammap_live,
            .forget = gpud_rammap_forget,
            .released = gpud_rammap_released,
        };
        rc = ps5wl_gpud_rammap_enable(&ops, &rammap,
                                       preflight.guest_ram_bytes);
        if (rc) (void)ps5wl_rammap_quiesce_fail(&core_ops);
    }
    preflight.result = rc;
    wlr_log(rc ? WLR_ERROR : WLR_INFO,
            "RAMMAP BOOT-concurrent selftest+HALT arm %s rc=%d guest_ram=%llu MiB polls=%u step=%d",
            rc ? "refused" : "ready", rc,
            (unsigned long long)(preflight.guest_ram_bytes >> 20), attempts,
            test.step);
    return NULL;
}

int ps5wl_session_rammap_begin(uint64_t guest_ram_bytes)
{
    if (!guest_ram_bytes || (guest_ram_bytes & 0xfffu)) return -EINVAL;
    if (preflight.started) return -EALREADY;
    preflight.guest_ram_bytes = guest_ram_bytes;
    rammap.guest_ram_bytes = guest_ram_bytes;
    preflight.result = -EINPROGRESS;
    atomic_store(&preflight.cancel, false);
    int rc = pthread_create(&preflight.worker, NULL, rammap_boot_worker, NULL);
    if (rc) return -rc;
    preflight.started = true;
    return 0;
}

int ps5wl_session_rammap_finish(bool boot_failed)
{
    if (!preflight.started) return 0;
    if (boot_failed) atomic_store(&preflight.cancel, true);
    int rc = pthread_join(preflight.worker, NULL);
    preflight.started = false;
    return rc ? -rc : preflight.result;
}
#endif
