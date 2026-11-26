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

/* RAMMAP windows are raw PTEs the core enters into the caller's pmap: the
 * kernel's VM map knows nothing about them. A VA that is merely "unmapped"
 * (mmap + munmap, which is all the library's default pick does) is therefore
 * free for ANY other mmap in this process (Mesa, RADV, libc, thread stacks)
 * and was even handed out twice by the self-test itself (g35, step 7). Every
 * range the library may enter PTEs into is RESERVED in the VM map with
 * sceKernelReserveVirtualRange (what RADV uses for its own windows: an entry
 * with no backing and no budget charge) and the reservation is never
 * released while the process lives, so no allocator can land on a live
 * window, before or after it is mapped or unmapped. */
extern int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
static struct { uint64_t va, len; } picked[8];
static unsigned picked_n;
static pthread_mutex_t pick_lock = PTHREAD_MUTEX_INITIALIZER;
unsigned long long ps5wl_session_rammap_pick_va(unsigned long long bytes)
{
    const uint64_t group = 0x4000;
    unsigned long long result = 0;
    pthread_mutex_lock(&pick_lock);
    if (bytes && !(bytes & (group - 1)) && picked_n < sizeof(picked) / sizeof(picked[0])) {
        void *at = NULL;
        if (sceKernelReserveVirtualRange(&at, (size_t)bytes, 0, (size_t)group) == 0 && at &&
            !((uintptr_t)at & (group - 1))) {
            picked[picked_n].va = (uint64_t)(uintptr_t)at;
            picked[picked_n].len = bytes;
            picked_n++;
            result = (uintptr_t)at;
        }
    }
    pthread_mutex_unlock(&pick_lock);
    if (!result)
        wlr_log(WLR_ERROR, "ps5wl rammap: VA reservation of %llu bytes refused (reserved ranges so far: %u)",
                bytes, picked_n);
    return result;
}

static const struct ps5wl_rammap_ops core_ops = {
    .ctl = ps5wl_core_ctl,
    .log = rammap_log,
    .pick_va = ps5wl_session_rammap_pick_va,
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
    pthread_mutex_lock(&rammap.lock);
    int rc = ps5wl_rammap_attach(&core_ops, &rammap.budget,
                                 rammap.guest_ram_bytes, frames, nruns,
                                 res, addresses);
    pthread_mutex_unlock(&rammap.lock);
    free(frames);
    if (rc) {
        free(res); /* the library owns any tracked rollback windows */
        return rc;
    }
    *token = res;
    return 0;
}

static int gpud_rammap_detach(void *opaque, void *token)
{
    (void)opaque;
    if (!token) return -EINVAL;
    pthread_mutex_lock(&rammap.lock);
    int rc = ps5wl_rammap_detach(&core_ops, &rammap.budget, token);
    pthread_mutex_unlock(&rammap.lock);
    if (!rc) free(token);
    return rc; /* a failed UNMAP retains the token and its guest-page pin */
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

static unsigned gpud_rammap_reap(void *opaque)
{
    (void)opaque;
    pthread_mutex_lock(&rammap.lock);
    unsigned remaining = ps5wl_rammap_reap(&core_ops, &rammap.budget);
    pthread_mutex_unlock(&rammap.lock);
    return remaining;
}

static unsigned gpud_rammap_live(void *opaque)
{
    (void)opaque;
    pthread_mutex_lock(&rammap.lock);
    unsigned live = rammap.budget.maps + rammap.budget.lost_maps;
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
    rc = ps5wl_rammap_selftest(&core_ops, preflight.guest_ram_bytes, &test);
    if (!rc && (!test.ok || test.leaked_maps)) rc = -EIO;
    if (!rc) rc = ps5wl_rammap_quiesce_arm(&core_ops);
    if (!rc) {
        static const struct ps5wl_gpud_rammap_ops ops = {
            .attach = gpud_rammap_attach,
            .detach = gpud_rammap_detach,
            .query = gpud_rammap_query,
            .done = gpud_rammap_done,
            .fail = gpud_rammap_fail,
            .reap = gpud_rammap_reap,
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
    if (!guest_ram_bytes || (guest_ram_bytes & 0x3fffu)) return -EINVAL;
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
