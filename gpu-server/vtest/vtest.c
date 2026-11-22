#define _GNU_SOURCE
#include "vtest.h"
#include "thread_profile.h"
#include "gpud_core.h"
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
#include <dlfcn.h>
#include "ps5log.h"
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
    bool backing_attached;
};
struct virgl_ref { struct virgl_ref *next; struct virgl_resource *resource; };
#endif
struct client {
    struct client *next;
    int fd;
    uint32_t ctx, resources, sync_count;       /* resources: live resources of this connection (own blobs + imports), bounded by LIMIT */
    uint64_t fence;
    char name[256];
    bool created, version;
    pthread_mutex_t mutex;
    struct sync syncs[LIMIT];
    struct pending *pending;
    struct waiting *waiting;
    struct owned *owned;                       /* guarded by c->mutex */
#ifdef PS5WL_GPUD
    uint32_t virgl_ctx, virgl_capset;
    struct util_hash_table *virgl_owned;
    struct virgl_ref *virgl_refs;
#endif
    unsigned pending_count, waiting_count;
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
#ifdef PS5WL_GPUD
/* One real vrend instance owns all virgl contexts; all GL/EGL calls are
 * serialized and each client detaches its context's references on close. */
static pthread_mutex_t virgl_lock = PTHREAD_MUTEX_INITIALIZER;
static struct util_hash_table *virgl_resources;
static uint32_t virgl_next_ctx = 1;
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
/* Stream TRANSFER3D needs a stable renderer iov for the entire resource lifetime,
 * not the temporary socket payload of VCMD_TRANSFER_PUT/GET. All access and
 * quota changes are serialized by virgl_lock. */
#define VIRGL_BACKING_LIMIT (256u * 1024u * 1024u)
#define VIRGL_STAGING_MAX (64u * 1024u * 1024u)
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
    struct pollfd pfd = {c->fd, POLLIN, 0};
    int ready;
    do { ready = poll(&pfd, 1, 3000); } while (ready < 0 && errno == EINTR);
    if (ready <= 0) return -1;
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
/* An idle guest connection has no timer to service: sleep until its socket
 * receives a command or closes. Fence completions call check_waits directly;
 * finite sync waits alone arm a poll timeout at their actual deadline. */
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
static void virgl_write_context_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t fence)
{
    (void)cookie;
    uint64_t retired_ns = virgl_now_ns();
    pthread_mutex_lock(&clients_lock);
    for (struct client *c = clients; c; c = c->next) {
        if (c->virgl_ctx != ctx) continue;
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
    pthread_mutex_lock(&virgl_lock);
    virgl_renderer_force_ctx_0();
}
static void virgl_end(void)
{
    vrend_winsys_make_context_current(NULL);
    pthread_mutex_unlock(&virgl_lock);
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
        virgl_caps[id - 1].reply = reply;
        virgl_caps[id - 1].words = 1 + bytes / sizeof(uint32_t);
        virgl_caps[id - 1].version = version;
        sync_trace("virgl capset cache id=%u version=%u bytes=%u ready", id, version, bytes);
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
    munmap(resource->staging.iov_base, resource->staging.iov_len);
    virgl_backing_bytes -= resource->staging.iov_len;
    resource->staging = (struct iovec){0};
    resource->backing_attached = false;
}

static struct virgl_resource *virgl_owned(struct client *c, uint32_t id)
{
    return c->virgl_owned ? util_hash_table_get(c->virgl_owned, virgl_key(id)) : NULL;
}
static void virgl_drop_ref(struct client *c, struct virgl_ref *ref)
{
    struct virgl_resource *resource = ref->resource;
    struct virgl_ref **at = &c->virgl_refs;
    while (*at != ref) at = &(*at)->next;
    *at = ref->next;
    util_hash_table_remove(c->virgl_owned, virgl_key(resource->id));
    virgl_renderer_ctx_detach_resource(c->virgl_ctx, resource->id);
    if (!--resource->references) {
        util_hash_table_remove(virgl_resources, virgl_key(resource->id));
        virgl_detach_backing(resource);
        virgl_renderer_resource_unref(resource->id);
        free(resource);
    }
    c->resources--;
    free(ref);
}
static int virgl_attach_ref(struct client *c, struct virgl_resource *resource)
{
    struct virgl_ref *ref = malloc(sizeof(*ref));
    if (!ref) return ENOMEM;
    ref->resource = resource;
    if (util_hash_table_set(c->virgl_owned, virgl_key(resource->id), resource) != PIPE_OK) {
        free(ref); return ENOMEM;
    }
    ref->next = c->virgl_refs;
    c->virgl_refs = ref;
    resource->references++;
    c->resources++;
    virgl_renderer_ctx_attach_resource(c->virgl_ctx, resource->id);
    return 0;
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
        c->resources >= LIMIT || !p[4] || !p[5] || !p[6] || !p[7])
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
    if (!c->virgl_ctx || !id || id >= 0x80000000u || c->resources >= LIMIT)
        return EINVAL;
    virgl_begin();
    struct virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(id));
    uint32_t rc = virgl_owned(c, id) ? EEXIST : res ? virgl_attach_ref(c, res) : ENOENT;
    virgl_end();
    return rc;
}

static uint32_t virgl_attach_backing(struct client *c, uint32_t id, uint64_t size)
{
    if (!c->virgl_ctx || !size || size > VIRGL_BACKING_LIMIT) return EINVAL;
    virgl_begin();
    struct virgl_resource *res = virgl_owned(c, id);
    uint32_t rc = !res ? ENOENT : res->backing_attached ? EEXIST :
                  virgl_backing_bytes > VIRGL_BACKING_LIMIT - size ? ENOMEM : 0;
    if (!rc) {
        void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (memory == MAP_FAILED) rc = ENOMEM;
        else {
            res->staging = (struct iovec){.iov_base = memory, .iov_len = size};
            rc = virgl_renderer_resource_attach_iov(id, &res->staging, 1);
            if (rc) {
                munmap(memory, size);
                res->staging = (struct iovec){0};
            } else {
                res->backing_attached = true;
                virgl_backing_bytes += size;
            }
        }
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

static bool virgl_staging_pull(struct client *c, uint32_t cmd, const uint32_t *p)
{
    if (!c->virgl_ctx) return false;
    const uint64_t offset = u64(p + 1);
    const uint32_t bytes = p[3];
    uint8_t *copy = NULL;
    virgl_begin();
    struct virgl_resource *res = virgl_owned(c, p[0]);
    uint32_t rc = !res || !res->backing_attached ? ENOENT :
                  bytes > VIRGL_STAGING_MAX || offset > res->staging.iov_len ||
                  bytes > res->staging.iov_len - offset ? EINVAL : 0;
    if (!rc && bytes) {
        copy = malloc(bytes); /* Snapshot outside the global GL lock: a slow guest cannot stall all contexts. */
        if (copy) memcpy(copy, (char *)res->staging.iov_base + offset, bytes);
        else rc = ENOMEM;
    }
    virgl_end();
    uint32_t h[3] = {1 + (!rc ? (bytes + 3u) / 4u : 0), cmd, rc};
    bool ok = output(c->fd, h, sizeof(h)) &&
              (rc || !bytes || output(c->fd, copy, bytes));
    free(copy);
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
#ifdef PS5WL_GPUD
static bool virgl_submit(struct client *c, uint32_t *p, uint32_t n)
{
    if (!c->virgl_ctx || !n || p[0] > (n - 1) / 8) return false;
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
        bool ok = !b[2] || !virgl_renderer_submit_cmd(&p[b[1]], c->virgl_ctx, b[2]);
        if (ok && b[4]) {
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
                ok = !virgl_renderer_context_create_fence(c->virgl_ctx, 0, 0, pending->fence);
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
        if (b[2] && !gpud_core_submit(c->ctx, &p[b[1]], b[2] * 4)) return false;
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
        if (!gpud_core_fence(c->ctx, 0, b[5], pending->fence)) return false;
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
#ifdef PS5WL_PS5
        ps5log("gpud vtest PROTOCOL_VERSION client=%s", c->name);
#endif
        return reply(c, cmd, p, 1);
    case VCMD_GET_PARAM:
        if (n != 1 || !c->version) return false;
        r[0] = p[0] == VCMD_PARAM_MAX_TIMELINE_COUNT || p[0] == GPUD_VCMD_PARAM_RESOURCE_IMPORT;
        r[1] = p[0] == VCMD_PARAM_MAX_TIMELINE_COUNT ? 64 : p[0] == GPUD_VCMD_PARAM_RESOURCE_IMPORT ? 1 : 0;
        return reply(c, cmd, r, 2);
    case VCMD_GET_CAPSET: {
        if (n != 2) return false;
#ifdef PS5WL_PS5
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
#ifdef PS5WL_PS5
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
        ps5log("gpud vtest GET_CAPSET end client=%s bytes=%zu ok=%u elapsed_ms=%llu",
               c->name, bytes, ok, (unsigned long long)(now_ms() - begin));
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
            virgl_end();
#ifdef PS5WL_PS5
            ps5log("gpud vtest CONTEXT_INIT ok fd=%d name=%s capset=%u ctx=%u",
                   c->fd, c->name, p[0], id);
#endif
            return true;
        }
#endif
        if (p[0] != 4) return false;
        c->ctx = gpud_core_context_create(c->name, retire, c);
#ifdef PS5WL_PS5
        ps5log("gpud vtest CONTEXT_INIT %s fd=%d name=%s capset=4 ctx=%u",
               c->ctx ? "ok" : "failed", c->fd, c->name, c->ctx);
#endif
        return c->ctx != 0;
    case VCMD_RESOURCE_CREATE_BLOB: {
        if (n != 6 || !c->ctx || p[0] != VCMD_BLOB_TYPE_HOST3D || c->resources >= LIMIT) return false;
        uint32_t id = gpud_core_new_resource_id(), map;      /* S1: unique across all connections */
        if (!id) return false;
        int fd = gpud_core_blob(c->ctx, id, u64(p+4), u64(p+2), p[1], &map);
        if (fd < 0) return false;
        c->resources++;
        owned_add(c, id, fd);
        bool ok = reply(c, cmd, &id, 1) && send_fd(c, fd);
        close(fd); return ok;
    }
    case GPUD_VCMD_RESOURCE_IMPORT: {
        if (n != 4 || !c->ctx || !c->version) return false;
        /* The descriptor message always follows: consume it before answering, whatever the verdict. */
        int fd = recv_fd(c);
        if (fd < 0) return false;                             /* the protocol is broken (no descriptor): disconnect */
        uint64_t size = u64(p+1);
        struct stat st;
        r[0] = EINVAL;
        if (p[0] && size && !p[3] && c->resources < LIMIT && !fstat(fd, &st) && (uint64_t)st.st_size >= size) {
            int identity = dup(fd);                           /* the core consumes fd; the identity of the object is recorded from this copy */
            r[0] = gpud_core_import(c->ctx, p[0], fd, (uint64_t)st.st_size);    /* the whole object: the importer maps what exists; the descriptor is consumed */
            fd = -1;
            if (!r[0]) { c->resources++; if (identity >= 0) owned_add(c, p[0], identity); }
            if (identity >= 0) close(identity);
        }
        if (fd >= 0) close(fd);
        return reply(c, cmd, r, 1);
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
            int rc = virgl_renderer_submit_cmd(p, c->virgl_ctx, n);
            virgl_end();
            return !rc;
        }
#endif
        return false;
    case VCMD_RESOURCE_UNREF:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) {
            if (n != 1 || !virgl_owned(c, p[0])) return false;
            virgl_begin();
            for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
                if (ref->resource->id == p[0]) {
                    virgl_drop_ref(c, ref);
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
    for (;;) {
        struct pollfd pfd = {c->fd, POLLIN, 0};
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        struct gpud_profile_stamp start = gpud_profile_now();
#endif
        int ready = poll(&pfd, 1, wait_timeout(c));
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
        if (!ready) continue;
        char *dst = header ? (char *)h : (char *)payload;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        start = gpud_profile_now();
#endif
        ssize_t size = recv(c->fd, dst + got, needed - got, 0);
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
        bool ok = command(c, h[1], payload, h[0]);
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
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#endif
    free(payload);
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    size_t backing_live = 0, backing_total = 0;
    virgl_begin();
    for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
        if (ref->resource->backing_attached)
            backing_live += ref->resource->staging.iov_len;
    backing_total = virgl_backing_bytes;
    virgl_end();
    unsigned pending_count, waiting_count;
    pthread_mutex_lock(&c->mutex);
    pending_count = c->pending_count;
    waiting_count = c->waiting_count;
    pthread_mutex_unlock(&c->mutex);
    ps5log("gpud vtest closing fd=%d name=%s ctx=%u virgl=%u capset=%u reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu backing_live=%zu backing_total=%zu backing_limit=%u resources=%u sync_slots=%u pending=%u waits=%u",
           c->fd, c->name, c->ctx, c->virgl_ctx, c->virgl_capset,
           close_reason, close_detail, last_cmd, last_words,
           (unsigned long long)commands, (unsigned long long)recv_bytes,
           backing_live, backing_total, VIRGL_BACKING_LIMIT, c->resources,
           c->sync_count - 1, pending_count, waiting_count);
#elif defined(PS5WL_PS5)
    ps5log("gpud vtest closing fd=%d name=%s ctx=%u reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu",
           c->fd, c->name, c->ctx, close_reason, close_detail, last_cmd,
           last_words, (unsigned long long)commands, (unsigned long long)recv_bytes);
#else
    fprintf(stderr, "gpud vtest closing fd=%d reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu\n",
            c->fd, close_reason, close_detail, last_cmd, last_words,
            (unsigned long long)commands, (unsigned long long)recv_bytes);
#endif
    if (c->ctx) gpud_core_context_destroy(c->ctx);
#ifdef PS5WL_GPUD
    if (c->virgl_ctx) {
        virgl_begin();
        while (c->virgl_refs) virgl_drop_ref(c, c->virgl_refs);
        virgl_renderer_context_destroy(c->virgl_ctx);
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
#ifdef PS5WL_PS5
        ps5log("gpud vtest accepted fd=%d", fd);
#endif
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        int flags = fcntl(fd, F_GETFL);
        if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        pthread_mutex_lock(&clients_lock);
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
        ps5log("gpud vtest admitted fd=%d peers=%u limit=%u",
               fd, peers + 1, MAX_CLIENTS);
#endif
        c->next = clients; clients = c;
        pthread_t thread;
        int error = pthread_create(&thread, NULL, client_main, c);
        if (error) {
#ifdef PS5WL_PS5
            ps5log("gpud vtest rejected fd=%d reason=thread-create rc=%d peers=%u",
                   fd, error, peers + 1);
#endif
            clients = c->next; close(fd); pthread_mutex_destroy(&c->mutex); free(c);
        } else pthread_detach(thread);
        pthread_mutex_unlock(&clients_lock);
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
static bool idle_mark_pending(const struct idle_mark *m)
{
    bool pending = false;
    pthread_mutex_lock(&clients_lock);
    for (struct client *c = clients; c; c = c->next) {
        if (c->ctx != m->ctx) continue;
        pthread_mutex_lock(&c->mutex);
        for (struct pending *p = c->pending; p; p = p->next)
            if (p->fence <= m->fence) { pending = true; break; }
        pthread_mutex_unlock(&c->mutex);
        break;
    }
    pthread_mutex_unlock(&clients_lock);
    return pending;
}
int ps5wl_gpud_wait_resource_idle(int fd, unsigned timeout_ms)
{
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) return -EBADF;
    struct idle_mark marks[64];
    unsigned count = 0;
    pthread_mutex_lock(&clients_lock);
    for (struct client *c = clients; c && count < 64; c = c->next) {
        pthread_mutex_lock(&c->mutex);
        for (struct owned *o = c->owned; o; o = o->next)
            if (o->dev == st.st_dev && o->ino == st.st_ino) { marks[count++] = (struct idle_mark){c->ctx, c->fence}; break; }
        pthread_mutex_unlock(&c->mutex);
    }
    pthread_mutex_unlock(&clients_lock);
    uint64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        bool pending = false;
        for (unsigned i = 0; i < count && !pending; i++) pending = idle_mark_pending(&marks[i]);
        if (!pending) return 0;
        if (now_ms() >= deadline) return -ETIMEDOUT;
        struct timespec nap = {0, 500000};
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
    accepting = true; return 0;
}
int gpud_vtest_shutdown(unsigned timeout_ms)
{
    if (accepting) {
        const char byte = 1;
        ssize_t n;
        do { n = write(listener_wake[1], &byte, 1); } while (n < 0 && errno == EINTR);
        /* EAGAIN means a prior wake byte is already pending. */
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return -errno;
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += timeout_ms / 1000;
        until.tv_nsec += (timeout_ms % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++; until.tv_nsec -= 1000000000L;
        }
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
