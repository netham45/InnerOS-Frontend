#define _GNU_SOURCE 1
#include "ps5wl_gpud.h"
#include "gpud_core.h"
#include "gpud_limits.h"
#include "ps5wl_gpu_budget.h"
#include "ps5wl_pmem.h"
#include <inttypes.h>
#include <stdatomic.h>
#include "../vtest/vtest.h"
#include "../render/render.h"
#include "vkr_renderer.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#ifndef PS5WL_GPUD_LOG_FWD
#define PS5WL_GPUD_LOG_FWD 0
#endif
#if PS5WL_GPUD_LOG_FWD
#include "../vtest/gpud_logfwd.h"
#endif
#ifdef PS5WL_PS5
#include "ps5log.h"
#endif

struct resource { uint32_t id; uint64_t blob, shm_bytes, mapped_shm_bytes, budget_bytes; bool imported; struct resource *next; };
struct context { uint32_t id; uint64_t host_bytes, device_bytes, budget_bytes; unsigned allocations, callbacks; struct resource *resources; gpud_retire_fn retire; void *opaque; struct context *next; };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
/* Who holds `lock` and since when (read by the gpud watchdog when a thread stays blocked: gpud_core_lock_owner).  The owner fields have a
 * mutex of their own, taken for a few stores, never across anything that blocks. */
static pthread_mutex_t lock_owner_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t lock_owner_thread;
static uint64_t lock_owner_since_ms;
static const char *lock_owner_what;
static bool lock_owned;
static uint64_t core_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static void core_lock(const char *what)
{
    pthread_mutex_lock(&lock);
    const uint64_t now = core_now_ms();
    pthread_mutex_lock(&lock_owner_mu);
    lock_owner_thread = pthread_self();
    lock_owner_since_ms = now;
    lock_owner_what = what;
    lock_owned = true;
    pthread_mutex_unlock(&lock_owner_mu);
}
static void core_unlock(void)
{
    pthread_mutex_lock(&lock_owner_mu);
    lock_owned = false;
    pthread_mutex_unlock(&lock_owner_mu);
    pthread_mutex_unlock(&lock);
}
bool gpud_core_lock_owner(pthread_t *thread, uint64_t *since_ms, const char **what)
{
    pthread_mutex_lock(&lock_owner_mu);
    const bool owned = lock_owned;
    if (owned) {
        *thread = lock_owner_thread;
        *since_ms = lock_owner_since_ms;
        *what = lock_owner_what;
    }
    pthread_mutex_unlock(&lock_owner_mu);
    return owned;
}
static pthread_mutex_t cb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t callbacks_idle = PTHREAD_COND_INITIALIZER;
static struct context *contexts;
/* Tracked mapping views are guarded by cb_lock; imported aliases are not
 * distinct physical pages and must not be summed as memory consumption. */
static struct gpud_core_memory_snapshot memory_totals;
static void gpud_memory_peaks_locked(void)
{
    if (memory_totals.host_charged > memory_totals.host_peak)
        memory_totals.host_peak = memory_totals.host_charged;
    if (memory_totals.owned_shm_mapped > memory_totals.owned_shm_peak)
        memory_totals.owned_shm_peak = memory_totals.owned_shm_mapped;
    if (memory_totals.imported_shm_mapped > memory_totals.imported_shm_peak)
        memory_totals.imported_shm_peak = memory_totals.imported_shm_mapped;
}
static uint32_t next_id = 1;
static atomic_uint_fast32_t next_resource = 0x80000000u; /* Venus host blobs stay above virgl's guest-owned low-half IDs. */
static unsigned context_count, max_contexts;
#ifdef PS5WL_PS5
#define GPUD_DEFAULT_CONTEXTS 64
/* Per-context HOST_VISIBLE admission. The direct pool grows on demand from whatever direct memory the console has left
 * (ps5_venus_pool.h) up to the core's 4 GiB pool cap, and the gpu budget (pool charge against the direct limit, flexible window
 * for the SHM spill) is what really bounds it: this per-context cap must not be the smaller number. */
#define GPUD_DEFAULT_HOST_MIB 4096
/* 12 GiB direct total - 8 GiB guest donation - 512 MiB Venus pool leaves
 * 3.5 GiB before RADV, VideoOut and virgl staging. Keep 512 MiB uncommitted. */
#define GPUD_DEFAULT_DEVICE_MIB 3072
#else
#define GPUD_DEFAULT_CONTEXTS 32
#define GPUD_DEFAULT_HOST_MIB 512
#define GPUD_DEFAULT_DEVICE_MIB 1024
#endif
static bool started;
static bool renderer_fini_done;
static atomic_bool stopping, wedged;
static uint64_t host_limit, device_limit;
static uint64_t gpud_host_limit(const struct ps5wl_gpud_config *config)
{
    return config->host_bytes_per_ctx ? config->host_bytes_per_ctx :
           (uint64_t)GPUD_DEFAULT_HOST_MIB * 1024 * 1024;
}
static uint64_t gpud_device_limit(const struct ps5wl_gpud_config *config)
{
    return config->device_bytes_per_ctx ? config->device_bytes_per_ctx :
           (uint64_t)GPUD_DEFAULT_DEVICE_MIB * 1024 * 1024;
}
static atomic_uint_fast64_t fd_exports;
static void logger(enum virgl_log_level_flags level, const char *message, void *opaque);
void gpud_record_fd_export(void) { atomic_fetch_add(&fd_exports, 1); }
uint64_t gpud_fd_export_count(void) { return atomic_load(&fd_exports); }
bool gpud_is_wedged(void) { return atomic_load(&wedged); }
uint32_t gpud_core_new_resource_id(void)
{
    uint_fast32_t id = atomic_fetch_add(&next_resource, 1);
    return id >= 0x80000000u && id <= UINT32_MAX ? (uint32_t)id : 0;
}
struct gpud_core_memory_snapshot gpud_core_memory_snapshot(void)
{
    struct gpud_core_memory_snapshot snapshot = {0};
    pthread_mutex_lock(&cb_lock);
    snapshot = memory_totals;
    pthread_mutex_unlock(&cb_lock);
    return snapshot;
}
bool gpud_core_memory_try_snapshot(struct gpud_core_memory_snapshot *snapshot)
{
    if (!snapshot || pthread_mutex_trylock(&cb_lock))
        return false;
    *snapshot = memory_totals;
    pthread_mutex_unlock(&cb_lock);
    return true;
}
void gpud_mark_wedged(uint32_t ctx, const char *reason)
{
    atomic_store(&wedged, true);
    atomic_store(&stopping, true);
    char message[256];
    snprintf(message, sizeof(message), "gpud wedged: ctx=%u %s; preserving devices, mappings and Vulkan DSO",
             ctx, reason);
    logger(VIRGL_LOG_LEVEL_ERROR, message, NULL);
}
bool gpud_memory_reserve(uint32_t id, bool host, uint64_t bytes)
{
#ifdef PS5WL_PS5
    /* vkr calls this before creating either a private HOST_VISIBLE allocation
     * or an exported blob. Charge it once at allocation time; the direct-pool
     * slice is already included in the pool's 512 MiB reservation, so this
     * additional conservative admission bounds process RSS, not physical
     * direct usage. The existing vkr failure path returns Vulkan OOM. */
    if (host && ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_SHM, bytes))
        return false;
#endif
    bool ok = false;
    pthread_mutex_lock(&cb_lock);
    for (struct context *c = contexts; c; c = c->next) if (c->id == id) {
        uint64_t *used = host ? &c->host_bytes : &c->device_bytes;
        uint64_t limit = host ? host_limit : device_limit;
        if (*used <= limit && bytes <= limit - *used &&
            (!host || bytes <= UINT64_MAX - memory_totals.host_charged) &&
            c->allocations < 65536) {
            *used += bytes; c->allocations++; ok = true;
            if (host) {
                memory_totals.host_charged += bytes;
                c->budget_bytes += bytes;       /* PS5: charged to the flexible window above, until a refund */
                gpud_memory_peaks_locked();
            }
        } else {
            char message[192];
            snprintf(message, sizeof(message),
                     "quota rejected context=%u host=%u used=%" PRIu64 " request=%" PRIu64
                     " limit=%" PRIu64 " allocations=%u",
                     id, host, *used, bytes, limit, c->allocations);
            logger(VIRGL_LOG_LEVEL_ERROR, message, NULL);
        }
        break;
    }
    pthread_mutex_unlock(&cb_lock);
#ifdef PS5WL_PS5
    if (host && !ok)
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, bytes);
#endif
    return ok;
}
void gpud_memory_free(uint32_t id, uint64_t blob, bool host, uint64_t bytes, bool budget_charged)
{
    bool release_budget = false;
    pthread_mutex_lock(&cb_lock);
    for (struct context *c = contexts; c; c = c->next) if (c->id == id) {
        /* An exported resource keeps the same SHM pages alive after vkFreeMemory.
         * Transfer its charge instead of permitting allocations to bypass the quota.
         * Ignore already charged entries if the guest reuses a Vulkan object ID. */
        if (host && blob) {
            for (struct resource *r = c->resources; r; r = r->next) {
                if (r->blob == blob && !r->shm_bytes) {
                    r->shm_bytes = bytes;
                    r->budget_bytes = budget_charged ? bytes : 0;   /* the resource now holds the flexible charge, if any */
                    r->mapped_shm_bytes = bytes;
                    memory_totals.owned_shm_mapped += bytes;
                    gpud_memory_peaks_locked();
                    pthread_mutex_unlock(&cb_lock);
                    return;
                }
            }
        }
        uint64_t *used = host ? &c->host_bytes : &c->device_bytes;
        *used -= bytes; c->allocations--;
        release_budget = host && budget_charged;
        if (host) memory_totals.host_charged -= bytes;
        if (release_budget) c->budget_bytes -= bytes;
        break;
    }
    pthread_mutex_unlock(&cb_lock);
#ifdef PS5WL_PS5
    if (release_budget)
        ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, bytes);
#endif
}
void gpud_memory_release_ex(uint32_t id, bool host, uint64_t bytes, bool budget_charged)
{
    gpud_memory_free(id, 0, host, bytes, budget_charged);
}
void gpud_memory_release(uint32_t id, bool host, uint64_t bytes)
{
    gpud_memory_release_ex(id, host, bytes, true);
}
/* A host-visible allocation that landed on the direct pool occupies memory the pool already reserved; it does not hold
 * flexible pages.  vkAllocateMemory reserves before the backing is known, so the flexible-window charge is handed back
 * here once the backing is the pool (the quota charge stays).  Without this the 409 MiB window capped ALL Venus
 * host-visible memory, pool included. */
void gpud_memory_budget_refund(uint32_t id, uint64_t bytes)
{
    bool refund = false;
    pthread_mutex_lock(&cb_lock);
    for (struct context *c = contexts; c; c = c->next) if (c->id == id) {
        if (c->budget_bytes >= bytes) { c->budget_bytes -= bytes; refund = true; }
        break;
    }
    pthread_mutex_unlock(&cb_lock);
#ifdef PS5WL_PS5
    if (refund) ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, bytes);
#else
    (void)refund;
#endif
}
static void retire(uint32_t id, uint32_t ring, uint64_t fence)
{
    struct context *entry = NULL;
    gpud_retire_fn fn = NULL;
    void *opaque = NULL;
    pthread_mutex_lock(&cb_lock);
    for (struct context *c = contexts; c; c = c->next) {
        if (c->id == id) {
            fn = c->retire; opaque = c->opaque;
            if (fn) { entry = c; c->callbacks++; }
            break;
        }
    }
    pthread_mutex_unlock(&cb_lock);
    /* Quarantined Vulkan queue threads can outlive the front-end client. */
    if (fn) {
        fn(opaque, ring, fence);
        pthread_mutex_lock(&cb_lock);
        entry->callbacks--;
        pthread_cond_broadcast(&callbacks_idle);
        pthread_mutex_unlock(&cb_lock);
    }
}
static void logger(enum virgl_log_level_flags level, const char *message, void *opaque)
{
    (void)level; (void)opaque;
#if PS5WL_GPUD_LOG_FWD
    if (strstr(message, "Illegal resource ")) gpud_resource_postmortem(message);
#endif
#ifdef PS5WL_PS5
    ps5log("gpud: %s", message);
#else
    fprintf(stderr, "%s\n", message);
#endif
}
static const struct vkr_renderer_callbacks callbacks = { .debug_logger = logger, .retire_fence = retire };
size_t gpud_core_capset(void *data) { return vkr_get_capset(data, 0); }
uint32_t gpud_core_context_create(const char *name, gpud_retire_fn fn, void *opaque)
{
    struct context *c = calloc(1, sizeof(*c));
    if (!c || !fn || atomic_load(&stopping)) { free(c); return 0; }
    core_lock("context_create");
    if (!started || atomic_load(&stopping) || context_count >= max_contexts || !next_id) goto fail;
    c->id = next_id++;
    c->retire = fn; c->opaque = opaque;
    if (!vkr_renderer_create_context(c->id, 4, strlen(name), name)) goto fail;
    pthread_mutex_lock(&cb_lock);
    c->next = contexts; contexts = c;
    pthread_mutex_unlock(&cb_lock);
    context_count++;
    char message[256];
    snprintf(message, sizeof(message), "context created id=%u name=%.160s contexts=%u",
             c->id, name, context_count);
    logger(VIRGL_LOG_LEVEL_INFO, message, NULL);
    core_unlock();
    return c->id;
fail:
    core_unlock(); free(c); return 0;
}
void gpud_core_context_destroy(uint32_t id)
{
    core_lock("context_destroy");
    pthread_mutex_lock(&cb_lock);
    struct context *entry = contexts;
    while (entry && entry->id != id) entry = entry->next;
    if (entry) {
        entry->retire = NULL; entry->opaque = NULL;
        while (entry->callbacks) pthread_cond_wait(&callbacks_idle, &cb_lock);
    }
    pthread_mutex_unlock(&cb_lock);
    vkr_renderer_destroy_context(id);
    if (gpud_is_wedged()) {
        struct gpud_core_memory_snapshot retained = gpud_core_memory_snapshot();
        char message[384];
        snprintf(message, sizeof(message),
                 "context destroy retained id=%u wedged=1 venus_host_charged_live=%" PRIu64
                 " venus_owned_shm_mapped_live=%" PRIu64 " venus_imported_shm_mapped_live=%" PRIu64
                 " venus_host_charge_peak=%" PRIu64 " venus_owned_shm_peak=%" PRIu64
                 " venus_imported_shm_peak=%" PRIu64,
                 id, retained.host_charged, retained.owned_shm_mapped,
                 retained.imported_shm_mapped, retained.host_peak,
                 retained.owned_shm_peak, retained.imported_shm_peak);
        logger(VIRGL_LOG_LEVEL_ERROR, message, NULL);
        core_unlock();
        return;
    }
    pthread_mutex_lock(&cb_lock);
    struct context **p = &contexts;
    while (*p && (*p)->id != id) p = &(*p)->next;
    if (*p) {
        struct context *c = *p;
        unsigned resources = 0;
        while (c->resources) {
            struct resource *r = c->resources;
            c->resources = r->next;
            if (r->imported) memory_totals.imported_shm_mapped -= r->mapped_shm_bytes;
            else memory_totals.owned_shm_mapped -= r->mapped_shm_bytes;
            free(r);
            resources++;
        }
        memory_totals.host_charged -= c->host_bytes;
#ifdef PS5WL_PS5
        uint64_t release_host_budget = c->budget_bytes;
#endif
        struct gpud_core_memory_snapshot remaining = memory_totals;
        char message[512];
        snprintf(message, sizeof(message),
                 "context destroyed id=%u resources_released=%u released_host_charge_bytes=%" PRIu64
                 " released_device_charge_bytes=%" PRIu64 " contexts=%u venus_host_charged_live=%" PRIu64
                 " venus_owned_shm_mapped_live=%" PRIu64 " venus_imported_shm_mapped_live=%" PRIu64
                 " venus_host_charge_peak=%" PRIu64 " venus_owned_shm_peak=%" PRIu64
                 " venus_imported_shm_peak=%" PRIu64,
                 id, resources, c->host_bytes, c->device_bytes, context_count - 1,
                 remaining.host_charged, remaining.owned_shm_mapped,
                 remaining.imported_shm_mapped, remaining.host_peak,
                 remaining.owned_shm_peak, remaining.imported_shm_peak);
        *p = c->next; free(c); context_count--;
#ifdef PS5WL_PS5
        if (release_host_budget)
            ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_SHM, release_host_budget);
#endif
        logger(VIRGL_LOG_LEVEL_INFO, message, NULL);
    }
    pthread_mutex_unlock(&cb_lock);
    core_unlock();
}
bool gpud_core_submit(uint32_t ctx, void *data, uint32_t size)
{
    if (atomic_load(&stopping)) return false;
    core_lock("submit_cmd");
    bool ok = vkr_renderer_submit_cmd(ctx, data, size);
    core_unlock(); return ok;
}
bool gpud_core_fence(uint32_t ctx, uint32_t flags, uint32_t ring, uint64_t fence)
{
    if (atomic_load(&stopping) || ring >= 64 || (flags & ~1u)) return false;
    core_lock("submit_fence");
    bool ok = vkr_renderer_submit_fence(ctx, flags, ring, fence);
    core_unlock(); return ok;
}
#if PS5WL_GPUD_PMEM_STATS
static uint64_t blob_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
/* BLOB_MARK starts a step, BLOB_STEP(i) adds the time since the mark to step i (see enum ps5wl_pmem_blob_step). */
#define BLOB_MARK() (blob_mark = blob_now_ns())
#define BLOB_STEP(i) (blob_step[(i)] += blob_now_ns() - blob_mark)
#else
#define BLOB_MARK() ((void)0)
#define BLOB_STEP(i) ((void)0)
#endif
int gpud_core_blob(uint32_t ctx, uint32_t res, uint64_t blob, uint64_t size,
                   uint32_t flags, uint32_t *map_info,
                   uint64_t *pool_handle, uint64_t *pool_offset)
{
    /* flags: MAPPABLE | SHAREABLE | CROSS_DEVICE (S1: a shareable blob is the ordinary SHM object; vkr refuses it unless the memory was allocated as external) */
    if (!res || !size || size > UINT64_MAX - 16383 || (flags & ~7u)) return -1;
    size = (size + 16383) & ~UINT64_C(16383);
    enum virgl_resource_fd_type type;
    struct virgl_resource_vulkan_info info;
    int fd = -1;
    uint64_t direct_handle = 0, direct_offset = 0;
    const char *failure = "missing-context/duplicate-resource/stopping";
#if PS5WL_GPUD_PMEM_STATS
    uint64_t blob_step[PS5WL_PMEM_BLOB_STEPS] = { 0 };
    const uint64_t blob_start = blob_now_ns();
    uint64_t blob_mark = blob_start;
#endif
    core_lock("blob");
    BLOB_STEP(PS5WL_PMEM_BLOB_LOCK_WAIT);
    struct context *c = contexts;
    while (c && c->id != ctx) c = c->next;
    struct resource *entry = c ? c->resources : NULL;
    while (entry && entry->id != res) entry = entry->next;
    bool ok = false;
    if (!c || entry || atomic_load(&stopping)) goto out;
    failure = "resource-record";
    BLOB_MARK();
    entry = calloc(1, sizeof(*entry));
    BLOB_STEP(PS5WL_PMEM_BLOB_ALLOC);
    if (!entry) goto out;
    failure = "host-quota";
    BLOB_MARK();
    if (!blob && !gpud_memory_reserve(ctx, true, size)) { free(entry); goto out; }
    BLOB_STEP(PS5WL_PMEM_BLOB_RESERVE);
    failure = "vkr-resource-create";
    BLOB_MARK();
    ok = vkr_renderer_create_resource(ctx, res, blob, size, flags, &type, &fd, map_info, &info,
                                      pool_handle ? &direct_handle : NULL,
                                      pool_offset ? &direct_offset : NULL);
    BLOB_STEP(PS5WL_PMEM_BLOB_VKR);
    if (ok && type != VIRGL_RESOURCE_FD_SHM
#ifdef PS5WL_PS5
        && !(type == VIRGL_RESOURCE_FD_DMEM && direct_handle && !(direct_offset & 16383) &&
             (flags & VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE) &&
             !(flags & (VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE |
                        VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE)))
#endif
        ) {
        failure = "renderer-fd-type";
        if (fd >= 0) close(fd);
        fd = -1;
        vkr_renderer_destroy_resource(ctx, res);
        ok = false;
    }
    if (!ok) {
        if (!blob) gpud_memory_release(ctx, true, size);
        free(entry);
    } else {
        BLOB_MARK();
        entry->id = res; entry->blob = blob;
        entry->shm_bytes = entry->mapped_shm_bytes = blob ? 0 : size;
        entry->budget_bytes = blob ? 0 : size;       /* a guest SHM blob is flexible memory */
        pthread_mutex_lock(&cb_lock);
        entry->next = c->resources; c->resources = entry;
        memory_totals.owned_shm_mapped += entry->mapped_shm_bytes;
        gpud_memory_peaks_locked();
        pthread_mutex_unlock(&cb_lock);
        BLOB_STEP(PS5WL_PMEM_BLOB_PUBLISH);
    }
out:
    core_unlock();
#if PS5WL_GPUD_PMEM_STATS
    ps5wl_pmem_blob(ctx, blob_step, blob_now_ns() - blob_start);
#endif
    if (!ok) {
#ifdef PS5WL_PS5
        ps5log("gpud Venus blob refuse ctx=%u res=%u blob=%llu size=%llu flags=0x%x stage=%s",
               ctx, res, (unsigned long long)blob, (unsigned long long)size,
               flags, failure);
#else
        (void)failure;
#endif
        return -1;
    }
#ifdef PS5WL_PS5
    if (type == VIRGL_RESOURCE_FD_DMEM) {
        *pool_handle = direct_handle;
        *pool_offset = direct_offset;
        return GPUD_BLOB_DIRECT;
    }
#endif
    if (pool_handle) *pool_handle = 0;
    if (pool_offset) *pool_offset = 0;
    return fd;
}
#undef BLOB_MARK
#undef BLOB_STEP
int gpud_core_import(uint32_t ctx, uint32_t res, int fd, uint64_t size)
{
    if (fd < 0) return EINVAL;
    if (!res || !size || size > SIZE_MAX) { close(fd); return EINVAL; }
    int error = ENOENT;
    core_lock("import");
    struct context *c = contexts;
    while (c && c->id != ctx) c = c->next;
    if (atomic_load(&stopping)) { error = EBUSY; goto out; }
    if (!c) goto out;
    struct resource *entry = c->resources;
    while (entry && entry->id != res) entry = entry->next;
    if (entry) { error = EEXIST; goto out; }
    entry = calloc(1, sizeof(*entry));
    if (!entry) { error = ENOMEM; goto out; }
    if (!vkr_renderer_import_resource(ctx, res, VIRGL_RESOURCE_FD_SHM, fd, size)) {
        free(entry); fd = -1; error = EINVAL; goto out;      /* vkr consumed the descriptor */
    }
    fd = -1;
    entry->id = res; entry->imported = true; entry->mapped_shm_bytes = size;
    pthread_mutex_lock(&cb_lock);
    entry->next = c->resources; c->resources = entry;
    memory_totals.imported_shm_mapped += size;
    gpud_memory_peaks_locked();
    pthread_mutex_unlock(&cb_lock);
    error = 0;
out:
    core_unlock();
    if (fd >= 0) close(fd);                                  /* not handed to vkr */
    return error;
}
bool gpud_core_unref(uint32_t ctx, uint32_t res)
{
    core_lock("unref");
    if (gpud_is_wedged()) { core_unlock(); return true; }
    vkr_renderer_destroy_resource(ctx, res);
    if (gpud_is_wedged()) { core_unlock(); return true; }
    struct context *c = contexts;
    while (c && c->id != ctx) c = c->next;
    pthread_mutex_lock(&cb_lock);
    struct resource **p = c ? &c->resources : NULL;
    while (p && *p && (*p)->id != res) p = &(*p)->next;
    struct resource *entry = p ? *p : NULL;
    if (entry) {
        *p = entry->next;
        if (entry->imported) memory_totals.imported_shm_mapped -= entry->mapped_shm_bytes;
        else memory_totals.owned_shm_mapped -= entry->mapped_shm_bytes;
    }
    pthread_mutex_unlock(&cb_lock);
    const bool found = entry != NULL;
    if (entry) {
        if (entry->shm_bytes) gpud_memory_release_ex(ctx, true, entry->shm_bytes, entry->budget_bytes != 0);
        free(entry);
    }
    core_unlock();
    return found;
}
#if PS5WL_GPUD_LOG_FWD
/* Default-off: Mesa/Zink/RADV log to stderr, which nothing reads on the console. Forward it (rate limited,
 * deduplicated; see gpud_logfwd.h). vrend/virgl messages already arrive through logger() above. */
static void logfwd_emit(void *ctx, const char *text)
{
    (void)ctx;
#ifdef PS5WL_PS5
    ps5log("gpud stderr: %s", text);
#else
    printf("gpud stderr: %s\n", text);
    fflush(stdout);
#endif
}
static struct gpud_logfwd_pipe logfwd;
#endif

int ps5wl_gpud_start(const struct ps5wl_gpud_config *config)
{
    const struct ps5wl_gpud_config zero = {0};
    if (!config) config = &zero;
    if (started) return -EALREADY;
    max_contexts = config->max_ctx ? config->max_ctx : GPUD_DEFAULT_CONTEXTS;
    host_limit = gpud_host_limit(config);
    device_limit = gpud_device_limit(config);
    pthread_mutex_lock(&cb_lock);
    memory_totals = (struct gpud_core_memory_snapshot){0};
    pthread_mutex_unlock(&cb_lock);
    atomic_store(&fd_exports, 0);
    atomic_store(&stopping, false);
    atomic_store(&wedged, false);
    renderer_fini_done = false;
#if PS5WL_GPUD_LOG_FWD
    {
        int fwd = gpud_logfwd_start(&logfwd, logfwd_emit, NULL); /* -EALREADY on a restart: the capture just stays */
        logger(VIRGL_LOG_LEVEL_INFO, fwd && fwd != -EALREADY ? "gpud log forwarding failed to start" : "gpud log forwarding of stderr on", NULL);
    }
#endif
    if (!vkr_renderer_init(VKR_RENDERER_THREAD_SYNC | VKR_RENDERER_ASYNC_FENCE_CB, &callbacks)) return -ENODEV;
    started = true;
    const char *path = config->vtest_path;
    if (!path) path = getenv("VTEST_SOCKET_NAME");
    if (!path) path = PS5WL_GPUD_VTEST_PATH;
    int result = gpud_vtest_start(path);
    if (!result) result = gpud_render_start(config->render_path ? config->render_path : PS5WL_GPUD_RENDER_PATH);
    if (result) {
        int drain_result = ps5wl_gpud_stop(1000);
        if (drain_result) return drain_result;
    }
    return result;
}
int ps5wl_gpud_stop(unsigned drain_ms)
{
    if (!started) return 0;
    atomic_store(&stopping, true);
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: vtest shutdown begin", NULL);
    int shutdown_result = gpud_vtest_shutdown(drain_ms);
    if (shutdown_result) {
        gpud_mark_wedged(0, "vtest accept shutdown timed out; retaining native GPU resources");
        return -EBUSY;
    }
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: vtest shutdown end", NULL);
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: render shutdown begin", NULL);
    gpud_render_shutdown();
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: render shutdown end", NULL);
    clock_gettime(CLOCK_MONOTONIC, &end);
    int64_t elapsed = (end.tv_sec - start.tv_sec) * INT64_C(1000) +
                      (end.tv_nsec - start.tv_nsec) / 1000000;
    unsigned left = elapsed < drain_ms ? drain_ms - elapsed : 0;
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: vtest client drain begin", NULL);
    int result = gpud_vtest_drain(left);
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: vtest client drain end", NULL);
    clock_gettime(CLOCK_MONOTONIC, &end);
    elapsed = (end.tv_sec - start.tv_sec) * INT64_C(1000) +
              (end.tv_nsec - start.tv_nsec) / 1000000;
    left = elapsed < drain_ms ? drain_ms - elapsed : 0;
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: render client drain begin", NULL);
    int render_result = gpud_render_drain(left);
    logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: render client drain end", NULL);
    if (result || render_result) {
        gpud_mark_wedged(0, "drain timed out");
        return -EBUSY;
    }
    if (gpud_is_wedged()) return -EBUSY;
    if (!renderer_fini_done) {
        logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: renderer fini begin", NULL);
        vkr_renderer_fini();
        renderer_fini_done = true;
        logger(VIRGL_LOG_LEVEL_INFO, "gpud stop: renderer fini end", NULL);
    }
    if (gpud_is_wedged()) return -EBUSY;
    started = false;
    char message[96];
    snprintf(message, sizeof(message), "gpud stopped: Vulkan fd-export calls=%" PRIu64, gpud_fd_export_count());
    logger(VIRGL_LOG_LEVEL_INFO, message, NULL);
    return 0;
}
