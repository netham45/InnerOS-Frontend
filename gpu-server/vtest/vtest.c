#define _GNU_SOURCE
#include "vtest.h"
#include "ps5wl_gpud.h"
#include "thread_profile.h"
#include "gpud_core.h"
#ifdef PS5WL_PS5
#include "ps5_venus_pool.h"
#endif
#include "unix_listener.h"
#include "vtest_protocol.h"
#ifdef PS5WL_GPUD
#include "virglrenderer.h"
#include "virgl_hw.h"
#include "vrend/vrend_winsys.h"
#include "pipe/p_state.h"
#include "util/u_format.h"
#include "util/u_hash_table.h"
#include "util/u_math.h"
#include "util/anon_file.h"
#include "util/u_pointer.h"
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/mman.h>
#ifdef PS5WL_PS5
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <dlfcn.h>
#include "ps5log.h"
#endif

/* R4r uses one startup-owned direct pool for large virgl staging. The
 * no-direct-memory R4q' binary remains a separate frozen build variant. */
#ifndef PS5WL_GPUD_DIRECT_STAGING
#define PS5WL_GPUD_DIRECT_STAGING 1
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD) && PS5WL_GPUD_DIRECT_STAGING
#include "ps5_staging_pool.h"
#endif
/* Advertise persistent GL buffers only when the real HOST3D SHM bridge is
 * included. The console-proven virgl path stays at GL 4.3 by default. */
#ifndef PS5WL_GPUD_HOST3D
#define PS5WL_GPUD_HOST3D 0
#endif
/* A diagnostic-only five-second idle snapshot of the last Venus vtest command.
 * Disabled in production so ordinary idle clients keep their infinite poll. */
#ifndef PS5WL_GPUD_VTEST_TRACE
#define PS5WL_GPUD_VTEST_TRACE 0
#endif
/* PS5 production trace; native tests may opt in without enabling the watchdog. */
#ifndef PS5WL_GPUD_SLOW_REQUEST
#ifdef PS5WL_PS5
#define PS5WL_GPUD_SLOW_REQUEST 1
#else
#define PS5WL_GPUD_SLOW_REQUEST 0
#endif
#endif

#define LIMIT 4096u
#define MAX_CLIENTS 64u /* Includes the guest's anchor socket and transient GL probes. */
#define MAX_WORDS (4u * 1024u * 1024u)
struct sync { uint64_t value; bool live; };
struct point { uint32_t id; uint64_t value; };
struct pending { struct pending *next; uint64_t fence, submitted_ms; uint32_t ring; unsigned count; struct point points[]; };
struct waiting { struct waiting *next; int readfd, writefd; uint64_t deadline; bool any; unsigned count; struct point points[]; };
/* The shared-memory object behind a resource of this connection (an own blob or an import), by identity: the compositor resolves a linux-dmabuf descriptor with it (S2). */
struct owned { struct owned *next; uint32_t id; dev_t dev; ino_t ino; };
#ifdef PS5WL_GPUD
struct virgl_resource {
    uint32_t id, target, format, width, height, depth, array_size, last_level;
    unsigned references;
    struct iovec staging;
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
    struct ps5wl_staging_allocation direct;
#endif
    /* Host3d blob: vrend owns a persistently mapped GL buffer; the FreeBSD
     * core imports this SHM object into the guest.  A byte shadow reconciles
     * CPU and GPU writes without overwriting disjoint concurrent changes. */
    uint8_t *blob_gpu, *blob_shm, *blob_shadow;
    size_t blob_size;
#ifdef PS5WL_PS5
    struct ps5wl_venus_allocation blob_direct; /* guest slice + private shadow */
    struct virgl_resource *pool_quarantine_next;
    bool blob_exposed; /* reply may have exposed this direct slice to core */
#endif
    bool blob_counted;
    bool backing_attached;
    /* A high-bit Venus resource imported into vrend owns its own SHM fd;
     * these fields are separate from the host3d mirror's blob_size. */
    bool venus_import;
    dev_t venus_dev;
    ino_t venus_ino;
    uint64_t venus_size;
};
struct virgl_ref { struct virgl_ref *next; struct virgl_resource *resource; };
#endif
#ifdef PS5WL_PS5
struct ps5wl_dmem_blob_reply {
    uint32_t kind, reserved;
    uint64_t pool_handle, pool_offset;
};
_Static_assert(sizeof(struct ps5wl_dmem_blob_reply) == 24,
               "PS5 core direct blob metadata");
struct gpud_worker_watch {
    atomic_bool active;
    atomic_int fd;
    atomic_uint phase, cmd, ctx;
    atomic_uint_fast64_t phase_ms, reported_ms;
};
#endif
struct client {
    struct client *next;
    int fd;
    uint32_t ctx, resources, sync_count;       /* resources: live resources of this connection (own blobs + imports), bounded by LIMIT */
    uint64_t fence;
    char name[256];
    bool created, version, dmem_reply;
    pthread_mutex_t mutex;
    struct sync syncs[LIMIT];
    struct pending *pending;
    struct waiting *waiting;
    struct owned *owned;                       /* guarded by c->mutex */
#ifdef PS5WL_GPUD
    uint32_t virgl_ctx, virgl_capset, last_submit_status;
    uint32_t last_submit_words, last_submit_command, submit_status_errors;
    int last_submit_renderer_rc;
    struct util_hash_table *virgl_owned;
    struct virgl_ref *virgl_refs;
#endif
    unsigned pending_count, waiting_count;
#ifdef PS5WL_PS5
    struct gpud_worker_watch *watch;
#endif
};
static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t clients_cond = PTHREAD_COND_INITIALIZER;
static struct client *clients;
static int listener = -1;
static int listener_wake[2] = {-1, -1};
static pthread_t accept_thread;
static bool accepting;
static bool accept_done; /* protected by clients_lock; shutdown waits, never spins */
static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
#ifdef PS5WL_PS5
static struct gpud_worker_watch worker_watch[MAX_CLIENTS];
static pthread_mutex_t watchdog_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t watchdog_cond = PTHREAD_COND_INITIALIZER;
static pthread_t watchdog_thread;
static bool watchdog_started, watchdog_stop, watchdog_done;
#endif
#ifdef PS5WL_GPUD
/* One real vrend instance owns all virgl contexts; all GL/EGL calls are
 * serialized and each client detaches its context's references on close. */
static pthread_mutex_t virgl_lock = PTHREAD_MUTEX_INITIALIZER;
/* The vrend completion thread can invoke fence callbacks while another
 * vtest client creates/destroys a resource under virgl_lock.  Hold this
 * second lock for list mutation and each complete mirror reconciliation. */
static pthread_mutex_t virgl_mirror_lock = PTHREAD_MUTEX_INITIALIZER;
static struct util_hash_table *virgl_resources;
static uint32_t virgl_next_ctx = 1;
/* Contexts are short-lived for scanout readback. The core's ctx_destroyed
 * counter describes guest contexts, not these vtest/vrend GL contexts. */
static uint64_t virgl_contexts_created, virgl_contexts_destroyed;
static bool virgl_attempted, virgl_ready;
/* fill_caps mutates the current GL framebuffer binding in vrend 1.2. Build
 * both immutable replies before any guest context exists; never call it from
 * a client's GET_CAPSET (or preflight) while another context is drawing. */
static struct {
    uint32_t *reply;
    uint32_t words;
    uint32_t version;
} virgl_caps[2];
static atomic_int virgl_poll_fd = -1;
static atomic_uint virgl_pending_fences;
/* The renderer keeps a stable iov per 3D resource; the core mirrors touched
 * guest pages over 64 MiB chunks. Logical quotas bound native staging; PS5
 * direct backing is also limited by the measured remaining physical pool. */
#define VIRGL_BACKING_RESOURCE_MAX (1ull << 30)
#define VIRGL_BACKING_TOTAL_MAX (4ull << 30)
#define VIRGL_STAGING_MAX (64u * 1024u * 1024u)
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
#define VIRGL_SMALL_STAGING_MAX (160u * 1024u * 1024u)
#define VIRGL_LARGE_STAGING_MIN (8u * 1024u * 1024u)
static size_t virgl_small_staging_bytes;
static struct ps5wl_staging_pool virgl_staging_pool = {
    .mutex = PTHREAD_MUTEX_INITIALIZER, .log = ps5log,
};
#endif
#define VIRGL_MIRROR_BLOB_MAX (256u * 1024u * 1024u)
#define VIRGL_MIRROR_TOTAL_MAX (1024u * 1024u * 1024u)
/* Includes the GPU buffer, guest mapping and changed-byte shadow (three
 * copies), regardless of whether the guest mapping is SHM or direct memory.
 * Distinct flexible-map counters below exclude direct-pool pages. */
static size_t virgl_mirror_bytes, virgl_mirror_shm_bytes;
static size_t virgl_mirror_shadow_anon_bytes, virgl_mirror_pool_bytes;
#ifdef PS5WL_PS5
/* Peer EOF can leave the guest's direct-backed blob mapped. Keep its owner
 * until core BUSY proves no window slot overlaps the physical slice. */
static struct virgl_resource *virgl_pool_quarantine, *virgl_pool_quarantine_tail;
static size_t virgl_pool_quarantined;
#endif
static uint64_t virgl_mirror_scanned, virgl_mirror_to_gpu, virgl_mirror_to_guest;
static uint64_t virgl_mirror_report_ms;
static size_t virgl_backing_bytes;
/* vrend may join its sync worker during cleanup. Run it off the compositor's
 * thread; an expired shutdown retains all GPU state until native app exit. */
static pthread_mutex_t virgl_cleanup_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t virgl_cleanup_cond = PTHREAD_COND_INITIALIZER;
static pthread_t virgl_cleanup_thread;
static bool virgl_cleanup_started, virgl_cleanup_done;
/* PS5 hardware GL is a real Zink-over-RADV renderer. A capset is published
 * only after virgl_initialize verifies vrend and its completion poll fd.
 * Native host builds retain an opt-in for isolated test environments. */
static bool virgl_exposed(void)
{
#ifdef PS5WL_PS5
    return true;
#else
    return getenv("PS5WL_GPUD_TEST_VIRGL") != NULL;
#endif
}
#endif
int ps5wl_gpud_memory_try_snapshot(struct ps5wl_gpud_memory_usage *out)
{
    if (!out) return -EINVAL;
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    int rc = pthread_mutex_trylock(&virgl_lock);
    if (rc) return -rc;
    rc = pthread_mutex_trylock(&virgl_mirror_lock);
    if (rc) {
        pthread_mutex_unlock(&virgl_lock);
        return -rc;
    }
    struct ps5wl_gpud_memory_usage usage = {
        .backing_live = virgl_backing_bytes,
        .mirror_shm_live = virgl_mirror_shm_bytes,
        .mirror_shadow_anon_live = virgl_mirror_shadow_anon_bytes,
        .mirror_pool_live = virgl_mirror_pool_bytes,
        .virgl_pool_quarantined = virgl_pool_quarantined,
        .virgl_contexts_created = virgl_contexts_created,
        .virgl_contexts_destroyed = virgl_contexts_destroyed,
        .virgl_contexts_live = virgl_contexts_created - virgl_contexts_destroyed,
    };
    pthread_mutex_unlock(&virgl_mirror_lock);
#if PS5WL_GPUD_DIRECT_STAGING
    rc = pthread_mutex_trylock(&virgl_staging_pool.mutex);
    if (rc) {
        pthread_mutex_unlock(&virgl_lock);
        return -rc;
    }
    usage.anon_live = virgl_small_staging_bytes;
    usage.pool_bytes = virgl_staging_pool.length;
    usage.pool_live = usage.pool_bytes - virgl_staging_pool.free_bytes;
    pthread_mutex_unlock(&virgl_staging_pool.mutex);
#endif
    struct gpud_core_memory_snapshot venus;
    if (!gpud_core_memory_try_snapshot(&venus)) {
        pthread_mutex_unlock(&virgl_lock);
        return -EBUSY;
    }
    usage.venus_host_charged = venus.host_charged;
    usage.venus_owned_shm_mapped = venus.owned_shm_mapped;
    usage.venus_imported_shm_mapped = venus.imported_shm_mapped;
    pthread_mutex_unlock(&virgl_lock);
    *out = usage;
    return 0;
#else
    return -ENODEV;
#endif
}
static void sync_trace(const char *format, ...)
{
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
#ifdef PS5WL_PS5
    ps5log("vtest sync-trace %s", message);
#else
    fprintf(stderr, "vtest sync-trace %s\n", message);
#endif
}
static uint64_t now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
#if PS5WL_GPUD_SLOW_REQUEST
enum slow_stage {
    SLOW_RECV, SLOW_SOCKET_WAIT, SLOW_DISPATCH, SLOW_VIRGL_LOCK,
    SLOW_VREND_BIND, SLOW_VREND, SLOW_VREND_SUBMIT, SLOW_VREND_FENCE,
    SLOW_VREND_UNBIND, SLOW_CORE_SUBMIT, SLOW_CORE_FENCE, SLOW_STAGE_COUNT
};
static const char *const slow_stage_name[] = {
    "recv", "partial-request-socket-wait", "dispatch/unknown",
    "virgl-lock-queue-wait", "vrend-context-bind",
    "vrend/Zink-or-RADV-unknown", "vrend-submit/Zink-or-RADV-unknown",
    "vrend-fence/Zink-or-RADV-unknown", "vrend-context-unbind",
    "venus-core-submit/unknown", "venus-core-fence/unknown"
};
struct slow_request {
    uint64_t start_ns, stage_ns, cpu_ns;
    uint64_t spent[SLOW_STAGE_COUNT];
    enum slow_stage stage, deepest;
    bool active;
};
/* Worker-local, not a global counter: no additional lock or allocation. */
static _Thread_local struct slow_request *slow_current;
static uint64_t slow_clock(clockid_t clock)
{
    struct timespec ts;
    if (clock_gettime(clock, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
static void slow_stage_set(enum slow_stage stage)
{
    struct slow_request *s = slow_current;
    if (!s || !s->active) return;
    uint64_t now = slow_clock(CLOCK_MONOTONIC);
    s->spent[s->stage] += now - s->stage_ns;
    s->stage = stage;
    s->stage_ns = now;
    if (stage > s->deepest) s->deepest = stage;
}
static void slow_start(struct slow_request *s)
{
    memset(s, 0, sizeof(*s));
    s->start_ns = s->stage_ns = slow_clock(CLOCK_MONOTONIC);
    s->cpu_ns = slow_clock(CLOCK_THREAD_CPUTIME_ID);
    s->active = true;
}
static const char *slow_command_name(uint32_t cmd);
static bool slow_resource_id(uint32_t cmd, const uint32_t *p, uint32_t n,
                             uint32_t *resource);
static void slow_finish(struct slow_request *s, struct client *c, uint32_t cmd,
                        const uint32_t *p, uint32_t n)
{
    if (!s->active) return;
    uint64_t end = slow_clock(CLOCK_MONOTONIC);
    s->spent[s->stage] += end - s->stage_ns;
    s->active = false;
    uint64_t wall = end - s->start_ns;
    if (wall <= 1000000000ull) return;
    uint64_t cpu_end = slow_clock(CLOCK_THREAD_CPUTIME_ID);
    bool cpu_valid = s->cpu_ns && cpu_end >= s->cpu_ns;
    uint64_t cpu = cpu_valid ? cpu_end - s->cpu_ns : 0;
    enum slow_stage longest = SLOW_DISPATCH;
    for (unsigned i = 0; i < SLOW_STAGE_COUNT; i++)
        if (s->spent[i] > s->spent[longest]) longest = i;
    uint32_t resource = 0;
    char resource_name[32];
    if (slow_resource_id(cmd, p, n, &resource))
        snprintf(resource_name, sizeof(resource_name), "%u", resource);
    else
        strcpy(resource_name, "unknown");
    uint32_t ctx = c->ctx;
#ifdef PS5WL_GPUD
    if (c->virgl_ctx) ctx = c->virgl_ctx;
#endif
#ifdef PS5WL_PS5
#define SLOW_LOG(...) ps5log(__VA_ARGS__)
#else
#define SLOW_LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif
    SLOW_LOG("gpud vtest slow-request cmd=%u/%s ctx=%u resource=%s wall_ns=%llu cpu_ns=%llu cpu_clock=%s phase=%s phase_ns=%llu deepest=%s recv_ns=%llu socket_wait_ns=%llu queue_ns=%llu vrend_ns=%llu submit_ns=%llu fence_ns=%llu core_submit_ns=%llu core_fence_ns=%llu radv_submit_fence=unknown",
             cmd, slow_command_name(cmd), ctx, resource_name,
             (unsigned long long)wall, (unsigned long long)cpu,
             cpu_valid ? "ok" : "unavailable",
             slow_stage_name[longest], (unsigned long long)s->spent[longest],
             slow_stage_name[s->deepest],
             (unsigned long long)s->spent[SLOW_RECV],
             (unsigned long long)s->spent[SLOW_SOCKET_WAIT],
             (unsigned long long)s->spent[SLOW_VIRGL_LOCK],
             (unsigned long long)s->spent[SLOW_VREND],
             (unsigned long long)s->spent[SLOW_VREND_SUBMIT],
             (unsigned long long)s->spent[SLOW_VREND_FENCE],
             (unsigned long long)s->spent[SLOW_CORE_SUBMIT],
             (unsigned long long)s->spent[SLOW_CORE_FENCE]);
#undef SLOW_LOG
}
#endif
#ifdef PS5WL_GPUD
#define VCMD_RESOURCE_ATTACH_GLOBAL 0x101u
#define VCMD_RESOURCE_CREATE_GLOBAL 0x102u
#define VCMD_RESOURCE_TRANSFER_LAYOUT 0x103u
#define VCMD_RESOURCE_ATTACH_BACKING 0x104u
#define VCMD_RESOURCE_DETACH_BACKING 0x105u
#define VCMD_RESOURCE_STAGING_PUSH 0x106u
#define VCMD_RESOURCE_STAGING_PULL 0x107u
#define VCMD_RESOURCE_STAGING_RELEASE 0x108u
#define VCMD_GET_LAST_SUBMIT_STATUS 0x109u
#define VCMD_PARAM_SUBMIT_STATUS 0x10a2u
#endif
#if PS5WL_GPUD_SLOW_REQUEST
static const char *slow_command_name(uint32_t cmd)
{
    switch (cmd) {
    case VCMD_RESOURCE_UNREF: return "RESOURCE_UNREF";
    case VCMD_TRANSFER_GET: return "TRANSFER_GET";
    case VCMD_TRANSFER_PUT: return "TRANSFER_PUT";
    case VCMD_SUBMIT_CMD: return "SUBMIT_CMD";
    case VCMD_RESOURCE_BUSY_WAIT: return "RESOURCE_BUSY_WAIT";
    case VCMD_CREATE_RENDERER: return "CREATE_RENDERER";
    case VCMD_PING_PROTOCOL_VERSION: return "PING_PROTOCOL_VERSION";
    case VCMD_PROTOCOL_VERSION: return "PROTOCOL_VERSION";
    case VCMD_GET_PARAM: return "GET_PARAM";
    case VCMD_GET_CAPSET: return "GET_CAPSET";
    case VCMD_CONTEXT_INIT: return "CONTEXT_INIT";
    case VCMD_RESOURCE_CREATE_BLOB: return "RESOURCE_CREATE_BLOB";
    case VCMD_SYNC_CREATE: return "SYNC_CREATE";
    case VCMD_SYNC_UNREF: return "SYNC_UNREF";
    case VCMD_SYNC_READ: return "SYNC_READ";
    case VCMD_SYNC_WRITE: return "SYNC_WRITE";
    case VCMD_SYNC_WAIT: return "SYNC_WAIT";
    case VCMD_SUBMIT_CMD2: return "SUBMIT_CMD2";
    case GPUD_VCMD_RESOURCE_IMPORT: return "RESOURCE_IMPORT";
#ifdef PS5WL_GPUD
    case VCMD_RESOURCE_ATTACH_GLOBAL: return "RESOURCE_ATTACH_GLOBAL";
    case VCMD_RESOURCE_CREATE_GLOBAL: return "RESOURCE_CREATE_GLOBAL";
    case VCMD_RESOURCE_TRANSFER_LAYOUT: return "RESOURCE_TRANSFER_LAYOUT";
    case VCMD_RESOURCE_ATTACH_BACKING: return "RESOURCE_ATTACH_BACKING";
    case VCMD_RESOURCE_DETACH_BACKING: return "RESOURCE_DETACH_BACKING";
    case VCMD_RESOURCE_STAGING_PUSH: return "RESOURCE_STAGING_PUSH";
    case VCMD_RESOURCE_STAGING_PULL: return "RESOURCE_STAGING_PULL";
    case VCMD_RESOURCE_STAGING_RELEASE: return "RESOURCE_STAGING_RELEASE";
    case VCMD_GET_LAST_SUBMIT_STATUS: return "GET_LAST_SUBMIT_STATUS";
#endif
    default: return "unknown";
    }
}
static bool slow_resource_id(uint32_t cmd, const uint32_t *p, uint32_t n,
                             uint32_t *resource)
{
    if (!n || !p) return false;
    switch (cmd) {
    case VCMD_RESOURCE_CREATE_BLOB:
        /* Host3D request supplies its ID; Venus allocates one in the reply. */
        if (n != 7) return false;
        *resource = p[6];
        return true;
    case VCMD_RESOURCE_UNREF:
    case VCMD_TRANSFER_GET:
    case VCMD_TRANSFER_PUT:
    case GPUD_VCMD_RESOURCE_IMPORT:
#ifdef PS5WL_GPUD
    case VCMD_RESOURCE_ATTACH_GLOBAL:
    case VCMD_RESOURCE_CREATE_GLOBAL:
    case VCMD_RESOURCE_TRANSFER_LAYOUT:
    case VCMD_RESOURCE_ATTACH_BACKING:
    case VCMD_RESOURCE_DETACH_BACKING:
    case VCMD_RESOURCE_STAGING_PUSH:
    case VCMD_RESOURCE_STAGING_PULL:
    case VCMD_RESOURCE_STAGING_RELEASE:
#endif
        *resource = p[0];
        return true;
    default: return false;
    }
}
#endif
#ifdef PS5WL_PS5
enum { GPUD_WORKER_POLL = 1, GPUD_WORKER_RECV, GPUD_WORKER_COMMAND,
       GPUD_WORKER_TEARDOWN };
static void gpud_worker_phase(struct client *c, unsigned phase, uint32_t cmd)
{
    struct gpud_worker_watch *watch = c->watch;
    atomic_store(&watch->cmd, cmd);
#ifdef PS5WL_GPUD
    atomic_store(&watch->ctx, c->virgl_ctx ? c->virgl_ctx : c->ctx);
#else
    atomic_store(&watch->ctx, c->ctx);
#endif
    atomic_store(&watch->phase_ms, now_ms());
    atomic_store(&watch->phase, phase);
}
/* Fixed slots live for the server's lifetime. The watcher never locks a
 * client registry, a client mutex or vrend: a renderer stall stays visible. */
static void gpud_watch_workers(void)
{
    uint64_t now = now_ms();
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        struct gpud_worker_watch *watch = &worker_watch[i];
        if (!atomic_load(&watch->active)) continue;
        unsigned phase = atomic_load(&watch->phase);
        if (phase < GPUD_WORKER_RECV || phase > GPUD_WORKER_TEARDOWN) continue;
        uint64_t started = atomic_load(&watch->phase_ms);
        uint64_t reported = atomic_load(&watch->reported_ms);
        if (!started || now < started || now - started < 2000 ||
            (reported && now - reported < 1000))
            continue;
        atomic_store(&watch->reported_ms, now);
        ps5log("gpud vtest worker stalled fd=%d ctx=%u cmd=%u phase=%u phase_started_ms=%llu age_ms=%llu",
               atomic_load(&watch->fd), atomic_load(&watch->ctx),
               atomic_load(&watch->cmd), phase,
               (unsigned long long)started, (unsigned long long)(now - started));
    }
}
static void *gpud_watchdog_main(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&watchdog_lock);
    while (!watchdog_stop) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec++;
        pthread_cond_timedwait(&watchdog_cond, &watchdog_lock, &until);
        if (watchdog_stop) break;
        pthread_mutex_unlock(&watchdog_lock);
        gpud_watch_workers();
        pthread_mutex_lock(&watchdog_lock);
    }
    watchdog_done = true;
    pthread_cond_broadcast(&watchdog_cond);
    pthread_mutex_unlock(&watchdog_lock);
    return NULL;
}
#endif
#ifdef PS5WL_GPUD
static uint64_t virgl_now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
#endif
static bool output(int fd, const void *buf, size_t size)
{
    while (size) {
        ssize_t n = send(fd, buf, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        buf = (const char *)buf + n; size -= n;
    }
    return true;
}
static bool reply(struct client *c, uint32_t cmd, const void *data, uint32_t words)
{
    uint32_t h[] = {words, cmd};
    return output(c->fd, h, sizeof(h)) && (!words || output(c->fd, data, words * 4));
}
static bool send_fd(struct client *c, int fd)
{
    char byte = 0, control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    memset(control, 0, sizeof(control));
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(fd));
    ssize_t n;
    do { n = sendmsg(c->fd, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == 1;
}
static uint64_t u64(const uint32_t *p) { return p[0] | ((uint64_t)p[1] << 32); }
/* The descriptor message of S1's RESOURCE_IMPORT: ONE data byte in its own message carrying ONE SCM_RIGHTS descriptor.  Returns the descriptor or -1; every other descriptor that
 * arrives with it is closed.  Waits at most 3 s (the client sends it right behind the command). */
static int recv_fd(struct client *c)
{
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_SOCKET_WAIT);
#endif
    struct pollfd pfd = {c->fd, POLLIN, 0};
    int ready;
    do { ready = poll(&pfd, 1, 3000); } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
        return -1;
    }
    char byte, control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    ssize_t n;
    do { n = recvmsg(c->fd, &msg, 0); } while (n < 0 && errno == EINTR);
    int fd = -1;
    if (n == 1 && !(msg.msg_flags & MSG_CTRUNC))
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
            size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t i = 0; i < count; i++) {
                int got; memcpy(&got, CMSG_DATA(cm) + i * sizeof(int), sizeof(got));
                if (fd < 0) { fd = got; fcntl(fd, F_SETFD, FD_CLOEXEC); } else close(got);
            }
        }
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_DISPATCH);
#endif
    return fd;
}
static bool valid_sync(struct client *c, uint32_t id) { return id && id < c->sync_count && c->syncs[id].live; }
static void check_waits(struct client *c)
{
    struct waiting **p = &c->waiting;
    uint64_t now = now_ms();
    while (*p) {
        struct waiting *w = *p;
        bool done = !w->any;
        for (unsigned i = 0; i < w->count; i++) {
            bool ready = c->syncs[w->points[i].id].value >= w->points[i].value;
            if (w->any) done |= ready; else done &= ready;
        }
        if (!done && now < w->deadline) { p = &w->next; continue; }
        sync_trace("wait-ready ctx=%u points=%u complete=%u timeout=%u",
                   c->ctx, w->count, done, !done);
        for (unsigned i = 0; i < w->count; i++)
            sync_trace("wait-point ctx=%u sync=%u requested=%llu value=%llu",
                       c->ctx, w->points[i].id,
                       (unsigned long long)w->points[i].value,
                       (unsigned long long)c->syncs[w->points[i].id].value);
        /* Keep our read end until after writing, so a dead client cannot raise
         * SIGPIPE in the compositor. Exactly one byte is ever written. */
        { char byte = 1; ssize_t n; do { n = write(w->writefd, &byte, 1); } while (n < 0 && errno == EINTR); }
        close(w->writefd); close(w->readfd);
        *p = w->next; free(w); c->waiting_count--;
    }
}
/* An idle guest connection has no timer to service unless the explicit
 * diagnostic trace is enabled: sleep until its socket receives a command or
 * closes. Fence completions call check_waits directly; finite sync waits
 * alone arm a poll timeout at their actual deadline. */
static int wait_timeout(struct client *c)
{
    int timeout = -1;
    uint64_t now = now_ms();
    pthread_mutex_lock(&c->mutex);
    for (const struct waiting *w = c->waiting; w; w = w->next) {
        if (w->deadline == UINT64_MAX) continue;
        uint64_t remaining = w->deadline > now ? w->deadline - now : 0;
        if (remaining > INT_MAX) remaining = INT_MAX;
        if (timeout < 0 || remaining < (uint64_t)timeout) timeout = (int)remaining;
    }
    pthread_mutex_unlock(&c->mutex);
#if PS5WL_GPUD_VTEST_TRACE
    if (timeout < 0 || timeout > 5000) timeout = 5000;
#endif
    return timeout;
}
static void retire(void *opaque, uint32_t ring, uint64_t fence)
{
    sync_trace("retire ctx=%u ring=%u fence=%llu", ((struct client *)opaque)->ctx,
               ring, (unsigned long long)fence);
    struct client *c = opaque;
    pthread_mutex_lock(&c->mutex);
    struct pending **p = &c->pending;
    while (*p && (*p)->fence != fence) p = &(*p)->next;
    if (*p) {
        struct pending *b = *p;
        for (unsigned i = 0; i < b->count; i++) {
            struct sync *s = &c->syncs[b->points[i].id];
            if (s->value < b->points[i].value) s->value = b->points[i].value;
        }
        *p = b->next; free(b); c->pending_count--;
        check_waits(c);
    }
    pthread_mutex_unlock(&c->mutex);
}
#ifdef PS5WL_GPUD
static uint32_t virgl_id_hash(const void *key)
{
    return (uint32_t)(uintptr_t)key * 2654435761u;
}
static bool virgl_id_equal(const void *a, const void *b) { return a == b; }
static void virgl_weak_destroy(void *value) { (void)value; }
static void *virgl_key(uint32_t id) { return (void *)(uintptr_t)id; }

static void virgl_write_fence(void *cookie, uint32_t fence)
{
    (void)cookie;
    sync_trace("virgl implicit-fence time_ns=%llu id=%u",
               (unsigned long long)virgl_now_ns(), fence);
}
/* A persistent GL mapping is coherent for host GPU work, but the core needs
 * an actual FreeBSD SHM descriptor to map it into guest RAM.  The shadow
 * remembers only the last value reconciled in each byte.  A CPU write in S
 * cannot be clobbered by a disjoint GPU write in P, even when a later submit
 * precedes an earlier fence callback.  Conflicting writes to the SAME byte
 * without guest synchronization are undefined by GL's coherent-map rules. */
static void virgl_mirror_merge(struct virgl_resource *res, bool to_gpu)
{
    const size_t size = res->blob_size;
    uint8_t *src = to_gpu ? res->blob_shm : res->blob_gpu;
    uint8_t *dst = to_gpu ? res->blob_gpu : res->blob_shm;
    uint8_t *shadow = res->blob_shadow;
    uint64_t copied = 0;
    size_t i = 0;
    for (; i + sizeof(uint64_t) <= size; i += sizeof(uint64_t)) {
        uint64_t old_word, new_word;
        memcpy(&old_word, shadow + i, sizeof(old_word));
        memcpy(&new_word, src + i, sizeof(new_word));
        if (old_word == new_word) continue;
        for (size_t j = i; j < i + sizeof(uint64_t); j++) {
            if (src[j] == shadow[j]) continue;
            if (to_gpu || dst[j] == shadow[j]) {
                dst[j] = src[j];
                copied++;
            }
            shadow[j] = src[j];
        }
    }
    for (; i < size; i++) {
        if (src[i] == shadow[i]) continue;
        if (to_gpu || dst[i] == shadow[i]) {
            dst[i] = src[i];
            copied++;
        }
        shadow[i] = src[i];
    }
    virgl_mirror_scanned += size;
    if (to_gpu) virgl_mirror_to_gpu += copied;
    else virgl_mirror_to_guest += copied;
}

static void virgl_mirror_report(void)
{
    const uint64_t now = now_ms();
    if (now - virgl_mirror_report_ms < 15000) return;
    sync_trace("virgl blob mirror 15s scanned=%llu to_gpu=%llu to_guest=%llu live_quota=%zu",
               (unsigned long long)virgl_mirror_scanned,
               (unsigned long long)virgl_mirror_to_gpu,
               (unsigned long long)virgl_mirror_to_guest, virgl_mirror_bytes);
    virgl_mirror_scanned = virgl_mirror_to_gpu = virgl_mirror_to_guest = 0;
    virgl_mirror_report_ms = now;
}

/* Called with virgl_lock already held, immediately before a guest command
 * stream can consume a coherently mapped GL buffer.  Scan only resources
 * attached to this guest context; no per-frame memcpy of unchanged bytes. */
static void virgl_mirror_submit(struct client *c)
{
    pthread_mutex_lock(&virgl_mirror_lock);
    for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
        if (ref->resource->blob_size)
            virgl_mirror_merge(ref->resource, true);
    virgl_mirror_report();
    pthread_mutex_unlock(&virgl_mirror_lock);
}

static void virgl_write_context_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t fence)
{
    (void)cookie;
    uint64_t retired_ns = virgl_now_ns();
    pthread_mutex_lock(&clients_lock);
    for (struct client *c = clients; c; c = c->next) {
        if (c->virgl_ctx != ctx) continue;
#if PS5WL_GPUD_HOST3D
        pthread_mutex_lock(&virgl_mirror_lock);
        for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
            if (ref->resource->blob_size)
                virgl_mirror_merge(ref->resource, false);
        virgl_mirror_report();
        pthread_mutex_unlock(&virgl_mirror_lock);
#endif
        pthread_mutex_lock(&c->mutex);
        struct pending **at = &c->pending;
        while (*at) {
            struct pending *p = *at;
            if (p->ring != ring || p->fence > fence) { at = &p->next; continue; }
            for (unsigned i = 0; i < p->count; i++) {
                struct sync *s = &c->syncs[p->points[i].id];
                if (s->value < p->points[i].value) s->value = p->points[i].value;
            }
            sync_trace("virgl fence-retire time_ns=%llu ctx=%u ring=%u fence=%llu submitted_ms=%llu",
                       (unsigned long long)retired_ns, ctx, ring,
                       (unsigned long long)p->fence, (unsigned long long)p->submitted_ms);
            *at = p->next; free(p); c->pending_count--;
            atomic_fetch_sub(&virgl_pending_fences, 1);
        }
        check_waits(c);
        pthread_mutex_unlock(&c->mutex);
        break;
    }
    pthread_mutex_unlock(&clients_lock);
}
static struct virgl_renderer_callbacks virgl_callbacks = {
    .version = VIRGL_RENDERER_CALLBACKS_VERSION,
    .write_fence = virgl_write_fence,
    .write_context_fence = virgl_write_context_fence,
};

/* vrend tracks its current GL context process-wide, whereas EGL binds it to
 * a thread. Rebind ctx0 on every client entry and release before another
 * socket's worker can enter; the sync worker owns its separate shared ctx. */
static void virgl_begin(void)
{
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_VIRGL_LOCK);
#endif
    pthread_mutex_lock(&virgl_lock);
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_VREND_BIND);
#endif
    virgl_renderer_force_ctx_0();
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_VREND);
#endif
}
static void virgl_end(void)
{
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_VREND_UNBIND);
#endif
    vrend_winsys_make_context_current(NULL);
    pthread_mutex_unlock(&virgl_lock);
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_DISPATCH);
#endif
}
/* Caller holds virgl_lock, immediately after renderer_init and before any
 * guest context. A failed cache build keeps virgl fail-closed. */
static bool virgl_cache_capsets(void)
{
    for (uint32_t id = 1; id <= 2; id++) {
        uint32_t version = 0, bytes = 0;
        virgl_renderer_get_cap_set(id, &version, &bytes);
        if (!version || bytes < sizeof(uint32_t) || bytes % sizeof(uint32_t) || bytes > 65536) {
            sync_trace("virgl capset cache id=%u invalid version=%u bytes=%u", id, version, bytes);
            return false;
        }
        uint32_t *reply = calloc(1, bytes + sizeof(uint32_t));
        if (!reply) return false;
        reply[0] = 1;
        virgl_renderer_fill_caps(id, 0, reply + 1);
        if (reply[1] != version) {
            sync_trace("virgl capset cache id=%u version=%u reported_version=%u", id, version, reply[1]);
            free(reply);
            return false;
        }
#if !PS5WL_GPUD_HOST3D
        if (id == 2) {
            union virgl_caps *caps = (void *)(reply + 1);
            caps->v2.capability_bits &= ~VIRGL_CAP_ARB_BUFFER_STORAGE;
        }
#endif
        virgl_caps[id - 1].reply = reply;
        virgl_caps[id - 1].words = 1 + bytes / sizeof(uint32_t);
        virgl_caps[id - 1].version = version;
        sync_trace("virgl capset cache id=%u version=%u bytes=%u ready", id, version, bytes);
        if (id == 2) {
            const union virgl_caps *caps = (const void *)(reply + 1);
            sync_trace("virgl GL caps renderer=%.64s glsl=%u host_check=%u buffer_storage=%u clip_halfz=%u texture_barrier=%u",
                       caps->v2.renderer, caps->v1.glsl_level, caps->v2.host_feature_check_version,
                       !!(caps->v2.capability_bits & VIRGL_CAP_ARB_BUFFER_STORAGE),
                       !!(caps->v2.capability_bits & VIRGL_CAP_CLIP_HALFZ),
                       !!(caps->v2.capability_bits & VIRGL_CAP_TEXTURE_BARRIER));
        }
    }
    return true;
}

static bool virgl_initialize(void)
{
    unsigned char stack_mark;
    sync_trace("virgl init enter thread=%p stack=%p",
               (void *)(uintptr_t)pthread_self(), (void *)&stack_mark);
    pthread_mutex_lock(&virgl_lock);
    if (!virgl_attempted) {
        virgl_attempted = true;
        virgl_resources = util_hash_table_create(virgl_id_hash, virgl_id_equal, virgl_weak_destroy);
        if (virgl_resources) {
#ifdef PS5WL_PS5
            void *gl_probe = dlsym(RTLD_DEFAULT, "dri_query_renderer_string");
            ps5log("native GL execute pre-renderer begin entry=%p thread=%p",
                   gl_probe, (void *)(uintptr_t)pthread_self());
            if (gl_probe) {
                int (*query_renderer_string)(void *, int, const char **) = gl_probe;
                int gl_result = query_renderer_string(NULL, -1, NULL);
                ps5log("native GL execute pre-renderer end rc=%d expected=-1", gl_result);
            } else {
                const char *gl_error = dlerror();
                ps5log("native GL execute pre-renderer unavailable: %s",
                       gl_error ? gl_error : "(no loader error)");
            }
#endif
            sync_trace("virgl renderer_init begin thread=%p stack=%p",
                       (void *)(uintptr_t)pthread_self(), (void *)&stack_mark);
            int rc = virgl_renderer_init(&virgl_resources,
                                         VIRGL_RENDERER_USE_EGL | VIRGL_RENDERER_USE_SURFACELESS |
                                         VIRGL_RENDERER_THREAD_SYNC,
                                         &virgl_callbacks);
            if (!rc) {
                atomic_store(&virgl_poll_fd, virgl_renderer_get_poll_fd());
                virgl_ready = atomic_load(&virgl_poll_fd) >= 0 && virgl_cache_capsets();
                if (!virgl_ready) virgl_renderer_cleanup(&virgl_resources);
                else vrend_winsys_make_context_current(NULL);
            }
            if (!virgl_ready) {
                util_hash_table_destroy(virgl_resources);
                for (unsigned i = 0; i < 2; i++) {
                    free(virgl_caps[i].reply);
                    virgl_caps[i].reply = NULL;
                    virgl_caps[i].words = virgl_caps[i].version = 0;
                }
                virgl_resources = NULL;
            }
            sync_trace("virgl init rc=%d poll_fd=%d ready=%u", rc, atomic_load(&virgl_poll_fd), virgl_ready);
        }
    }
    bool ready = virgl_ready;
    pthread_mutex_unlock(&virgl_lock);
    return ready;
}

static void virgl_detach_backing(struct virgl_resource *resource)
{
    if (!resource->backing_attached) return;
    virgl_renderer_resource_detach_iov(resource->id, NULL, NULL);
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
    if (resource->direct.address)
        ps5wl_staging_free(&virgl_staging_pool, resource->id, &resource->direct);
    else {
        munmap(resource->staging.iov_base, resource->staging.iov_len);
        virgl_small_staging_bytes -= resource->staging.iov_len;
    }
#else
    munmap(resource->staging.iov_base, resource->staging.iov_len);
#endif
    virgl_backing_bytes -= resource->staging.iov_len;
    resource->staging = (struct iovec){0};
    resource->backing_attached = false;
}

/* Core UNREF normally unmaps guest slots first. An abrupt peer EOF can leave
 * a guest mapping behind, so return true to quarantine an exposed direct
 * slice until BUSY or HALT proves its physical pages are unreferenced. */
static bool virgl_release_blob(struct virgl_resource *resource, bool core_unmapped)
{
    if (resource->blob_gpu) {
        int rc = virgl_renderer_resource_unmap(resource->id);
        if (rc) sync_trace("virgl blob unmap id=%u rc=%d", resource->id, rc);
    }
#ifdef PS5WL_PS5
    const size_t direct_span = resource->blob_direct.span;
    const bool quarantine = direct_span && resource->blob_exposed && !core_unmapped;
    if (direct_span && !quarantine) ps5wl_venus_free(&resource->blob_direct);
    if (!direct_span)
#else
    const bool quarantine = false;
#endif
    {
        if (resource->blob_shm) munmap(resource->blob_shm, resource->blob_size);
        free(resource->blob_shadow);
    }
    if (resource->blob_counted) {
        pthread_mutex_lock(&virgl_mirror_lock);
        virgl_mirror_bytes -= resource->blob_size * 3;
#ifdef PS5WL_PS5
        if (direct_span) {
            if (!quarantine) virgl_mirror_pool_bytes -= direct_span;
        } else
#endif
        {
            virgl_mirror_shm_bytes -= resource->blob_size;
            virgl_mirror_shadow_anon_bytes -= resource->blob_size;
        }
        pthread_mutex_unlock(&virgl_mirror_lock);
    }
    return quarantine;
}

static struct virgl_resource *virgl_owned(struct client *c, uint32_t id)
{
    return c->virgl_owned ? util_hash_table_get(c->virgl_owned, virgl_key(id)) : NULL;
}
static void virgl_drop_ref(struct client *c, struct virgl_ref *ref, bool core_unmapped)
{
    struct virgl_resource *resource = ref->resource;
    pthread_mutex_lock(&virgl_mirror_lock);
    struct virgl_ref **at = &c->virgl_refs;
    while (*at != ref) at = &(*at)->next;
    *at = ref->next;
    bool last = !--resource->references;
    pthread_mutex_unlock(&virgl_mirror_lock);
    util_hash_table_remove(c->virgl_owned, virgl_key(resource->id));
    virgl_renderer_ctx_detach_resource(c->virgl_ctx, resource->id);
    if (last) {
        util_hash_table_remove(virgl_resources, virgl_key(resource->id));
        virgl_detach_backing(resource);
        const bool quarantine = virgl_release_blob(resource, core_unmapped);
        virgl_renderer_resource_unref(resource->id);
#ifdef PS5WL_PS5
        if (quarantine) {
            pthread_mutex_lock(&virgl_mirror_lock);
            resource->pool_quarantine_next = NULL;
            if (virgl_pool_quarantine_tail)
                virgl_pool_quarantine_tail->pool_quarantine_next = resource;
            else virgl_pool_quarantine = resource;
            virgl_pool_quarantine_tail = resource;
            virgl_pool_quarantined++;
            pthread_mutex_unlock(&virgl_mirror_lock);
        } else
#endif
            free(resource);
    }
    c->resources--;
    free(ref);
}
#ifdef PS5WL_PS5
/* Run only on the diagnostics worker: BUSY may cross into the core; never
 * hold the gpud GL/client lock (or a compositor main-loop lock) across it. */
static pthread_mutex_t virgl_pool_reaper_lock = PTHREAD_MUTEX_INITIALIZER;

int ps5wl_gpud_virgl_pool_reap(
    int (*busy)(uint64_t handle, uint64_t offset, size_t bytes, unsigned *slots),
    unsigned max_queries)
{
    if (!busy) return -EINVAL;
    if (max_queries > 4) max_queries = 4;
    int freed = 0;
    pthread_mutex_lock(&virgl_pool_reaper_lock);
    for (unsigned i = 0; i < max_queries; ++i) {
        pthread_mutex_lock(&virgl_mirror_lock);
        struct virgl_resource *resource = virgl_pool_quarantine;
        if (resource) {
            virgl_pool_quarantine = resource->pool_quarantine_next;
            if (!virgl_pool_quarantine) virgl_pool_quarantine_tail = NULL;
            resource->pool_quarantine_next = NULL;
        }
        pthread_mutex_unlock(&virgl_mirror_lock);
        if (!resource) break;
        unsigned slots = 1;
        int rc = busy(resource->blob_direct.pool_handle, resource->blob_direct.offset,
                      resource->blob_direct.span, &slots);
        if (!rc && !slots) {
            size_t span = resource->blob_direct.span;
            ps5wl_venus_free(&resource->blob_direct);
            pthread_mutex_lock(&virgl_mirror_lock);
            virgl_mirror_pool_bytes -= span;
            virgl_pool_quarantined--;
            pthread_mutex_unlock(&virgl_mirror_lock);
            free(resource);
            ++freed;
        } else {
            pthread_mutex_lock(&virgl_mirror_lock);
            if (virgl_pool_quarantine_tail)
                virgl_pool_quarantine_tail->pool_quarantine_next = resource;
            else virgl_pool_quarantine = resource;
            virgl_pool_quarantine_tail = resource;
            pthread_mutex_unlock(&virgl_mirror_lock);
            if (rc) sync_trace("virgl direct quarantine BUSY handle=%llu offset=%llu span=%zu rc=%d",
                               (unsigned long long)resource->blob_direct.pool_handle,
                               (unsigned long long)resource->blob_direct.offset,
                               resource->blob_direct.span, rc);
        }
    }
    pthread_mutex_unlock(&virgl_pool_reaper_lock);
    return freed;
}

void ps5wl_gpud_virgl_pool_release_after_halt(void)
{
    pthread_mutex_lock(&virgl_pool_reaper_lock);
    pthread_mutex_lock(&virgl_mirror_lock);
    struct virgl_resource *resource = virgl_pool_quarantine;
    virgl_pool_quarantine = virgl_pool_quarantine_tail = NULL;
    virgl_pool_quarantined = 0;
    pthread_mutex_unlock(&virgl_mirror_lock);
    while (resource) {
        struct virgl_resource *next = resource->pool_quarantine_next;
        size_t span = resource->blob_direct.span;
        ps5wl_venus_free(&resource->blob_direct);
        pthread_mutex_lock(&virgl_mirror_lock);
        virgl_mirror_pool_bytes -= span;
        pthread_mutex_unlock(&virgl_mirror_lock);
        free(resource);
        resource = next;
    }
    pthread_mutex_unlock(&virgl_pool_reaper_lock);
}
#endif
static int virgl_attach_ref(struct client *c, struct virgl_resource *resource)
{
    struct virgl_ref *ref = malloc(sizeof(*ref));
    if (!ref) return ENOMEM;
    ref->resource = resource;
    if (util_hash_table_set(c->virgl_owned, virgl_key(resource->id), resource) != PIPE_OK) {
        free(ref); return ENOMEM;
    }
    pthread_mutex_lock(&virgl_mirror_lock);
    ref->next = c->virgl_refs;
    c->virgl_refs = ref;
    resource->references++;
    c->resources++;
    pthread_mutex_unlock(&virgl_mirror_lock);
    virgl_renderer_ctx_attach_resource(c->virgl_ctx, resource->id);
    return 0;
}
/* Import a Venus SHM blob into vrend's global resource table under its
 * existing high-bit resource ID. The renderer owns the descriptor on
 * success; per-context references keep it alive after its Venus owner dies. */
static uint32_t virgl_import_venus_shm(struct client *c, uint32_t id,
                                      uint64_t size, const struct stat *st, int *fd)
{
    if (!c->virgl_ctx || id < 0x80000000u || !size || size > SIZE_MAX ||
        c->resources >= LIMIT)
        return EINVAL;
    virgl_begin();
    uint32_t status = 0;
    struct virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(id));
    if (virgl_owned(c, id)) {
        status = EEXIST;
    } else if (res) {
        status = !res->venus_import || res->venus_dev != st->st_dev ||
                 res->venus_ino != st->st_ino || res->venus_size != size ?
                 EINVAL : virgl_attach_ref(c, res);
    } else {
        res = calloc(1, sizeof(*res));
        if (!res) {
            status = ENOMEM;
        } else {
            const struct virgl_renderer_resource_import_blob_args args = {
                .res_handle = id, .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
                .fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_SHM,
                .fd = *fd, .size = size,
            };
            int rc = virgl_renderer_resource_import_blob(&args);
            /* The renderer consumes the fd on success or its allocation
             * failure; its preflight -EINVAL leaves the fd with the caller. */
            if (!rc || rc == -ENOMEM) *fd = -1;
            if (rc) {
                status = rc < 0 ? -rc : rc;
                free(res);
            } else {
                res->id = id;
                res->venus_import = true;
                res->venus_dev = st->st_dev;
                res->venus_ino = st->st_ino;
                res->venus_size = size;
                if (util_hash_table_set(virgl_resources, virgl_key(id), res) != PIPE_OK) {
                    status = ENOMEM;
                } else {
                    status = virgl_attach_ref(c, res);
                    if (status)
                        util_hash_table_remove(virgl_resources, virgl_key(id));
                }
                if (status) {
                    virgl_renderer_resource_unref(id);
                    free(res);
                }
            }
        }
    }
    sync_trace("virgl venus-shm import name=%s ctx=%u id=%u size=%llu status=%u",
               c->name, c->virgl_ctx, id, (unsigned long long)size, status);
    virgl_end();
    return status;
}
#if PS5WL_GPUD_HOST3D
/* Core's virgl-only seventh word is the virtio resource ID used verbatim in
 * the guest's virgl stream.  blob_id instead names vrend's pending GL buffer;
 * it is usually zero and is NOT a virgl resource handle. */
static uint32_t virgl_create_blob(struct client *c, const uint32_t *p, int *out_fd,
                                  uint64_t *out_pool_handle, uint64_t *out_pool_offset)
{
    *out_pool_handle = *out_pool_offset = 0;
    const uint64_t size = u64(p + 2);
    const uint32_t id = p[6], flags = p[1];
    if (!c->virgl_ctx || !id || id >= 0x80000000u || !size ||
        u64(p + 4) > UINT32_MAX || p[0] != VIRGL_RENDERER_BLOB_MEM_HOST3D ||
        !(flags & VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE) ||
        (flags & ~(VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE |
                   VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE |
                   VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE)))
        return EINVAL;
    if (size > VIRGL_MIRROR_BLOB_MAX || c->resources >= LIMIT) {
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu flags=%u reason=%s max_blob=%u live_resources=%u max_resources=%u mirror_limit=%u",
                   c->virgl_ctx, id, (unsigned long long)size, flags,
                   size > VIRGL_MIRROR_BLOB_MAX ? "per-blob-cap" : "resource-count",
                   VIRGL_MIRROR_BLOB_MAX, c->resources, LIMIT,
                   VIRGL_MIRROR_TOTAL_MAX);
        return ENOMEM;
    }
    virgl_begin();
    int rc = 0, fd = -1;
    struct virgl_resource *res = NULL;
    if (util_hash_table_get(virgl_resources, virgl_key(id))) {
        rc = EEXIST;
        goto out;
    }
    if (virgl_mirror_bytes > VIRGL_MIRROR_TOTAL_MAX - size * 3) {
        rc = ENOMEM;
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu flags=%u reason=mirror-quota mirror_live=%zu mirror_need=%llu mirror_limit=%u",
                   c->virgl_ctx, id, (unsigned long long)size, flags,
                   virgl_mirror_bytes, (unsigned long long)(size * 3),
                   VIRGL_MIRROR_TOTAL_MAX);
        goto out;
    }
    res = calloc(1, sizeof(*res));
    if (!res) {
        rc = ENOMEM;
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=resource-alloc errno=%d",
                   c->virgl_ctx, id, (unsigned long long)size, errno);
        goto out;
    }
    res->id = id;
    const struct virgl_renderer_resource_create_blob_args args = {
        .res_handle = id, .ctx_id = c->virgl_ctx,
        .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
        .blob_flags = flags, .blob_id = u64(p + 4), .size = size,
    };
    rc = virgl_renderer_resource_create_blob(&args);
    if (rc) {
        rc = rc == -ENOMEM ? ENOMEM : EINVAL;
        sync_trace("virgl blob create id=%u size=%llu flags=%u vrend_error=%d",
                   id, (unsigned long long)size, flags, rc);
        goto cleanup;
    }
    uint64_t mapped = 0;
    void *gpu = NULL;
    rc = virgl_renderer_resource_map(id, &gpu, &mapped);
    if (rc || !gpu || mapped < size) {
        sync_trace("virgl blob map id=%u size=%llu mapped=%llu rc=%d",
                   id, (unsigned long long)size, (unsigned long long)mapped, rc);
        rc = EINVAL;
        goto unref;
    }
    res->blob_gpu = gpu;
    res->blob_size = size;
    /* vrend allocates glBufferStorage(NULL): its mapped bytes are undefined.
     * Guest memory and the shadow must start zeroed, otherwise a zero guest
     * byte can look clean while the GL buffer contains undefined data.
     * Pool slices hold BOTH the guest-facing bytes and their private shadow:
     * no SHM map or anonymous shadow consumes the PS5 flexible budget. */
    memset(gpu, 0, size);
#ifdef PS5WL_PS5
    if (c->dmem_reply && !(flags & (VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE |
                                    VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE))) {
        const size_t guest_span = (size + PS5WL_VENUS_GRANULE - 1) &
                                  ~(size_t)(PS5WL_VENUS_GRANULE - 1);
        const int pool_rc = ps5wl_venus_alloc(guest_span + size, PS5WL_VENUS_GRANULE,
                                              &res->blob_direct);
        if (!pool_rc) {
            res->blob_shm = res->blob_direct.address;
            res->blob_shadow = (uint8_t *)res->blob_direct.address + guest_span;
            memset(res->blob_shm, 0, size);
            memset(res->blob_shadow, 0, size);
        } else if (pool_rc == -ENOMEM || pool_rc == -ENODEV) {
            sync_trace("gpud virgl blob pool refusal ctx=%u id=%u size=%llu flags=%u status=%d fallback=shm",
                       c->virgl_ctx, id, (unsigned long long)size, flags, -pool_rc);
        } else {
            rc = -pool_rc;
            sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=direct-pool-error status=%d",
                       c->virgl_ctx, id, (unsigned long long)size, rc);
            goto unref;
        }
    }
    if (!res->blob_direct.address)
#endif
    {
        fd = os_create_anonymous_file(size, "virgl-host3d");
        if (fd < 0) {
            rc = ENOMEM;
            sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=shm-create errno=%d",
                       c->virgl_ctx, id, (unsigned long long)size, errno);
            goto unref;
        }
        void *shm = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (shm == MAP_FAILED) {
            rc = ENOMEM;
            sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=shm-map errno=%d",
                       c->virgl_ctx, id, (unsigned long long)size, errno);
            goto unref;
        }
        res->blob_shm = shm;
        res->blob_shadow = calloc(1, size);
        if (!res->blob_shadow) {
            rc = ENOMEM;
            sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=shadow-alloc errno=%d",
                       c->virgl_ctx, id, (unsigned long long)size, errno);
            goto unref;
        }
    }
    res->blob_counted = true;
    pthread_mutex_lock(&virgl_mirror_lock);
    virgl_mirror_bytes += size * 3;
#ifdef PS5WL_PS5
    if (res->blob_direct.span) virgl_mirror_pool_bytes += res->blob_direct.span;
    else
#endif
    {
        virgl_mirror_shm_bytes += size;
        virgl_mirror_shadow_anon_bytes += size;
    }
    pthread_mutex_unlock(&virgl_mirror_lock);
    if (util_hash_table_set(virgl_resources, virgl_key(id), res) != PIPE_OK) {
        rc = ENOMEM;
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=resource-table",
                   c->virgl_ctx, id, (unsigned long long)size);
        goto unref;
    }
    rc = virgl_attach_ref(c, res);
    if (rc) {
        util_hash_table_remove(virgl_resources, virgl_key(id));
        goto unref;
    }
#ifdef PS5WL_PS5
    res->blob_exposed = res->blob_direct.span != 0;
#endif
    *out_fd = fd;
#ifdef PS5WL_PS5
    if (res->blob_direct.span) {
        *out_pool_handle = res->blob_direct.pool_handle;
        *out_pool_offset = res->blob_direct.offset;
    }
#endif
#if PS5WL_GPUD_VTEST_TRACE
    sync_trace("virgl blob create id=%u ctx=%u size=%llu flags=%u mapped=%llu quota=%zu route=%s pool_span=%zu",
               id, c->virgl_ctx, (unsigned long long)size, flags,
               (unsigned long long)mapped, virgl_mirror_bytes,
#ifdef PS5WL_PS5
               res->blob_direct.span ? "direct" : "shm", res->blob_direct.span
#else
               "shm", (size_t)0
#endif
              );
#endif
    goto out;
unref:
    (void)virgl_release_blob(res, false); /* failed before any core reply */
    virgl_renderer_resource_unref(id);
cleanup:
    free(res);
out:
    if (rc && fd >= 0) close(fd);
    virgl_end();
    return rc;
}
#endif

#endif

#ifdef PS5WL_GPUD
/* Inputs: id,level,x,y,z,width,height,depth,stride,layer_stride. */
static void virgl_layout_locked(struct client *c, const uint32_t *p, uint32_t *out)
{
    out[0] = EINVAL;
    struct virgl_resource *res = virgl_owned(c, p[0]);
    if (!res || p[1] > res->last_level || !p[5] || !p[6] || !p[7] ||
        res->format >= PIPE_FORMAT_COUNT) return;
    enum pipe_format format = (enum pipe_format)res->format;
    const struct util_format_description *desc = util_format_description(format);
    if (!desc->block.width || !desc->block.height || !desc->block.bits) return;
    uint64_t width = u_minify(res->width, p[1]);
    uint64_t height = u_minify(res->height, p[1]);
    uint64_t depth = res->target == PIPE_TEXTURE_3D ? u_minify(res->depth, p[1]) :
                     res->array_size > 1 ? res->array_size : res->depth;
    if ((uint64_t)p[2] + p[5] > width || (uint64_t)p[3] + p[6] > height ||
        (uint64_t)p[4] + p[7] > depth || p[2] % desc->block.width ||
        p[3] % desc->block.height) return;
    uint64_t row_bytes = util_format_get_stride(format, p[5]);
    uint64_t rows = util_format_get_nblocksy(format, p[6]);
    uint64_t stride = p[8] ? p[8] : util_format_get_stride(format, width);
    uint64_t layer = p[9] ? p[9] : util_format_get_2d_size(format, stride, height);
    if (!row_bytes || !rows || stride < row_bytes || layer < stride * rows) return;
    uint64_t needed = (uint64_t)(p[7] - 1) * layer;
    if (__builtin_add_overflow(needed, (rows - 1) * stride, &needed) ||
        __builtin_add_overflow(needed, row_bytes, &needed) ||
        needed > UINT32_MAX || row_bytes > UINT32_MAX || rows > UINT32_MAX ||
        stride > UINT32_MAX || layer > UINT32_MAX) { out[0] = EOVERFLOW; return; }
    out[0] = 0;
    out[1] = (uint32_t)needed;
    out[2] = (uint32_t)row_bytes;
    out[3] = (uint32_t)rows;
    out[4] = (uint32_t)stride;
    out[5] = (uint32_t)layer;
}

static uint32_t virgl_create_global(struct client *c, const uint32_t *p)
{
    if (!c->virgl_ctx || !p[0] || p[0] >= 0x80000000u ||
        c->resources >= LIMIT || !p[4] || !p[5] || !p[6] || !p[7] ||
        (p[1] == 0 && p[4] > VIRGL_BACKING_RESOURCE_MAX))
        return EINVAL;
    virgl_begin();
    if (util_hash_table_get(virgl_resources, virgl_key(p[0]))) {
        virgl_end(); return EEXIST;
    }
    struct virgl_resource *res = calloc(1, sizeof(*res));
    if (!res) { virgl_end(); return ENOMEM; }
    struct virgl_renderer_resource_create_args args = {
        .handle = p[0], .target = p[1], .format = p[2], .bind = p[3],
        .width = p[4], .height = p[5], .depth = p[6], .array_size = p[7],
        .last_level = p[8], .nr_samples = p[9], .flags = p[10],
    };
    int rc = virgl_renderer_resource_create(&args, NULL, 0);
    if (!rc) {
        res->id = p[0]; res->target = p[1]; res->format = p[2];
        res->width = p[4]; res->height = p[5]; res->depth = p[6];
        res->array_size = p[7]; res->last_level = p[8];
        if (util_hash_table_set(virgl_resources, virgl_key(res->id), res) != PIPE_OK) {
            rc = ENOMEM;
        } else {
            rc = virgl_attach_ref(c, res);
            if (rc) util_hash_table_remove(virgl_resources, virgl_key(res->id));
        }
        if (rc) virgl_renderer_resource_unref(res->id);
    }
    if (rc) free(res);
    virgl_end();
    return rc < 0 ? (uint32_t)-rc : (uint32_t)rc;
}

static uint32_t virgl_attach_global(struct client *c, uint32_t id)
{
    if (!c->virgl_ctx || !id || c->resources >= LIMIT)
        return EINVAL;
    virgl_begin();
    struct virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(id));
    uint32_t rc = id >= 0x80000000u && (!res || !res->venus_import) ? EINVAL :
                  virgl_owned(c, id) ? EEXIST : res ? virgl_attach_ref(c, res) : ENOENT;
    virgl_end();
    return rc;
}

#ifdef PS5WL_PS5
/* The SDK's available-flexible query did not change after touched SHM_ANON
 * allocations. Inspect only our own VM map on refusal; DEFAULT/SWAP map
 * spans include anonymous and SHM, while direct PHYS mappings are excluded.
 * This is a mapped-byte observation, not a claim about SDK quota remaining. */
static struct {
    uint64_t sampled_ms, bytes;
    int status;
    bool sampled;
} virgl_flexible_map;

static void virgl_sample_flexible_map(void)
{
    uint64_t now = now_ms();
    if (virgl_flexible_map.sampled && now - virgl_flexible_map.sampled_ms < 1000)
        return;
    virgl_flexible_map.sampled = true;
    virgl_flexible_map.sampled_ms = now;
    virgl_flexible_map.status = ENOENT;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, getpid()};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0)) {
        virgl_flexible_map.status = errno;
        return;
    }
    if (!size || size > SIZE_MAX / 2) return;
    size += size / 2; /* account for map growth between the two sysctl calls */
    char *entries = malloc(size);
    if (!entries) {
        virgl_flexible_map.status = ENOMEM;
        return;
    }
    if (sysctl(mib, 4, entries, &size, NULL, 0)) {
        virgl_flexible_map.status = errno;
        free(entries);
        return;
    }
    uint64_t total = 0;
    size_t offset = 0;
    while (offset < size) {
        if (size - offset < offsetof(struct kinfo_vmentry, kve_path)) break;
        const struct kinfo_vmentry *entry = (const void *)(entries + offset);
        if (entry->kve_structsize < (int)offsetof(struct kinfo_vmentry, kve_path) ||
            (size_t)entry->kve_structsize > size - offset ||
            entry->kve_end < entry->kve_start) break;
        if (entry->kve_type == KVME_TYPE_DEFAULT || entry->kve_type == KVME_TYPE_SWAP) {
            uint64_t span = entry->kve_end - entry->kve_start;
            if (UINT64_MAX - total < span) break;
            total += span;
        }
        offset += entry->kve_structsize;
    }
    if (offset == size) {
        virgl_flexible_map.bytes = total;
        virgl_flexible_map.status = 0;
    } else {
        virgl_flexible_map.status = EPROTO;
    }
    free(entries);
}
#endif

static uint32_t virgl_attach_backing(struct client *c, uint32_t id, uint64_t size)
{
    if (!c->virgl_ctx) return EINVAL;
    virgl_begin();
    struct virgl_resource *res = virgl_owned(c, id);
    const char *stage = "ok";
    int os_errno = 0;
    int rc = 0;
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
    struct ps5wl_staging_backing_result backing = {
        .anonymous_status = -1, .direct_status = -1};
    size_t direct_span = 0;
#endif
    if (!size || size > VIRGL_BACKING_RESOURCE_MAX) {
        rc = EINVAL;
        stage = "size";
    } else if (!res) {
        rc = ENOENT;
        stage = "resource";
    } else if (res->venus_import || res->blob_size) {
        rc = EINVAL;
        stage = "not-private";
    } else if (res->backing_attached) {
        rc = EEXIST;
        stage = "duplicate";
    } else if (virgl_backing_bytes > VIRGL_BACKING_TOTAL_MAX - size) {
        rc = ENOMEM;
        stage = "quota";
    } else {
        void *memory = NULL;
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
        rc = ps5wl_staging_backing_take(&virgl_staging_pool, id, (size_t)size,
                                         size >= VIRGL_LARGE_STAGING_MIN,
                                         virgl_small_staging_bytes,
                                         VIRGL_SMALL_STAGING_MAX, &res->direct,
                                         &backing);
        memory = backing.address;
        direct_span = res->direct.span;
        if (rc) stage = "backing-exhausted";
#else
        memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (memory == MAP_FAILED) {
            rc = ENOMEM;
            os_errno = errno;
            stage = "mmap";
        }
#endif
        if (!rc) {
            res->staging = (struct iovec){.iov_base = memory, .iov_len = size};
            rc = virgl_renderer_resource_attach_iov(id, &res->staging, 1);
            if (rc) {
                stage = "renderer";
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
                if (res->direct.address)
                    ps5wl_staging_free(&virgl_staging_pool, id, &res->direct);
                else
                    munmap(memory, size);
#else
                munmap(memory, size);
#endif
                res->staging = (struct iovec){0};
            } else {
                res->backing_attached = true;
                virgl_backing_bytes += size;
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
                if (backing.anonymous) virgl_small_staging_bytes += size;
                ps5log("gpud virgl backing attached ctx=%u id=%u requested=%llu route=%s anon_status=%d direct_status=%d direct_span=%zu anon_live=%zu",
                       c->virgl_ctx, id, (unsigned long long)size,
                       backing.anonymous ? "anonymous" : "direct",
                       backing.anonymous_status, backing.direct_status,
                       direct_span, virgl_small_staging_bytes);
#endif
            }
        }
    }
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
    if (rc || backing.direct_status == -1)
        ps5wl_staging_report(&virgl_staging_pool, id, (size_t)size,
                             rc ? 0 : direct_span, rc < 0 ? -rc : rc, "backing");
#endif
    if (rc) {
#ifdef PS5WL_PS5
        virgl_sample_flexible_map();
        struct rlimit vm = {0};
        int vm_rc = -1;
#ifdef RLIMIT_AS
        vm_rc = getrlimit(RLIMIT_AS, &vm);
#elif defined(RLIMIT_VMEM)
        vm_rc = getrlimit(RLIMIT_VMEM, &vm);
#endif
        struct rusage usage = {0};
        int usage_rc = getrusage(RUSAGE_SELF, &usage);
        struct gpud_core_memory_snapshot venus = gpud_core_memory_snapshot();
        size_t mirror_shm;
        pthread_mutex_lock(&virgl_mirror_lock);
        mirror_shm = virgl_mirror_bytes / 3;
        pthread_mutex_unlock(&virgl_mirror_lock);
        char flexible_bytes[32];
        if (virgl_flexible_map.status)
            snprintf(flexible_bytes, sizeof(flexible_bytes), "unavailable");
        else
            snprintf(flexible_bytes, sizeof(flexible_bytes), "%llu",
                     (unsigned long long)virgl_flexible_map.bytes);
        ps5log("gpud virgl backing reject name=%s ctx=%u id=%u requested=%llu live=%llu limit=%llu stage=%s status=%d os_errno=%d route=%s anon_status=%d direct_status=%d pool_span=%zu small_live=%zu mirror_shm_live=%zu venus_host_charged=%llu venus_owned_shm_mapped=%llu venus_imported_shm_mapped=%llu venus_host_charge_peak=%llu venus_owned_shm_peak=%llu venus_imported_shm_peak=%llu flexible_map_status=%d flexible_map_bytes=%s flexible_map_age_ms=%llu vm_rc=%d as_cur=%llu as_max=%llu rss_rc=%d rss_peak_kb=%lld",
               c->name, c->virgl_ctx, id, (unsigned long long)size,
               (unsigned long long)virgl_backing_bytes,
               (unsigned long long)VIRGL_BACKING_TOTAL_MAX, stage, rc, os_errno,
#if PS5WL_GPUD_DIRECT_STAGING
               backing.address ? (backing.anonymous ? "anonymous" : "direct") : "none",
               backing.anonymous_status, backing.direct_status, direct_span,
               virgl_small_staging_bytes,
#else
               "anonymous", os_errno ? os_errno : -1, -1, (size_t)0, (size_t)0,
#endif
               mirror_shm, (unsigned long long)venus.host_charged,
               (unsigned long long)venus.owned_shm_mapped,
               (unsigned long long)venus.imported_shm_mapped,
               (unsigned long long)venus.host_peak,
               (unsigned long long)venus.owned_shm_peak,
               (unsigned long long)venus.imported_shm_peak,
               virgl_flexible_map.status, flexible_bytes,
               (unsigned long long)(now_ms() - virgl_flexible_map.sampled_ms),
               vm_rc, (unsigned long long)vm.rlim_cur,
               (unsigned long long)vm.rlim_max, usage_rc,
               (long long)usage.ru_maxrss);
#else
        sync_trace("virgl backing reject ctx=%u id=%u requested=%llu live=%llu limit=%llu stage=%s status=%d os_errno=%d",
                   c->virgl_ctx, id, (unsigned long long)size,
                   (unsigned long long)virgl_backing_bytes,
                   (unsigned long long)VIRGL_BACKING_TOTAL_MAX, stage, rc, os_errno);
#endif
    }
    virgl_end();
    return rc < 0 ? -rc : rc;
}

static uint32_t virgl_detach_owned_backing(struct client *c, uint32_t id)
{
    if (!c->virgl_ctx) return EINVAL;
    virgl_begin();
    struct virgl_resource *res = virgl_owned(c, id);
    uint32_t rc = !res ? ENOENT : !res->backing_attached ? EINVAL : 0;
    if (!rc) virgl_detach_backing(res);
    virgl_end();
    return rc;
}

/* The core/guest stream driver must PUSH before TO_HOST and PULL after the
 * FROM_HOST fence. Never expose an attached iov as if it mapped guest RAM. */
static uint32_t virgl_staging_push(struct client *c, const uint32_t *p)
{
    if (!c->virgl_ctx) return EINVAL;
    const uint64_t offset = u64(p + 1);
    const uint32_t bytes = p[3];
    virgl_begin();
    struct virgl_resource *res = virgl_owned(c, p[0]);
    uint32_t rc = !res || !res->backing_attached ? ENOENT :
                  offset > res->staging.iov_len ||
                  bytes > res->staging.iov_len - offset ? EINVAL : 0;
    if (!rc && bytes) memcpy((char *)res->staging.iov_base + offset, p + 4, bytes);
    virgl_end();
    return rc;
}
/* The core requests this only after the renderer has consumed a TO_HOST
 * transfer and its fence completed. Native and small PS5 anonymous backing
 * may discard whole pages; direct backing stays pinned until DETACH/UNREF.
 * Caller holds virgl_lock. */
static uint32_t virgl_staging_release_locked(struct client *c, uint32_t id,
                                             uint64_t offset, uint64_t bytes)
{
    if (!c->virgl_ctx) return EINVAL;
    struct virgl_resource *res = virgl_owned(c, id);
    if (!res || !res->backing_attached || res->venus_import || res->blob_size)
        return ENOENT;
    if (!bytes || bytes > VIRGL_BACKING_RESOURCE_MAX ||
        offset > res->staging.iov_len || bytes > res->staging.iov_len - offset)
        return EINVAL;
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
    if (res->direct.address) return 0;
#endif
    static size_t page_size;
    if (!page_size) {
        long size = sysconf(_SC_PAGESIZE);
        if (size <= 0 || ((size_t)size & ((size_t)size - 1)))
            return EINVAL;
        page_size = (size_t)size;
    }
    uintptr_t base = (uintptr_t)res->staging.iov_base;
    if (offset > UINTPTR_MAX - base || bytes > UINTPTR_MAX - base - offset ||
        base + offset > UINTPTR_MAX - (page_size - 1))
        return EINVAL;
    uintptr_t first = base + (uintptr_t)offset;
    uintptr_t last = first + (uintptr_t)bytes;
    uintptr_t whole_first = (first + page_size - 1) & ~(page_size - 1);
    uintptr_t whole_last = last & ~(page_size - 1);
    if (whole_last <= whole_first) return 0;
    return madvise((void *)whole_first, whole_last - whole_first, MADV_FREE) ?
           (uint32_t)errno : 0;
}

static uint32_t virgl_staging_release(struct client *c, const uint32_t *p)
{
    virgl_begin();
    uint32_t rc = virgl_staging_release_locked(c, p[0], u64(p + 1), p[3]);
    if (rc)
        sync_trace("virgl staging release refused ctx=%u id=%u offset=%llu bytes=%u status=%u",
                   c->virgl_ctx, p[0], (unsigned long long)u64(p + 1), p[3], rc);
    virgl_end();
    return rc;
}

static bool virgl_staging_pull(struct client *c, uint32_t cmd, const uint32_t *p)
{
    if (!c->virgl_ctx) return false;
    const uint64_t offset = u64(p + 1);
    const uint32_t bytes = p[3];
    uint8_t *copy = NULL;
    size_t scratch = bytes;
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
    struct ps5wl_staging_allocation snapshot = {0};
    bool anon_snapshot = false;
    /* Large PULL cannot reserve another 64 MiB beside a large backing.
     * Bound the scratch to one leaf; retain the same single-reply wire length. */
    if (scratch > PS5WL_STAGING_LEAF) scratch = PS5WL_STAGING_LEAF;
#endif
    virgl_begin();
    struct virgl_resource *res = virgl_owned(c, p[0]);
    uint32_t rc = !res || !res->backing_attached ? ENOENT :
                  bytes > VIRGL_STAGING_MAX || offset > res->staging.iov_len ||
                  bytes > res->staging.iov_len - offset ? EINVAL : 0;
    if (!rc && bytes) {
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
        rc = ps5wl_staging_snapshot_take(&virgl_staging_pool, p[0], scratch,
                                          &virgl_small_staging_bytes,
                                          VIRGL_SMALL_STAGING_MAX,
                                          &snapshot, &anon_snapshot);
        copy = snapshot.address;
#else
        copy = malloc(scratch); /* Slow guest must not hold the renderer lock. */
        if (!copy) rc = ENOMEM;
#endif
        if (!rc) memcpy(copy, (char *)res->staging.iov_base + offset, scratch);
    }
    virgl_end();
    uint32_t h[3] = {1 + (!rc ? (bytes + 3u) / 4u : 0), cmd, rc};
    bool ok = output(c->fd, h, sizeof(h));
    for (size_t sent = 0; ok && !rc && sent < bytes;) {
        size_t chunk = bytes - sent < scratch ? bytes - sent : scratch;
        if (sent) {
            /* This worker owns this client's reference for the whole PULL;
             * other clients cannot destroy the last reference underneath it. */
            virgl_begin();
            memcpy(copy, (char *)res->staging.iov_base + offset + sent, chunk);
            virgl_end();
        }
        ok = output(c->fd, copy, chunk);
        sent += chunk;
    }
#if defined(PS5WL_PS5) && PS5WL_GPUD_DIRECT_STAGING
    if (snapshot.address && !anon_snapshot) {
        ps5wl_staging_free(&virgl_staging_pool, p[0], &snapshot);
    } else {
        free(copy);
        if (anon_snapshot) {
            virgl_begin();
            virgl_small_staging_bytes -= scratch;
            virgl_end();
        }
    }
#else
    free(copy);
#endif
    if (ok && !rc && bytes) {
        /* PULL's bytes are no longer needed only AFTER every byte was sent. */
        virgl_begin();
        uint32_t discard = virgl_staging_release_locked(c, p[0], offset, bytes);
        if (discard)
            sync_trace("virgl staging PULL release refused ctx=%u id=%u offset=%llu bytes=%u status=%u",
                       c->virgl_ctx, p[0], (unsigned long long)offset, bytes, discard);
        virgl_end();
    }
    return ok;
}

static bool virgl_transfer(struct client *c, uint32_t cmd, uint32_t *p, uint32_t n)
{
    if (!c->virgl_ctx || n < 11 || (cmd == VCMD_TRANSFER_GET && n != 11)) return false;
    uint32_t bytes = p[10];
    if (!bytes || bytes > MAX_WORDS * 4 ||
        (cmd == VCMD_TRANSFER_PUT && n != 11 + (bytes + 3u) / 4u)) return false;
    void *buffer = cmd == VCMD_TRANSFER_PUT ? (void *)(p + 11) : malloc(bytes);
    if (!buffer) return false;
    struct iovec iov = {.iov_base = buffer, .iov_len = bytes};
    uint32_t layout[] = {p[0], p[1], p[4], p[5], p[6], p[7], p[8], p[9], p[2], p[3]};
    uint32_t size[6] = {0};
    struct virgl_box box = {
        .x = p[4], .y = p[5], .z = p[6], .w = p[7], .h = p[8], .d = p[9],
    };
    virgl_begin();
    virgl_layout_locked(c, layout, size);
    bool ok = !size[0] && bytes == size[1];
    if (ok) {
        int rc = cmd == VCMD_TRANSFER_GET ?
            virgl_renderer_transfer_read_iov(p[0], c->virgl_ctx, p[1], p[2], p[3], &box, 0, &iov, 1) :
            virgl_renderer_transfer_write_iov(p[0], c->virgl_ctx, p[1], p[2], p[3], &box, 0, &iov, 1);
        ok = rc == 0;
    }
    virgl_end();
    if (ok && cmd == VCMD_TRANSFER_GET) ok = output(c->fd, buffer, bytes);
    if (cmd == VCMD_TRANSFER_GET) free(buffer);
    return ok;
}
#endif
int ps5wl_gpud_require_virgl(void)
{
#ifdef PS5WL_GPUD
    if (!virgl_exposed() || !virgl_initialize())
        return -ENODEV;
    for (uint32_t id = 1; id <= 2; id++)
        sync_trace("virgl preflight capset id=%u version=%u bytes=%u reported_version=%u cached=1",
                   id, virgl_caps[id - 1].version,
                   (virgl_caps[id - 1].words - 1) * (uint32_t)sizeof(uint32_t),
                   virgl_caps[id - 1].reply[1]);
    return 0;
#else
    return -ENODEV;
#endif
}
/* Called on the compositor thread after virgl preflight and before donation. */
int ps5wl_gpud_prepare_virgl_staging_pool(void)
{
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD) && PS5WL_GPUD_DIRECT_STAGING
    if (!virgl_ready) return -ENODEV;
    return ps5wl_staging_prepare(&virgl_staging_pool);
#else
    return 0; /* Native and the separate no-direct-memory A/B remain unchanged. */
#endif
}

int gpud_vtest_release_staging_pool(void)
{
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD) && PS5WL_GPUD_DIRECT_STAGING
    return ps5wl_staging_release(&virgl_staging_pool);
#else
    return 0;
#endif
}
#ifdef PS5WL_GPUD
static bool virgl_submit(struct client *c, uint32_t *p, uint32_t n)
{
    if (!c->virgl_ctx || !n || p[0] > (n - 1) / 8) return false;
    /* A SUBMIT2 starts a new status. Decoder failures are reported to this
     * connection's next 0x109 query, not as socket errors. */
    c->last_submit_status = 0;
    c->last_submit_words = c->last_submit_command = 0;
    c->last_submit_renderer_rc = 0;
    for (uint32_t i = 0; i < p[0]; i++) {
        uint32_t *b = &p[1 + i * 8];
        if (b[0] != VCMD_SUBMIT_CMD2_FLAG_RING_IDX || b[5] || b[6] || b[7] ||
            b[1] > n || b[2] > n - b[1] || b[3] > n || b[4] > (n - b[3]) / 3 ||
            b[4] > LIMIT) return false;
        pthread_mutex_lock(&c->mutex);
        bool can_submit = c->pending_count < LIMIT && c->fence != UINT64_MAX;
        for (uint32_t j = 0; j < b[4] && can_submit; j++)
            can_submit = valid_sync(c, p[b[3] + j * 3]);
        pthread_mutex_unlock(&c->mutex);
        if (!can_submit) return false;
        virgl_begin();
#if PS5WL_GPUD_HOST3D
        virgl_mirror_submit(c);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        if (b[2]) slow_stage_set(SLOW_VREND_SUBMIT);
#endif
        int renderer_rc = b[2] ? virgl_renderer_submit_cmd(&p[b[1]], c->virgl_ctx, b[2]) : 0;
#if PS5WL_GPUD_SLOW_REQUEST
        if (b[2]) slow_stage_set(SLOW_VREND);
#endif
        c->last_submit_words = b[2];
        c->last_submit_command = b[2] ? p[b[1]] : 0;
        c->last_submit_renderer_rc = renderer_rc;
        if (renderer_rc) {
            virgl_end();
            c->last_submit_status = renderer_rc < 0 ?
                                    (uint32_t)-(int64_t)renderer_rc : (uint32_t)renderer_rc;
            sync_trace("virgl submit2 rejected ctx=%u words=%u renderer_rc=%d status=%u",
                       c->virgl_ctx, b[2], renderer_rc, c->last_submit_status);
            return true;
        }
        bool ok = true;
        if (b[4]) {
            struct pending *pending = calloc(1, sizeof(*pending) + b[4] * sizeof(struct point));
            if (!pending) ok = false;
            else {
                pending->count = b[4];
                pending->ring = 0;
                pending->fence = ++c->fence;
                pending->submitted_ms = now_ms();
                for (uint32_t j = 0; j < b[4]; j++) {
                    uint32_t *s = &p[b[3] + j * 3];
                    pending->points[j] = (struct point){s[0], u64(s + 1)};
                }
                pthread_mutex_lock(&c->mutex);
                pending->next = c->pending;
                c->pending = pending;
                c->pending_count++;
                atomic_fetch_add(&virgl_pending_fences, 1);
                pthread_mutex_unlock(&c->mutex);
#if PS5WL_GPUD_SLOW_REQUEST
                slow_stage_set(SLOW_VREND_FENCE);
#endif
                ok = !virgl_renderer_context_create_fence(c->virgl_ctx, 0, 0, pending->fence);
#if PS5WL_GPUD_SLOW_REQUEST
                slow_stage_set(SLOW_VREND);
#endif
                if (!ok) {
                    pthread_mutex_lock(&c->mutex);
                    c->pending = pending->next;
                    c->pending_count--;
                    atomic_fetch_sub(&virgl_pending_fences, 1);
                    pthread_mutex_unlock(&c->mutex);
                    free(pending);
                }
            }
        }
        virgl_end();
        if (!ok) return false;
    }
    return true;
}
#endif
static bool submit(struct client *c, uint32_t *p, uint32_t n)
{
#ifdef PS5WL_GPUD
    if (c->virgl_ctx) return virgl_submit(c, p, n);
#endif
    if (!c->ctx || !n || p[0] > (n - 1) / 8) return false;
    for (uint32_t i = 0; i < p[0]; i++) {
        uint32_t *b = &p[1 + i * 8];
        if (b[0] != VCMD_SUBMIT_CMD2_FLAG_RING_IDX || b[5] >= 64 || b[6] || b[7] ||
            b[1] > n || b[2] > n - b[1] || b[3] > n || b[4] > (n - b[3]) / 3 || b[4] > LIMIT) return false;
        if (b[2]) {
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_CORE_SUBMIT);
#endif
            bool submitted = gpud_core_submit(c->ctx, &p[b[1]], b[2] * 4);
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_DISPATCH);
#endif
            if (!submitted) return false;
        }
        if (!b[4]) continue;
        struct pending *pending = calloc(1, sizeof(*pending) + b[4] * sizeof(struct point));
        if (!pending) return false;
        pthread_mutex_lock(&c->mutex);
        bool ok = c->pending_count < LIMIT && c->fence != UINT64_MAX;
        pending->count = b[4]; pending->fence = ++c->fence;
        for (unsigned j = 0; j < b[4]; j++) {
            uint32_t *s = &p[b[3] + j * 3];
            if (!valid_sync(c, s[0])) { ok = false; break; }
            pending->points[j] = (struct point){ s[0], u64(&s[1]) };
        }
        if (ok) { pending->next = c->pending; c->pending = pending; c->pending_count++; }
        pthread_mutex_unlock(&c->mutex);
        if (!ok) { free(pending); return false; }
        sync_trace("submit ctx=%u ring=%u fence=%llu points=%u", c->ctx, b[5],
                   (unsigned long long)pending->fence, b[4]);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_CORE_FENCE);
#endif
        bool fenced = gpud_core_fence(c->ctx, 0, b[5], pending->fence);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
        if (!fenced) return false;
    }
    return true;
}
static void owned_add(struct client *c, uint32_t id, int fd)
{
    struct stat st;
    struct owned *o = fstat(fd, &st) ? NULL : calloc(1, sizeof(*o));
    if (!o) return;                            /* without an entry the resource is simply not waited for */
    o->id = id; o->dev = st.st_dev; o->ino = st.st_ino;
    pthread_mutex_lock(&c->mutex);
    o->next = c->owned; c->owned = o;
    pthread_mutex_unlock(&c->mutex);
}
static void owned_remove(struct client *c, uint32_t id)
{
    pthread_mutex_lock(&c->mutex);
    struct owned **p = &c->owned;
    while (*p && (*p)->id != id) p = &(*p)->next;
    if (*p) { struct owned *o = *p; *p = o->next; free(o); }
    pthread_mutex_unlock(&c->mutex);
}
static bool command(struct client *c, uint32_t cmd, uint32_t *p, uint32_t n)
{
    uint32_t r[2] = {0};
    if (cmd == VCMD_CREATE_RENDERER) {
        if (c->created || !n || n > sizeof(c->name) || ((char *)p)[n-1]) return false;
        memcpy(c->name, p, n); c->created = true;
#ifdef PS5WL_PS5
        ps5log("gpud vtest CREATE_RENDERER client=%s", c->name);
#endif
        return true;
    }
    if (!c->created) return false;
    switch (cmd) {
    case VCMD_PING_PROTOCOL_VERSION: return !n && reply(c, cmd, NULL, 0);
    case VCMD_RESOURCE_BUSY_WAIT:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) {
            if (n != 2 || p[0] || p[1] > 1) return false;
            virgl_begin();
            virgl_renderer_poll();
            virgl_end();
            pthread_mutex_lock(&c->mutex);
            r[0] = c->pending_count != 0;
            pthread_mutex_unlock(&c->mutex);
            return reply(c, cmd, r, 1);
        }
#endif
        return n == 2 && !p[0] && !p[1] && reply(c, cmd, r, 1);
    case VCMD_PROTOCOL_VERSION:
        if (n != 1 || p[0] != 4) return false;
        c->version = true;
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        ps5log("gpud vtest PROTOCOL_VERSION client=%s", c->name);
#endif
        return reply(c, cmd, p, 1);
    case VCMD_GET_PARAM:
        if (n != 1 || !c->version) return false;
        r[0] = p[0] == VCMD_PARAM_MAX_TIMELINE_COUNT || p[0] == GPUD_VCMD_PARAM_RESOURCE_IMPORT;
#ifdef PS5WL_GPUD
        r[0] |= p[0] == VCMD_PARAM_SUBMIT_STATUS;
#endif
#ifdef PS5WL_PS5
        if (p[0] == GPUD_VCMD_PARAM_DMEM_BLOB) {
            c->dmem_reply = ps5wl_venus_ready() != 0;
            r[0] = c->dmem_reply;
        }
#endif
        r[1] = p[0] == VCMD_PARAM_MAX_TIMELINE_COUNT ? 64 : r[0];
        return reply(c, cmd, r, 2);
    case VCMD_GET_CAPSET: {
        if (n != 2) return false;
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        if (p[0] == 1 || p[0] == 2)
            ps5log("gpud vtest GET_CAPSET virgl request id=%u version=%u thread=%p stack=%p",
                   p[0], p[1], (void *)(uintptr_t)pthread_self(), (void *)&p);
#endif
#ifdef PS5WL_GPUD
        if (virgl_exposed() && (p[0] == 1 || p[0] == 2) && p[1] == 0 && virgl_initialize()) {
            const unsigned index = p[0] - 1;
            return reply(c, cmd, virgl_caps[index].reply, virgl_caps[index].words);
        }
#endif
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        uint64_t begin = now_ms();
        ps5log("gpud vtest GET_CAPSET begin client=%s id=%u version=%u",
               c->name, p[0], p[1]);
#endif
        size_t bytes = gpud_core_capset(NULL);
        uint32_t *caps = calloc(1, bytes + 4);
        if (!caps) return false;
        caps[0] = p[0] == 4 && p[1] == 0;
        if (caps[0]) gpud_core_capset(caps + 1);
        bool ok = reply(c, cmd, caps, caps[0] ? 1 + bytes / 4 : 1);
        free(caps);
#ifdef PS5WL_PS5
        if (!ok)
            ps5log("gpud vtest GET_CAPSET reply failed client=%s id=%u version=%u",
                   c->name, p[0], p[1]);
#if PS5WL_GPUD_VTEST_TRACE
        ps5log("gpud vtest GET_CAPSET end client=%s bytes=%zu ok=%u elapsed_ms=%llu",
               c->name, bytes, ok, (unsigned long long)(now_ms() - begin));
#endif
#endif
        return ok;
    }
    case VCMD_CONTEXT_INIT:
        if (n != 1 || c->ctx || !c->version) return false;
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) return false;
        if (virgl_exposed() && (p[0] == 1 || p[0] == 2)) {
            if (!virgl_initialize()) {
#ifdef PS5WL_PS5
                ps5log("gpud vtest CONTEXT_INIT failed fd=%d name=%s capset=%u stage=renderer-init",
                       c->fd, c->name, p[0]);
#endif
                return false;
            }
            c->virgl_owned = util_hash_table_create(virgl_id_hash, virgl_id_equal, virgl_weak_destroy);
            if (!c->virgl_owned) {
#ifdef PS5WL_PS5
                ps5log("gpud vtest CONTEXT_INIT failed fd=%d name=%s capset=%u stage=resources errno=%d",
                       c->fd, c->name, p[0], ENOMEM);
#endif
                return false;
            }
            virgl_begin();
            uint32_t id = virgl_next_ctx++;
            int rc = id && id < 0x80000000u ?
                virgl_renderer_context_create_with_flags(id, p[0], strlen(c->name), c->name) : EINVAL;
            if (rc) {
                virgl_end();
                util_hash_table_destroy(c->virgl_owned);
                c->virgl_owned = NULL;
#ifdef PS5WL_PS5
                ps5log("gpud vtest CONTEXT_INIT failed fd=%d name=%s capset=%u ctx=%u stage=vrend-create rc=%d",
                       c->fd, c->name, p[0], id, rc);
#endif
                return false;
            }
            c->virgl_ctx = id;
            c->virgl_capset = p[0];
            virgl_contexts_created++;
            virgl_end();
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
            ps5log("gpud vtest CONTEXT_INIT ok fd=%d name=%s capset=%u ctx=%u",
                   c->fd, c->name, p[0], id);
#endif
            return true;
        }
#endif
        if (p[0] != 4) return false;
        c->ctx = gpud_core_context_create(c->name, retire, c);
#ifdef PS5WL_PS5
        if (!c->ctx || PS5WL_GPUD_VTEST_TRACE)
            ps5log("gpud vtest CONTEXT_INIT %s fd=%d name=%s capset=4 ctx=%u",
                   c->ctx ? "ok" : "failed", c->fd, c->name, c->ctx);
#endif
        return c->ctx != 0;
    case VCMD_RESOURCE_CREATE_BLOB: {
#if PS5WL_GPUD && PS5WL_GPUD_HOST3D
        if (c->virgl_ctx) {
            if (n != 7) return false;
            int fd = -1;
            uint64_t pool_handle = 0, pool_offset = 0;
            uint32_t status = virgl_create_blob(c, p, &fd, &pool_handle, &pool_offset);
            if (status) {
                uint32_t error[2] = {0, status};
                return reply(c, cmd, error, 2); /* No record/fd; context stays live. */
            }
            bool ok = reply(c, cmd, &p[6], 1);
#ifdef PS5WL_PS5
            if (ok && c->dmem_reply) {
                const struct ps5wl_dmem_blob_reply metadata = {
                    .kind = pool_handle ? 1u : 0u,
                    .pool_handle = pool_handle, .pool_offset = pool_offset,
                };
                ok = output(c->fd, &metadata, sizeof(metadata));
            }
#endif
            if (ok && fd >= 0) ok = send_fd(c, fd);
            if (fd >= 0) close(fd);
            return ok;
        }
#endif
        if (n != 6 || !c->ctx || p[0] != VCMD_BLOB_TYPE_HOST3D || c->resources >= LIMIT) return false;
        uint32_t id = gpud_core_new_resource_id(), map;      /* S1: unique across all connections */
        if (!id) return false;
        uint64_t pool_handle = 0, pool_offset = 0;
        int fd = gpud_core_blob(c->ctx, id, u64(p+4), u64(p+2), p[1], &map,
                                &pool_handle, &pool_offset);
        if (fd < 0 && fd != GPUD_BLOB_DIRECT) return false;
        if (fd == GPUD_BLOB_DIRECT && (!c->dmem_reply || !pool_handle)) {
            gpud_core_unref(c->ctx, id);
            return false;
        }
        c->resources++;
        if (fd >= 0) owned_add(c, id, fd);
        bool ok = reply(c, cmd, &id, 1);
#ifdef PS5WL_PS5
        if (ok && c->dmem_reply) {
            const struct ps5wl_dmem_blob_reply metadata = {
                .kind = fd == GPUD_BLOB_DIRECT ? 1u : 0u,
                .pool_handle = pool_handle, .pool_offset = pool_offset,
            };
            ok = output(c->fd, &metadata, sizeof(metadata));
        }
#endif
        if (ok && fd >= 0) ok = send_fd(c, fd);
        if (fd >= 0) close(fd);
        return ok;
    }
    case GPUD_VCMD_RESOURCE_IMPORT: {
        if (n != 4 || !c->version) return false;
#ifdef PS5WL_GPUD
        if (!c->ctx && !c->virgl_ctx) return false;
#else
        if (!c->ctx) return false;
#endif
        /* Always consume the descriptor before replying, even on a semantic
         * failure. A missing descriptor is a broken wire, not an import error. */
        int fd = recv_fd(c);
        if (fd < 0) return false;
        uint64_t size = u64(p+1);
        struct stat st;
        r[0] = EINVAL;
        if (p[0] && size && !p[3] && c->resources < LIMIT &&
            !fstat(fd, &st) && st.st_size >= 0 && (uint64_t)st.st_size >= size) {
#ifdef PS5WL_GPUD
            if (c->virgl_ctx) {
                r[0] = virgl_import_venus_shm(c, p[0], size, &st, &fd);
            } else
#endif
            {
                int identity = dup(fd);       /* gpud_core_import consumes fd */
                r[0] = gpud_core_import(c->ctx, p[0], fd, (uint64_t)st.st_size);
                fd = -1;
                if (!r[0]) {
                    c->resources++;
                    if (identity >= 0) owned_add(c, p[0], identity);
                }
                if (identity >= 0) close(identity);
            }
        }
        if (fd >= 0) close(fd);
        return reply(c, cmd, r, 1);          /* logical errors keep the client */
    }
#ifdef PS5WL_GPUD
    case VCMD_RESOURCE_CREATE_GLOBAL:
        if (n != 11) return false;
        r[0] = virgl_create_global(c, p);
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_ATTACH_GLOBAL:
        if (n != 1) return false;
        r[0] = virgl_attach_global(c, p[0]);
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_TRANSFER_LAYOUT: {
        if (n != 10 || !c->virgl_ctx) return false;
        uint32_t layout[6] = {0};
        virgl_begin();
        virgl_layout_locked(c, p, layout);
        virgl_end();
        return reply(c, cmd, layout, 6);
    }
    case VCMD_RESOURCE_ATTACH_BACKING:
        if (n != 3) return false;
        r[0] = virgl_attach_backing(c, p[0], u64(p + 1));
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_DETACH_BACKING:
        if (n != 1) return false;
        r[0] = virgl_detach_owned_backing(c, p[0]);
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_STAGING_PUSH:
        if (n < 4 || p[3] > VIRGL_STAGING_MAX ||
            (uint64_t)(n - 4) * 4 < p[3] ||
            (uint64_t)(n - 4) * 4 >= (uint64_t)p[3] + 4) return false;
        r[0] = virgl_staging_push(c, p);
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_STAGING_PULL:
        if (n != 4) return false;
        return virgl_staging_pull(c, cmd, p);
    case VCMD_RESOURCE_STAGING_RELEASE:
        if (n != 4) return false;
        r[0] = virgl_staging_release(c, p);
        return reply(c, cmd, r, 1);
#endif
    case VCMD_TRANSFER_GET:
    case VCMD_TRANSFER_PUT:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) return virgl_transfer(c, cmd, p, n);
#endif
        return false;
    case VCMD_SUBMIT_CMD:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx && n > 0) {
            virgl_begin();
#if PS5WL_GPUD_HOST3D
            virgl_mirror_submit(c);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_VREND_SUBMIT);
#endif
            int rc = virgl_renderer_submit_cmd(p, c->virgl_ctx, n);
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_VREND);
#endif
            virgl_end();
            return !rc;
        }
#endif
        return false;
#ifdef PS5WL_GPUD
    case VCMD_GET_LAST_SUBMIT_STATUS:
        /* Wire: [0, 0x109] -> [1, 0x109, positive_errno].
         * Only the virgl context that submitted may consume its status. */
        if (n || !c->virgl_ctx) return false;
        r[0] = c->last_submit_status;
        if (r[0] && (++c->submit_status_errors <= 8 ||
                     c->submit_status_errors % 256 == 0))
            sync_trace("virgl submit-status ctx=%u status=%u previous_words=%u first_cmd=%#x renderer_rc=%d repeat=%u",
                       c->virgl_ctx, r[0], c->last_submit_words,
                       c->last_submit_command, c->last_submit_renderer_rc,
                       c->submit_status_errors);
        c->last_submit_status = 0;
        return reply(c, cmd, r, 1);
#endif
    case VCMD_RESOURCE_UNREF:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) {
            if (n != 1 || !virgl_owned(c, p[0])) return false;
            virgl_begin();
            for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
                if (ref->resource->id == p[0]) {
                    virgl_drop_ref(c, ref, true); /* core unmaps before UNREF */
                    break;
                }
            virgl_end();
            return true;
        }
#endif
        if (n != 1 || !c->ctx || !p[0] || !gpud_core_unref(c->ctx, p[0])) return false;
        if (c->resources) c->resources--;
        owned_remove(c, p[0]);
        return true;
    case VCMD_SUBMIT_CMD2: return submit(c, p, n);
    case VCMD_SYNC_CREATE:
        if (n != 2 || c->sync_count == LIMIT) return false;
        pthread_mutex_lock(&c->mutex);
        r[0] = c->sync_count++; c->syncs[r[0]] = (struct sync){u64(p), true};
        pthread_mutex_unlock(&c->mutex); return reply(c, cmd, r, 1);
    case VCMD_SYNC_UNREF: case VCMD_SYNC_READ: case VCMD_SYNC_WRITE: {
        if (n != (cmd == VCMD_SYNC_WRITE ? 3u : 1u)) return false;
        pthread_mutex_lock(&c->mutex);
        bool ok = valid_sync(c, p[0]);
        uint64_t value = 0;
        if (ok) {
            if (cmd == VCMD_SYNC_WRITE) { c->syncs[p[0]].value = u64(p+1); check_waits(c); }
            if (cmd == VCMD_SYNC_UNREF) c->syncs[p[0]].live = false;
            value = c->syncs[p[0]].value;
        }
        pthread_mutex_unlock(&c->mutex);
        return ok && (cmd != VCMD_SYNC_READ || reply(c, cmd, &value, 2));
    }
    case VCMD_SYNC_WAIT: {
        if (n < 2 || (n-2)%3 || (n-2)/3 > LIMIT || p[0] & ~VCMD_SYNC_WAIT_FLAG_ANY) return false;
        unsigned count = (n-2)/3;
        struct waiting *w = calloc(1, sizeof(*w) + count * sizeof(struct point));
        if (!w) return false;
        int fds[2];
        if (pipe(fds)) { free(w); return false; }
        w->readfd = fds[0]; w->writefd = fds[1];
        fcntl(fds[0], F_SETFD, FD_CLOEXEC); fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        w->any = p[0] & VCMD_SYNC_WAIT_FLAG_ANY; w->count = count;
        w->deadline = p[1] == UINT32_MAX ? UINT64_MAX : now_ms() + p[1];
        pthread_mutex_lock(&c->mutex);
        bool ok = c->waiting_count < LIMIT;
        for (unsigned i = 0; i < count; i++) {
            uint32_t *s = &p[2+i*3];
            if (!valid_sync(c, s[0])) { ok = false; break; }
            w->points[i] = (struct point){s[0], u64(s+1)};
        }
        if (ok) {
            /* Send before publishing: an immediate callback must not close the fd. */
            sync_trace("wait-create ctx=%u points=%u any=%u timeout_ms=%u",
                       c->ctx, count, w->any, p[1]);
            ok = reply(c, cmd, NULL, 0) && send_fd(c, fds[0]);
            if (ok) { w->next = c->waiting; c->waiting = w; c->waiting_count++; check_waits(c); }
        }
        pthread_mutex_unlock(&c->mutex);
        if (!ok) { close(fds[0]); close(fds[1]); free(w); }
        return ok;
    }
    default: return false;
    }
}
static void *client_main(void *opaque)
{
    struct client *c = opaque;
#if PS5WL_GPUD_SLOW_REQUEST
    struct slow_request slow = {0};
    uint32_t request_cmd = 0;
    slow_current = &slow;
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    struct gpud_profile profile;
    gpud_profile_init(&profile, "gpud-vtest-client");
#endif
    uint32_t h[2], *payload = NULL;
    uint32_t last_cmd = 0, last_words = 0;
    uint64_t commands = 0, recv_bytes = 0;
    const char *close_reason = "unknown";
    int close_detail = 0;
    size_t got = 0, needed = sizeof(h);
    bool header = true;
#ifdef PS5WL_GPUD
    bool put_header = false, push_header = false;
#endif
#if PS5WL_GPUD_VTEST_TRACE
    uint64_t last_started_ms = now_ms(), last_ended_ms = last_started_ms;
    bool idle_reported = false;
#endif
    for (;;) {
        struct pollfd pfd = {c->fd, POLLIN, 0};
#ifdef PS5WL_PS5
        gpud_worker_phase(c, GPUD_WORKER_POLL, last_cmd);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        struct gpud_profile_stamp start = gpud_profile_now();
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        if (slow.active) slow_stage_set(SLOW_SOCKET_WAIT);
#endif
        int ready = poll(&pfd, 1, wait_timeout(c));
#if PS5WL_GPUD_SLOW_REQUEST
        if (slow.active) slow_stage_set(SLOW_DISPATCH);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        gpud_profile_add(&profile, GPUD_POLL, start, gpud_profile_now());
        gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 0);
#endif
        pthread_mutex_lock(&c->mutex); check_waits(c); pthread_mutex_unlock(&c->mutex);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { close_reason = "poll-error"; close_detail = errno; break; }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            close_reason = "poll-error"; close_detail = pfd.revents; break;
        }
        /* POLLIN and POLLHUP may arrive together: drain the last command
         * before declaring peer EOF, so an orderly half-close keeps its reply. */
        if ((pfd.revents & POLLHUP) && !(pfd.revents & POLLIN)) {
            close_reason = "peer-poll-hup"; close_detail = pfd.revents; break;
        }
        if (!ready) {
#if PS5WL_GPUD_VTEST_TRACE
            uint64_t idle_ms = now_ms() - last_ended_ms;
            if (c->ctx && commands && !idle_reported && idle_ms >= 5000) {
                pthread_mutex_lock(&c->mutex);
                unsigned pending = c->pending_count, waits = c->waiting_count;
                pthread_mutex_unlock(&c->mutex);
                sync_trace("client-idle fd=%d name=%s ctx=%u cmd=%u words=%u start_ms=%llu end_ms=%llu idle_ms=%llu commands=%llu pending=%u waits=%u",
                           c->fd, c->name, c->ctx, last_cmd, last_words,
                           (unsigned long long)last_started_ms,
                           (unsigned long long)last_ended_ms,
                           (unsigned long long)idle_ms,
                           (unsigned long long)commands, pending, waits);
                idle_reported = true;
            }
#endif
            continue;
        }
#if PS5WL_GPUD_SLOW_REQUEST
        if (!slow.active) {
            slow_start(&slow); /* First available header byte, not idle poll. */
            request_cmd = 0;
        }
#endif
        char *dst = header ? (char *)h : (char *)payload;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        start = gpud_profile_now();
#endif
#ifdef PS5WL_PS5
        gpud_worker_phase(c, GPUD_WORKER_RECV, last_cmd);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_RECV);
#endif
        ssize_t size = recv(c->fd, dst + got, needed - got, 0);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        gpud_profile_add(&profile, GPUD_RECV, start, gpud_profile_now());
#endif
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) {
            close_reason = size == 0 ? "peer-recv-eof" : "recv-error";
            close_detail = size < 0 ? errno : 0;
            break;
        }
        recv_bytes += (uint64_t)size;
        got += size;
        if (got < needed) continue;
        if (header) {
            last_cmd = h[1]; last_words = h[0];
#if PS5WL_GPUD_SLOW_REQUEST
            request_cmd = h[1];
#endif
#ifdef PS5WL_GPUD
            if (h[0] > MAX_WORDS &&
                !(h[1] == VCMD_RESOURCE_STAGING_PUSH &&
                  h[0] <= 4u + VIRGL_STAGING_MAX / 4u)) {
                close_reason = "header-word-limit"; close_detail = E2BIG; break;
            }
            if ((h[1] == VCMD_TRANSFER_PUT && h[0] < 11) ||
                (h[1] == VCMD_RESOURCE_STAGING_PUSH && h[0] < 4)) {
                close_reason = "header-short-transfer"; close_detail = EPROTO; break;
            }
            put_header = h[1] == VCMD_TRANSFER_PUT;
            push_header = h[1] == VCMD_RESOURCE_STAGING_PUSH;
#else
            if (h[0] > MAX_WORDS) {
                close_reason = "header-word-limit"; close_detail = E2BIG; break;
            }
#endif
            size_t alloc = h[1] == VCMD_CREATE_RENDERER ? h[0] : (size_t)h[0] * 4;
            needed = alloc;
#ifdef PS5WL_GPUD
            if (put_header) needed = 11u * sizeof(uint32_t);
            if (push_header) needed = 4u * sizeof(uint32_t);
#endif
            payload = alloc ? malloc(alloc) : NULL;
            if (alloc && !payload) {
                close_reason = "payload-alloc"; close_detail = ENOMEM; break;
            }
            got = 0; header = false;
            if (needed) continue;
        }
#ifdef PS5WL_GPUD
        if (put_header) {
            uint32_t bytes = payload[10];
            if (bytes > (size_t)(h[0] - 11) * 4 || h[0] != 11u + ((uint64_t)bytes + 3) / 4) {
                close_reason = "transfer-size"; close_detail = EPROTO; break;
            }
            needed = 11u * sizeof(uint32_t) + bytes;
            put_header = false;
            if (got < needed) continue;
        }
        if (push_header) {
            uint32_t bytes = payload[3];
            if (bytes > VIRGL_STAGING_MAX || (uint64_t)(h[0] - 4) * 4 < bytes ||
                (uint64_t)(h[0] - 4) * 4 >= (uint64_t)bytes + 4) {
                close_reason = "staging-push-size"; close_detail = EPROTO; break;
            }
            needed = 4u * sizeof(uint32_t) + bytes;
            push_header = false;
            if (got < needed) continue;
        }
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        start = gpud_profile_now();
#endif
#if PS5WL_GPUD_VTEST_TRACE
        last_started_ms = now_ms();
        if (c->ctx && commands < 16)
            sync_trace("client-command begin fd=%d name=%s ctx=%u cmd=%u words=%u start_ms=%llu",
                       c->fd, c->name, c->ctx, h[1], h[0],
                       (unsigned long long)last_started_ms);
#endif
#ifdef PS5WL_PS5
        gpud_worker_phase(c, GPUD_WORKER_COMMAND, h[1]);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
        bool ok = command(c, h[1], payload, h[0]);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_finish(&slow, c, request_cmd, payload, h[0]);
#endif
#if PS5WL_GPUD_VTEST_TRACE
        last_ended_ms = now_ms();
        idle_reported = false;
        if (c->ctx && commands < 16)
            sync_trace("client-command end fd=%d name=%s ctx=%u cmd=%u words=%u end_ms=%llu ok=%u",
                       c->fd, c->name, c->ctx, h[1], h[0],
                       (unsigned long long)last_ended_ms, ok);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        gpud_profile_add(&profile, GPUD_WORK, start, gpud_profile_now());
#endif
        if (!ok) {
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
            ps5log("gpud vtest handshake/command failed fd=%d name=%s cmd=%u length=%u version=%u ctx=%u virgl=%u",
                   c->fd, c->name, h[1], h[0], c->version, c->ctx, c->virgl_ctx);
#elif defined(PS5WL_PS5)
            ps5log("gpud vtest handshake/command failed fd=%d name=%s cmd=%u length=%u version=%u ctx=%u",
                   c->fd, c->name, h[1], h[0], c->version, c->ctx);
#else
            fprintf(stderr, "gpud vtest disconnect: command=%u length=%u\n", h[1], h[0]);
#endif
            close_reason = "command-handler";
            break;
        }
        commands++;
        free(payload); payload = NULL; header = true; got = 0; needed = sizeof(h);
    }
#if PS5WL_GPUD_SLOW_REQUEST
    slow_finish(&slow, c, request_cmd, NULL, 0); /* Incomplete or aborted wire request. */
    slow_current = NULL;
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#endif
#ifdef PS5WL_PS5
    /* Capset-only probes and short clean closes are routine; abnormal closes
     * and workers with a substantive command history remain observable. */
    bool routine_eof = !strcmp(close_reason, "peer-recv-eof") ||
                       !strcmp(close_reason, "peer-poll-hup");
    bool record_exit = PS5WL_GPUD_VTEST_TRACE || !routine_eof || commands >= 32;
    gpud_worker_phase(c, GPUD_WORKER_TEARDOWN, last_cmd);
#endif
    free(payload);
#ifdef PS5WL_GPUD
    size_t backing_live = 0, backing_total = 0;
    virgl_begin();
    for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
        if (ref->resource->backing_attached)
            backing_live += ref->resource->staging.iov_len;
    backing_total = virgl_backing_bytes;
    virgl_end();
#ifdef PS5WL_PS5
    if (backing_live) record_exit = true;
    unsigned pending_count, waiting_count;
    pthread_mutex_lock(&c->mutex);
    pending_count = c->pending_count;
    waiting_count = c->waiting_count;
    pthread_mutex_unlock(&c->mutex);
    if (record_exit)
        ps5log("gpud vtest closing fd=%d name=%s ctx=%u virgl=%u capset=%u reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu backing_live=%zu backing_total=%zu backing_limit=%llu resources=%u sync_slots=%u pending=%u waits=%u",
               c->fd, c->name, c->ctx, c->virgl_ctx, c->virgl_capset,
               close_reason, close_detail, last_cmd, last_words,
               (unsigned long long)commands, (unsigned long long)recv_bytes,
               backing_live, backing_total, (unsigned long long)VIRGL_BACKING_TOTAL_MAX, c->resources,
               c->sync_count - 1, pending_count, waiting_count);
#elif defined(PS5WL_PS5)
    if (record_exit)
        ps5log("gpud vtest closing fd=%d name=%s ctx=%u reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu",
               c->fd, c->name, c->ctx, close_reason, close_detail, last_cmd,
               last_words, (unsigned long long)commands, (unsigned long long)recv_bytes);
#endif
#else
    fprintf(stderr, "gpud vtest closing fd=%d reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu\n",
            c->fd, close_reason, close_detail, last_cmd, last_words,
            (unsigned long long)commands, (unsigned long long)recv_bytes);
#endif
    if (c->ctx) gpud_core_context_destroy(c->ctx);
#ifdef PS5WL_GPUD
    if (c->virgl_ctx) {
        virgl_begin();
        while (c->virgl_refs) virgl_drop_ref(c, c->virgl_refs, false); /* peer EOF: guest may remain mapped */
        virgl_renderer_context_destroy(c->virgl_ctx);
        virgl_contexts_destroyed++;
#if !defined(PS5WL_PS5)
        /* The native leak fixture samples actual teardown, not the guest
         * core's unrelated ctx_destroyed counter. Never log on PS5. */
        if (virgl_contexts_destroyed % 100 == 0 &&
            getenv("PS5WL_GPUD_TEST_VIRGL"))
            sync_trace("virgl context census created=%llu destroyed=%llu live=%llu",
                       (unsigned long long)virgl_contexts_created,
                       (unsigned long long)virgl_contexts_destroyed,
                       (unsigned long long)(virgl_contexts_created - virgl_contexts_destroyed));
#endif
#ifdef PS5WL_PS5
        size_t mirror_shm;
        pthread_mutex_lock(&virgl_mirror_lock);
        mirror_shm = virgl_mirror_bytes / 3;
        pthread_mutex_unlock(&virgl_mirror_lock);
#if PS5WL_GPUD_DIRECT_STAGING
        size_t direct_pool_bytes, direct_pool_free;
        ps5wl_staging_usage(&virgl_staging_pool, &direct_pool_bytes, &direct_pool_free);
        if (record_exit)
            ps5log("gpud virgl context destroyed ctx=%u name=%s anon_live=%zu anon_limit=%u pool_live=%zu pool_free=%zu pool_bytes=%zu mirror_shm_live=%zu backing_live=%zu",
                   c->virgl_ctx, c->name, virgl_small_staging_bytes,
                   VIRGL_SMALL_STAGING_MAX, direct_pool_bytes - direct_pool_free,
                   direct_pool_free, direct_pool_bytes, mirror_shm, virgl_backing_bytes);
#else
        if (record_exit)
            ps5log("gpud virgl context destroyed ctx=%u name=%s backing_live=%zu mirror_shm_live=%zu",
                   c->virgl_ctx, c->name, virgl_backing_bytes, mirror_shm);
#endif
#endif
        virgl_end();
        util_hash_table_destroy(c->virgl_owned);
        c->virgl_owned = NULL;
        c->virgl_ctx = 0;
    }
    if (c->virgl_capset) atomic_fetch_sub(&virgl_pending_fences, c->pending_count);
#endif
    while (c->pending) { struct pending *p = c->pending; c->pending = p->next; free(p); }
    while (c->owned) { struct owned *o = c->owned; c->owned = o->next; free(o); }
    while (c->waiting) { struct waiting *w = c->waiting; c->waiting = w->next; close(w->readfd); close(w->writefd); free(w); }
#ifdef PS5WL_PS5
    if (record_exit)
        ps5log("gpud vtest worker exit fd=%d ctx=%u cmd=%u phase=%u phase_started_ms=%llu reason=%s detail=%d",
               c->fd, atomic_load(&c->watch->ctx), last_cmd,
               atomic_load(&c->watch->phase),
               (unsigned long long)atomic_load(&c->watch->phase_ms),
               close_reason, close_detail);
    atomic_store(&c->watch->active, false);
#endif
    pthread_mutex_lock(&clients_lock);
    struct client **p = &clients; while (*p != c) p = &(*p)->next;
    *p = c->next; close(c->fd); pthread_cond_broadcast(&clients_cond);
    pthread_mutex_unlock(&clients_lock);
    pthread_mutex_destroy(&c->mutex); free(c); return NULL;
}
static void *accept_main(void *unused)
{
    (void)unused;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    struct gpud_profile profile;
    gpud_profile_init(&profile, "gpud-vtest-accept");
#endif
    for (;;) {
        struct pollfd fds[] = {
            {listener, POLLIN, 0}, {listener_wake[0], POLLIN, 0},
#ifdef PS5WL_GPUD
            {atomic_load(&virgl_poll_fd), POLLIN, 0},
#endif
        };
#ifdef PS5WL_GPUD
        /* Pipe wake is primary; 20 ms only guards discovery and lost wakes.
         * poll() sleeps even before the first virgl context opens. */
        int fallback_ms = 20;
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        struct gpud_profile_stamp start = gpud_profile_now();
        int ready = poll(fds, sizeof(fds) / sizeof(fds[0]),
#ifdef PS5WL_GPUD
                         fallback_ms
#else
                         15000
#endif
        );
        gpud_profile_add(&profile, GPUD_POLL, start, gpud_profile_now());
        gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 0);
        if (!ready
#ifdef PS5WL_GPUD
            && !atomic_load(&virgl_pending_fences)
#endif
        ) continue;
#else
        int ready = poll(fds, sizeof(fds) / sizeof(fds[0]),
#ifdef PS5WL_GPUD
                         fallback_ms
#else
                         -1
#endif
        );
#endif
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || fds[1].revents) break;
#ifdef PS5WL_GPUD
        if ((fds[2].revents & POLLIN) || (!ready && atomic_load(&virgl_pending_fences))) {
            virgl_begin();
            virgl_renderer_poll();
            virgl_end();
        }
#endif
        if (!(fds[0].revents & POLLIN)) continue;
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) { if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue; break; }
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        ps5log("gpud vtest accepted fd=%d", fd);
#endif
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        int flags = fcntl(fd, F_GETFL);
        if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        pthread_mutex_lock(&clients_lock);
#ifndef PS5WL_PS5
        /* Host-only deterministic contention: a second client sits in
         * admission while the compositor-equivalent idle probe runs. */
        static unsigned host_accept_count;
        const char *hold = getenv("GPUD_HOST_TEST_ACCEPT_LOCK_HOLD_MS");
        if (hold && ++host_accept_count == 2) {
            unsigned long ms = strtoul(hold, NULL, 10);
            const char *mark = getenv("GPUD_HOST_TEST_ACCEPT_LOCK_MARK");
            if (mark) {
                int marker = open(mark, O_WRONLY | O_CREAT | O_EXCL, 0600);
                if (marker >= 0) close(marker);
            }
            if (ms > 0 && ms <= 5000) {
                const struct timespec nap = {ms / 1000, (ms % 1000) * 1000000};
                nanosleep(&nap, NULL);
            }
        }
#endif
        unsigned peers = 0;
        for (struct client *peer = clients; peer; peer = peer->next) peers++;
        if (peers >= MAX_CLIENTS) {
#ifdef PS5WL_PS5
            ps5log("gpud vtest rejected fd=%d reason=connections peers=%u limit=%u",
                   fd, peers, MAX_CLIENTS);
#endif
            pthread_mutex_unlock(&clients_lock);
            close(fd); continue;
        }
#ifdef PS5WL_PS5
        struct gpud_worker_watch *watch = NULL;
        for (unsigned i = 0; i < MAX_CLIENTS; i++)
            if (!atomic_load(&worker_watch[i].active)) {
                watch = &worker_watch[i];
                break;
            }
        if (!watch) {
            pthread_mutex_unlock(&clients_lock);
            ps5log("gpud vtest rejected fd=%d reason=worker-watch-slots", fd);
            close(fd);
            continue;
        }
#endif
        struct client *c = calloc(1, sizeof(*c));
        if (!c) {
#ifdef PS5WL_PS5
            ps5log("gpud vtest rejected fd=%d reason=client-alloc errno=%d",
                   fd, ENOMEM);
#endif
            pthread_mutex_unlock(&clients_lock);
            close(fd); continue;
        }
        c->fd = fd; c->sync_count = 1; pthread_mutex_init(&c->mutex, NULL);
#ifdef PS5WL_PS5
        c->watch = watch;
        atomic_store(&watch->fd, fd);
        atomic_store(&watch->ctx, 0);
        atomic_store(&watch->cmd, 0);
        atomic_store(&watch->phase_ms, 0);
        atomic_store(&watch->phase, 0);
        atomic_store(&watch->reported_ms, 0);
        atomic_store(&watch->active, true);
#endif
        c->next = clients; clients = c;
        pthread_t thread;
        int error = pthread_create(&thread, NULL, client_main, c);
        if (error) {
#ifdef PS5WL_PS5
            atomic_store(&watch->active, false);
#endif
            clients = c->next; close(fd); pthread_mutex_destroy(&c->mutex); free(c);
        } else pthread_detach(thread);
        pthread_mutex_unlock(&clients_lock);
#ifdef PS5WL_PS5
        if (error)
            ps5log("gpud vtest rejected fd=%d reason=thread-create rc=%d peers=%u",
                   fd, error, peers + 1);
        else if (PS5WL_GPUD_VTEST_TRACE)
            ps5log("gpud vtest admitted fd=%d peers=%u limit=%u",
                   fd, peers + 1, MAX_CLIENTS);
#endif
    }
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#endif
    pthread_mutex_lock(&clients_lock);
    accept_done = true;
    pthread_cond_broadcast(&clients_cond);
    pthread_mutex_unlock(&clients_lock);
    return NULL;
}
/* S2: see ps5wl_gpud.h.  Snapshot, per connection that holds the object, the last fence submitted so far, then wait until none of those fences is pending.  A connection that
 * goes away meanwhile is idle by definition (its context is destroyed, which drains the device). */
struct idle_mark { uint32_t ctx; uint64_t fence; };
/* The compositor calls this on its Wayland thread before presenting a shared
 * buffer. A 200 ms fence deadline must include time waiting for GPUD locks:
 * a client logging or creating a context may otherwise block the heartbeat
 * for >3 s before the original timeout even starts. No optimistic success. */
static int idle_lock_until(pthread_mutex_t *lock, uint64_t deadline)
{
    for (;;) {
        int rc = pthread_mutex_trylock(lock);
        if (!rc) return 0;
        if (rc != EBUSY) return -rc;
        if (now_ms() >= deadline) return -ETIMEDOUT;
        const struct timespec nap = {0, 500000};
        nanosleep(&nap, NULL);
    }
}
static int idle_mark_pending(const struct idle_mark *m, uint64_t deadline, bool *pending)
{
    *pending = false;
    int rc = idle_lock_until(&clients_lock, deadline);
    if (rc) return rc;
    for (struct client *c = clients; c; c = c->next) {
        if (c->ctx != m->ctx) continue;
        rc = idle_lock_until(&c->mutex, deadline);
        if (rc) break;
        for (struct pending *p = c->pending; p; p = p->next)
            if (p->fence <= m->fence) { *pending = true; break; }
        pthread_mutex_unlock(&c->mutex);
        break;
    }
    pthread_mutex_unlock(&clients_lock);
    return rc;
}
int ps5wl_gpud_wait_resource_idle(int fd, unsigned timeout_ms)
{
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) return -EBADF;
    struct idle_mark marks[64];
    unsigned count = 0;
    uint64_t deadline = now_ms() + timeout_ms;
    int rc = idle_lock_until(&clients_lock, deadline);
    if (rc) return rc;
    for (struct client *c = clients; c && count < 64; c = c->next) {
        rc = idle_lock_until(&c->mutex, deadline);
        if (rc) {
            pthread_mutex_unlock(&clients_lock);
            return rc;
        }
        for (struct owned *o = c->owned; o; o = o->next)
            if (o->dev == st.st_dev && o->ino == st.st_ino) {
                marks[count++] = (struct idle_mark){c->ctx, c->fence};
                break;
            }
        pthread_mutex_unlock(&c->mutex);
    }
    pthread_mutex_unlock(&clients_lock);
    for (;;) {
        bool pending = false;
        for (unsigned i = 0; i < count; i++) {
            bool one = false;
            rc = idle_mark_pending(&marks[i], deadline, &one);
            if (rc) return rc;
            if (one) pending = true;
        }
        if (!pending) return 0;
        if (now_ms() >= deadline) return -ETIMEDOUT;
        const struct timespec nap = {0, 500000};
        nanosleep(&nap, NULL);
    }
}
int gpud_vtest_start(const char *path)
{
#ifdef PS5WL_PS5
    struct rlimit nofile;
    pthread_attr_t attr;
    size_t thread_stack_bytes = 0;
    if (!pthread_attr_init(&attr)) {
        (void)pthread_attr_getstacksize(&attr, &thread_stack_bytes);
        pthread_attr_destroy(&attr);
    }
    if (!getrlimit(RLIMIT_NOFILE, &nofile))
        ps5log("gpud vtest budget max_clients=%u client_bytes=%zu thread_stack_bytes=%zu nofile_soft=%llu nofile_hard=%llu",
               MAX_CLIENTS, sizeof(struct client), thread_stack_bytes,
               (unsigned long long)nofile.rlim_cur, (unsigned long long)nofile.rlim_max);
    else
        ps5log("gpud vtest budget max_clients=%u client_bytes=%zu thread_stack_bytes=%zu nofile_errno=%d",
               MAX_CLIENTS, sizeof(struct client), thread_stack_bytes, errno);
#endif
    if (strlen(path) >= sizeof(socket_path)) return -ENAMETOOLONG;
    strcpy(socket_path, path);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) return -errno;
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    fcntl(listener, F_SETFL, O_NONBLOCK);
    if (gpud_unix_bind(listener, path, SOCK_STREAM) || listen(listener, MAX_CLIENTS)) {
        int error = errno; close(listener); listener = -1; return -error;
    }
    if (pipe(listener_wake)) {
        int error = errno; close(listener); listener = -1; unlink(path); return -error;
    }
    fcntl(listener_wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(listener_wake[1], F_SETFD, FD_CLOEXEC);
    int wake_flags = fcntl(listener_wake[1], F_GETFL);
    if (wake_flags >= 0) fcntl(listener_wake[1], F_SETFL, wake_flags | O_NONBLOCK);
    pthread_mutex_lock(&clients_lock);
    accept_done = false;
    pthread_mutex_unlock(&clients_lock);
    int error = pthread_create(&accept_thread, NULL, accept_main, NULL);
    if (error) { close(listener); listener = -1; close(listener_wake[0]); close(listener_wake[1]); unlink(path); return -error; }
    accepting = true;
#ifdef PS5WL_PS5
    pthread_mutex_lock(&watchdog_lock);
    watchdog_stop = watchdog_done = false;
    pthread_mutex_unlock(&watchdog_lock);
    error = pthread_create(&watchdog_thread, NULL, gpud_watchdog_main, NULL);
    if (error) {
        int stopped = gpud_vtest_shutdown(1000);
        return stopped ? stopped : -error;
    }
    watchdog_started = true;
#endif
    return 0;
}
int gpud_vtest_shutdown(unsigned timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++; until.tv_nsec -= 1000000000L;
    }
    if (accepting) {
        const char byte = 1;
        ssize_t n;
        do { n = write(listener_wake[1], &byte, 1); } while (n < 0 && errno == EINTR);
        /* EAGAIN means a prior wake byte is already pending. */
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return -errno;
        pthread_mutex_lock(&clients_lock);
        int error = 0;
        while (!accept_done && !error)
            error = pthread_cond_timedwait(&clients_cond, &clients_lock, &until);
        bool done = accept_done;
        pthread_mutex_unlock(&clients_lock);
        if (!done) return -EBUSY; /* keep wake pipe/listener and worker valid */
        pthread_join(accept_thread, NULL); /* worker published completion */
        close(listener_wake[0]); close(listener_wake[1]);
        close(listener); listener = -1; accepting = false; unlink(socket_path);
    }
    pthread_mutex_lock(&clients_lock);
    for (struct client *c = clients; c; c = c->next) shutdown(c->fd, SHUT_RDWR);
    pthread_mutex_unlock(&clients_lock);
    return 0;
}
#ifdef PS5WL_GPUD
static void *virgl_cleanup_main(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&virgl_lock);
    if (virgl_ready) virgl_renderer_cleanup(&virgl_resources);
    if (virgl_resources) util_hash_table_destroy(virgl_resources);
    for (unsigned i = 0; i < 2; i++) {
        free(virgl_caps[i].reply);
        virgl_caps[i].reply = NULL;
        virgl_caps[i].words = virgl_caps[i].version = 0;
    }
    virgl_resources = NULL;
    virgl_ready = false;
    virgl_attempted = false;
    atomic_store(&virgl_poll_fd, -1);
    virgl_next_ctx = 1;
    pthread_mutex_lock(&virgl_cleanup_lock);
    virgl_cleanup_done = true;
    pthread_cond_broadcast(&virgl_cleanup_cond);
    pthread_mutex_unlock(&virgl_cleanup_lock);
    pthread_mutex_unlock(&virgl_lock);
    return NULL;
}
#endif

int gpud_vtest_drain(unsigned ms)
{
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000; until.tv_nsec += (ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&clients_lock);
    int error = 0;
    while (clients && !error) error = pthread_cond_timedwait(&clients_cond, &clients_lock, &until);
    bool done = !clients; pthread_mutex_unlock(&clients_lock);
#ifdef PS5WL_PS5
    if (done && watchdog_started) {
        pthread_mutex_lock(&watchdog_lock);
        watchdog_stop = true;
        pthread_cond_broadcast(&watchdog_cond);
        error = 0;
        while (!watchdog_done && !error)
            error = pthread_cond_timedwait(&watchdog_cond, &watchdog_lock, &until);
        bool stopped = watchdog_done;
        pthread_mutex_unlock(&watchdog_lock);
        if (!stopped) return -EBUSY; /* retain fixed slots if reporting stalls */
        pthread_join(watchdog_thread, NULL);
        watchdog_started = false;
    }
#endif
#ifdef PS5WL_GPUD
    if (done && (virgl_attempted || virgl_cleanup_started)) {
        pthread_mutex_lock(&virgl_cleanup_lock);
        if (!virgl_cleanup_started) {
            error = pthread_create(&virgl_cleanup_thread, NULL, virgl_cleanup_main, NULL);
            if (error) {
                pthread_mutex_unlock(&virgl_cleanup_lock);
                return -EBUSY;
            }
            virgl_cleanup_started = true;
        }
        error = 0;
        while (!virgl_cleanup_done && !error)
            error = pthread_cond_timedwait(&virgl_cleanup_cond, &virgl_cleanup_lock, &until);
        bool cleanup_done = virgl_cleanup_done;
        pthread_mutex_unlock(&virgl_cleanup_lock);
        if (!cleanup_done) return -EBUSY; /* no vkr fini; native exit owns the GPU mappings */
        pthread_join(virgl_cleanup_thread, NULL); /* completion already published */
        virgl_cleanup_started = false;
        virgl_cleanup_done = false;
    }
#endif
    return done ? 0 : -EBUSY;
}
