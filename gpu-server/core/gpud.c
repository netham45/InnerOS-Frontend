#define _GNU_SOURCE 1
#include "ps5wl_gpud.h"
#include "gpud_core.h"
#include "gpud_direct.h"
#include "gpud_limits.h"
#include "ps5_balloon_heap.h"
#include "ps5_balloon_policy.h"
#include "gpud_shm.h"
#include "ps5wl_vulkan.h"
#include "ps5wl_render_server.h"
#include "venus_metrics.h"
#include "render_stop_wait.h"
#include <inttypes.h>
#include <stdatomic.h>
#include "../vtest/vtest.h"
#include "../vtest/gpud_dispatch_trace.h"
#include "../render/render.h"
#include <stdarg.h>
#include <stdbool.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include "vkr_renderer.h"
#include "virglrenderer.h"
#include "render_protocol.h"
#include "util/anon_file.h"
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
/* The compositor watchdog owns SIGUSR2 and writes register/stack samples to the flight log. */
extern int ps5_safety_sample_thread(pthread_t thread) __attribute__((weak));
extern void ps5_safety_grace(unsigned ms) __attribute__((weak));
int sceKernelAvailableFlexibleMemorySize(size_t *available);
#endif

#if PS5WL_PF
void virgl_pf_set_sink(ps5pf_rec_fn sink);
#endif

/* Only the stock render control socket needs process-wide request/reply framing. */
static pthread_mutex_t control_lock = PTHREAD_MUTEX_INITIALIZER;
/* Watchdog snapshot of the control-channel owner. Never held across I/O. */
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
static void control_acquire(const char *what)
{
    GPUD_PF_LOCK(&control_lock, GPUD_LOCK_CONTROL, 0);
    const uint64_t now = core_now_ms();
    pthread_mutex_lock(&lock_owner_mu);
    lock_owner_thread = pthread_self();
    lock_owner_since_ms = now;
    lock_owner_what = what;
    lock_owned = true;
    pthread_mutex_unlock(&lock_owner_mu);
}
static void control_release(void)
{
    pthread_mutex_lock(&lock_owner_mu);
    lock_owned = false;
    pthread_mutex_unlock(&lock_owner_mu);
    GPUD_PF_UNLOCK(&control_lock, GPUD_LOCK_CONTROL);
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

/* Venus (capset 4) is the stock vkr served by the stock virglrenderer render server (server/render_server.c, thread workers) inside this
 * process.  This file is its client: one SOCK_SEQPACKET control connection, one SOCK_SEQPACKET socket per Venus context, a timeline
 * SHM per context whose u32 per ring the server advances when a fence signals, and a socket pair whose write end the server writes
 * to whenever a timeline moved.  The vtest layer above keeps its gpud_core_* interface. */
#define RING_COUNT 64u
struct resource {
    uint32_t id;
    bool direct;
    uint64_t backing_bytes; /* zero for an imported alias */
    int scanout_fd; /* independent fd pin: survives core's unref until last image */
    uint64_t serial;
    void *linear_map_hold;
    struct resource *next;
};
struct fence {
    uint32_t ring, seqno;
    uint64_t id;
    uint64_t enq_ns; /* venus_mono_ns() when queued: the oldest-fence age in gpud_core_fe_stats */
    struct fence *next;
#if PS5WL_PF
    uint64_t pf_enqueued;
#endif
};
struct context {
    uint32_t id;
    int sock, wake_r, stop_w, stop_r;
#if PS5WL_PF
    uint64_t pf_send_ordinal; /* Serialized by io_lock after INIT. */
#endif
    pthread_mutex_t io_lock; /* This context's protocol stream and resource list. */
    pthread_mutex_t fence_lock; /* Timeline queue and callback registration. */
    pthread_mutex_t retire_lock; /* One retiring thread at a time: fences retire in list order whether the fence thread or a queue's sync thread runs them. */
    atomic_uint *timeline;
    uint32_t next_seqno[RING_COUNT];
    struct fence *fences, **fences_tail;
    struct resource *resources;
    atomic_uint users; /* Registry pins, independent of the fence thread's join. */
    pthread_t thread;
#ifndef PS5WL_PS5
    int test_retire_gate;
#endif
    atomic_bool lost;
    atomic_bool closing;
    bool direct;
    gpud_retire_fn retire;
    gpud_context_lost_fn on_lost;
    void *opaque;
    struct context *next;
};
/* Namespace, context admission and lookup pins only. Never wait for context
 * I/O, callbacks or native teardown while holding the registry mutex. */
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static struct context *contexts;
static uint32_t next_id = 1;
static atomic_uint_fast32_t next_resource = 0x80000000u; /* Venus host blobs stay above virgl's guest-owned low-half IDs. */
static atomic_uint_fast64_t next_blob_serial = 1;
static unsigned context_count, max_contexts;
#ifdef PS5WL_PS5
#define GPUD_DEFAULT_CONTEXTS 64
#else
#define GPUD_DEFAULT_CONTEXTS 32
#endif
static bool started;
static bool renderer_fini_done;
static atomic_bool stopping, wedged;
static int control_fd = -1;
static pthread_t server_thread;
static bool server_running;
static pthread_mutex_t server_done_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t server_done_cond = PTHREAD_COND_INITIALIZER;
static bool server_done;
static atomic_bool first_blob, first_fence;
/* FN1 ledger (fe: fences / fe: venus lines): relaxed counters only, read by the watchdog through gpud_core_fe_stats. */
static atomic_uint_fast64_t fe_fence_enq, fe_lost_ctx;
static atomic_uint fe_fence_live, fe_res_live, fe_blob_infl;
static void fe_mark_lost(struct context *c)
{
    if (!atomic_exchange(&c->lost, true)) atomic_fetch_add_explicit(&fe_lost_ctx, 1, memory_order_relaxed);
}
static bool (*direct_available)(void);
static uint64_t (*direct_register)(void *, uint64_t);
static bool (*direct_release)(uint64_t);
static uint64_t (*balloon_lent_bytes)(void);
static void (*balloon_reap_orphans)(void);
static void (*balloon_reap_queue)(void);
static int (*balloon_ctl_fn)(unsigned, void *);
static uint64_t (*balloon_take_starved)(void);
static uint64_t (*balloon_starved_pending)(void);   /* optional: Mesa 0132; NULL leaves the policy on its 250 ms tick */
static uint64_t (*direct_free_total)(int *);
static pthread_t balloon_policy_thread;
static bool balloon_policy_running;
static atomic_bool balloon_policy_stop;
static void balloon_policy_halt(void);
static void *(*direct_export)(uint64_t, uint64_t, uint64_t (*)(void *, uint64_t),
                             bool (*)(uint64_t), uint64_t *);
static void (*direct_drop)(void *);
static unsigned (*direct_reap)(void);
static bool (*direct_fits)(uint64_t);
static atomic_uint_fast64_t venus_backing[2], direct_refusals;
static void *(*shared_map_retain)(int, uint64_t, const void **);
static void (*shared_map_release)(void *);
#ifdef PS5WL_PS5
static bool (*shared_map_charge)(int, uint64_t, void (*)(uint64_t));
#endif
static bool venus_linear_enabled;

void *gpud_shared_map_retain(int fd, uint64_t size, const void **address)
{
    return venus_linear_enabled && shared_map_retain ?
        shared_map_retain(fd, size, address) : NULL;
}

void gpud_shared_map_release(void *hold)
{
    shared_map_release(hold);
}

bool gpud_venus_linear_enabled(void)
{
    return venus_linear_enabled;
}

bool gpud_direct_available(void)
{
    return direct_export && direct_drop && direct_reap && direct_register && direct_release &&
           direct_available && direct_available();
}

/* RADV's ps5wl_radv_direct_fits: the direct pool has one aligned extent that holds the allocation, or the guest's balloon has a run of consecutive lent-able
 * groups that long (Mesa 0126: one contiguous range, which the core registers and pins for the blob).  vkr routes a host-visible allocation direct only when it
 * does (a direct BO neither can place falls to the flexible spill, and the blob export refuses that).  No query (older RADV, FreeBSD qualification): yes, as
 * before. */
bool gpud_direct_fits(uint64_t size)
{
    return !direct_fits || direct_fits(gpud_blob_fd_span(size));
}

void *gpud_direct_export(uint64_t memory, uint64_t size, uint64_t *handle)
{
    void *hold = direct_export(memory, size, direct_register, direct_release, handle);
    if (!hold)
        atomic_fetch_add_explicit(&direct_refusals, 1, memory_order_relaxed);
    return hold;
}

void gpud_direct_drop(void *hold)
{
    direct_drop(hold);
}

static void drop_resource(struct resource *res)
{
    if (!res) return;
    atomic_fetch_sub_explicit(&fe_res_live, 1, memory_order_relaxed);
    if (res->backing_bytes)
        atomic_fetch_sub_explicit(&venus_backing[res->direct], res->backing_bytes, memory_order_relaxed);
    if (res->linear_map_hold) {
        gpud_shared_map_release(res->linear_map_hold);
    }
    if (res->scanout_fd >= 0) {
        close(res->scanout_fd);
    }
    free(res);
}
static void logger(enum virgl_log_level_flags level, const char *message, void *opaque);
bool gpud_is_wedged(void) { return atomic_load(&wedged); }
uint32_t gpud_core_new_resource_id(void)
{
    uint_fast32_t id = atomic_fetch_add(&next_resource, 1);
    return id >= 0x80000000u && id <= UINT32_MAX ? (uint32_t)id : 0;
}
void gpud_note(const char *format, ...)
{
    char message[256];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
#ifdef PS5WL_PS5
    ps5log("gpud %s", message);
#else
    fprintf(stderr, "gpud %s\n", message);
#endif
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

/* ---- the render-protocol socket ---- */
static bool sock_send(int fd, const void *data, size_t size, const int *fds, unsigned count)
{
    struct iovec iov = { .iov_base = (void *)data, .iov_len = size };
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int) * 2)]; } control;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (count) {
        memset(&control, 0, sizeof(control));
        msg.msg_control = control.bytes;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * count);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * count);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * count);
    }
    ssize_t n;
    do { n = sendmsg(fd, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)size;
}
/* One record with at most one descriptor (CLOEXEC set by hand: the flags of recvmsg are ignored on the PS5). */
static bool sock_recv(int fd, void *data, size_t size, int *out_fd)
{
    struct iovec iov = { .iov_base = data, .iov_len = size };
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int) * 4)]; } control;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.bytes, .msg_controllen = sizeof(control) };
    ssize_t n;
    *out_fd = -1;
    do { n = recvmsg(fd, &msg, 0); } while (n < 0 && errno == EINTR);
    bool ok = n == (ssize_t)size && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int *got = (const int *)CMSG_DATA(c);
        for (size_t i = 0; i < count; i++) {
            if (*out_fd < 0 && ok) {
                *out_fd = got[i];
                fcntl(got[i], F_SETFD, FD_CLOEXEC);
            } else {
                close(got[i]);
            }
        }
    }
    return ok;
}

#if PS5WL_PF
static bool context_send(struct context *c, const void *data, size_t size,
                         uint32_t op, const int *fds, unsigned count,
                         const void *tail, size_t tail_bytes)
{
    GPUD_PF_START(at);
    const bool sent = sock_send(c->sock, data, size, fds, count);
    if (sent) ++c->pf_send_ordinal;
    const bool ok = sent && (!tail_bytes || sock_send(c->sock, tail, tail_bytes, NULL, 0));
    if (sent && at) {
        GPUD_PF_END(GPUD_CONTEXT_SEND, at, c->id, op, c->pf_send_ordinal);
        const uint64_t request = gpud_pf_request();
        if (request)
            GPUD_PF_MARK(GPUD_CONTEXT_LINK, at, c->id, c->pf_send_ordinal, request);
    }
    return ok;
}
#define CONTEXT_SEND(c, req, fds, count) \
    context_send(c, &(req), sizeof(req), (req).header.op, fds, count, NULL, 0)
#define CONTEXT_SUBMIT(c, req, tail, tail_bytes) \
    context_send(c, &(req), sizeof(req), (req).header.op, NULL, 0, tail, tail_bytes)
#else
#define CONTEXT_SEND(c, req, fds, count) sock_send((c)->sock, &(req), sizeof(req), fds, count)
#define CONTEXT_SUBMIT(c, req, tail, tail_bytes) \
    (CONTEXT_SEND(c, req, NULL, 0) && (!(tail_bytes) || sock_send((c)->sock, tail, tail_bytes, NULL, 0)))
#endif

size_t gpud_core_capset(void *data) { return vkr_get_capset(data, 0); }

/* ---- fence retirement: one thread per context ---- */
static void retire_one(struct context *c, struct fence *f)
{
#ifndef PS5WL_PS5
    if (c->test_retire_gate >= 0) {
        struct pollfd wait[] = { { c->test_retire_gate, POLLIN, 0 }, { c->stop_r, POLLIN, 0 } };
        int ready;
        do { ready = poll(wait, 2, -1); } while (ready < 0 && errno == EINTR);
        c->test_retire_gate = -1; /* the inherited fixture FD is owned by the test */
        if (ready < 0 || wait[1].revents) return;
    }
#endif
    GPUD_PF_LOCK(&c->fence_lock, GPUD_LOCK_FENCE, c->id);
    gpud_retire_fn fn = c->retire;
    void *opaque = c->opaque;
    GPUD_PF_UNLOCK(&c->fence_lock, GPUD_LOCK_FENCE);
    if (fn) {
        GPUD_PF_START(at);
        fn(opaque, f->ring, f->id);
        GPUD_PF_END(GPUD_FENCE_RETIRE, at, c->id, gpud_pf_pair(f->ring, f->seqno), f->id);
#if PS5WL_PF
        if (f->pf_enqueued && !gpud_pf_same_window(f->pf_enqueued, at))
            GPUD_PF_END(GPUD_FENCE_LATENCY, f->pf_enqueued, c->id,
                        gpud_pf_pair(f->ring, f->seqno), f->id);
#endif
    }
}
/* A closed render socket isn't proof that any unreported point executed. */
static void retire_ready(struct context *c)
{
    pthread_mutex_lock(&c->retire_lock);
    for (;;) {
        struct fence *f, **p;
        GPUD_PF_LOCK(&c->fence_lock, GPUD_LOCK_FENCE, c->id);
        for (p = &c->fences; (f = *p); p = &f->next) {
            if ((uint32_t)(atomic_load(&c->timeline[f->ring]) - f->seqno) < INT32_MAX) {
                *p = f->next;
                if (!f->next) c->fences_tail = p;
                break;
            }
        }
        GPUD_PF_UNLOCK(&c->fence_lock, GPUD_LOCK_FENCE);
        if (!f) break;
        retire_one(c, f);
        atomic_fetch_sub_explicit(&fe_fence_live, 1, memory_order_relaxed);
        free(f);
    }
    pthread_mutex_unlock(&c->retire_lock);
}
/* server/render_context.c: see render_context_retire_hook_fn. */
void render_context_set_retire_hook(bool (*fn)(uint32_t ctx_id));
/* Called by the render server on a queue's sync thread right after it advanced a timeline: retire what is ready on this thread instead of waking
 * the context's fence thread through the wake socket. The context is only pinned (users), never io_lock'd: the server's main thread can be
 * blocked on the sync thread while a vtest thread holds io_lock sending to that main thread. context_destroy unlinks the context first and then
 * drains the pins, so a context found here stays valid until released. False leaves the wake to the socket (unknown/closing context, test gate). */
static bool core_retire_hook(uint32_t id)
{
    pthread_mutex_lock(&registry_lock);
    struct context *c = contexts;
    while (c && c->id != id) c = c->next;
    if (c) atomic_fetch_add_explicit(&c->users, 1, memory_order_relaxed);
    pthread_mutex_unlock(&registry_lock);
    if (!c) return false;
    bool handled = false;
#ifndef PS5WL_PS5
    if (c->test_retire_gate >= 0) goto out;
#endif
    if (!atomic_load(&c->closing)) {
        retire_ready(c);
        handled = true;
    }
#ifndef PS5WL_PS5
out:
#endif
    atomic_fetch_sub_explicit(&c->users, 1, memory_order_release);
    return handled;
}
static void *fence_thread(void *arg)
{
    struct context *c = arg;
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    for (;;) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("fence-watcher");
#endif
        /* The context socket carries CREATE_RESOURCE replies (read by gpud_core_blob): watch it for hang-up only, never read it here. */
        struct pollfd fds[3] = { { c->wake_r, POLLIN, 0 }, { c->sock, 0, 0 }, { c->stop_r, POLLIN, 0 } };
        int rc = poll(fds, 3, -1);
        if (rc < 0 && errno == EINTR) continue;
        if (rc >= 0 && fds[2].revents) return NULL;
        if (rc < 0) break;
        GPUD_PF_START(wake);
#if PS5WL_PF
        const uint64_t cpu_start = wake ? venus_thread_cpu_ns() : 0;
        uint64_t drained = 0;
#endif
        if (fds[0].revents & POLLIN) {
            char drain[64];
#if PS5WL_PF
            ssize_t n;
            while ((n = read(c->wake_r, drain, sizeof(drain))) > 0) drained += n;
#else
            while (read(c->wake_r, drain, sizeof(drain)) > 0) {}
#endif
        }
        GPUD_PF_END(GPUD_FENCE_WAKE, wake, c->id,
                    gpud_pf_pair(fds[0].revents, fds[1].revents), drained);
        retire_ready(c);
#if PS5WL_PF
        if (cpu_start) {
            const uint64_t end = ps5pf_now_ns();
            if (gpud_pf_same_window(wake, end)) {
                const uint64_t cpu_end = venus_thread_cpu_ns();
                if (cpu_end >= cpu_start)
                    ps5pf_rec(GPUD_FENCE_CPU, gpud_pf_current_tid(), wake, end, c->id, cpu_start, cpu_end);
            }
        }
#endif
        if (fds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) break;
    }
    if (!atomic_load(&stopping) && !atomic_load(&c->closing))
        gpud_note("venus context %u lost: render socket or fence watch closed", c->id);
    pthread_mutex_lock(&c->fence_lock);
    fe_mark_lost(c);
    gpud_context_lost_fn fn = c->on_lost;
    void *opaque = c->opaque;
    pthread_mutex_unlock(&c->fence_lock);
    if (fn) fn(opaque);
    return NULL;
}

/* ---- server ---- */
static void *server_main(void *arg)
{
    const int fd = (int)(intptr_t)arg;
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    const bool ok = ps5wl_render_server_run(fd);
    gpud_note("venus render server ended ok=%d", ok);
    pthread_mutex_lock(&server_done_lock);
    server_done = true;
    pthread_cond_signal(&server_done_cond);
    pthread_mutex_unlock(&server_done_lock);
    return NULL;
}
static bool render_server_start(void)
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) { gpud_note("venus render server: socketpair failed errno=%d", errno); return false; }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    pthread_mutex_lock(&server_done_lock);
    server_done = false;
    pthread_mutex_unlock(&server_done_lock);
    render_context_set_retire_hook(core_retire_hook);
    if (pthread_create(&server_thread, NULL, server_main, (void *)(intptr_t)pair[1])) {
        close(pair[0]); close(pair[1]);
        gpud_note("venus render server: thread create failed");
        return false;
    }
    server_running = true;
    control_fd = pair[0];
    const struct render_client_op_init_request init = {
        .header.op = RENDER_CLIENT_OP_INIT,
        .flags = VIRGL_RENDERER_VENUS | VIRGL_RENDERER_NO_VIRGL,
    };
    if (!sock_send(control_fd, &init, sizeof(init), NULL, 0)) {
        gpud_note("venus render server: INIT failed");
        return false;
    }
    gpud_note("venus render server started (stock render_server_main on a thread, worker=thread)");
    return true;
}

/* DESTROY has no reply. A failing create that already received a context FD
 * still owes the server removal of its context ID. */
static void render_context_remove(uint32_t id)
{
    const struct render_client_op_destroy_context_request req = {
        .header.op = RENDER_CLIENT_OP_DESTROY_CONTEXT, .ctx_id = id,
    };
    control_acquire("destroy_context_control");
    if (control_fd >= 0 && !sock_send(control_fd, &req, sizeof(req), NULL, 0))
        shutdown(control_fd, SHUT_RDWR);
    control_release();
}

/* A context finalization can take longer than the shared GPUD drain budget.
 * Only the stock server's completed thread join proves its workers and Vulkan
 * devices are gone; a timeout must retain every backing and permit retry. */
static int render_server_stop(unsigned shared_ms)
{
    control_acquire("close_control");
    if (control_fd >= 0) {
        shutdown(control_fd, SHUT_RDWR);
        close(control_fd);
        control_fd = -1;
    }
    control_release();
    if (!server_running) return 0;
    bool shared_expired;
    int result = render_stop_wait(&server_done_lock, &server_done_cond, &server_done,
                                  ps5wl_render_worker_finished_count, shared_ms, 30000,
#ifdef PS5WL_PS5
                                  ps5_safety_grace,
#else
                                  NULL,
#endif
                                  &shared_expired);
    if (result) {
        gpud_note("venus render server made no context-finalization progress for 30000 ms; retaining native GPU resources");
#ifdef PS5WL_PS5
        if (ps5_safety_sample_thread) {
            int rc = ps5_safety_sample_thread(server_thread);
            gpud_note("venus render server outer stack sample rc=%d", rc);
        }
#endif
        return -EBUSY;
    }
    if (shared_expired)
        gpud_note("venus render server exceeded shared %u ms budget but completed all context finalizations", shared_ms);
    pthread_join(server_thread, NULL);
    server_running = false;
    return 0;
}

uint32_t gpud_core_context_create(const char *name, gpud_retire_fn fn,
                                  gpud_context_lost_fn lost, void *opaque, bool direct)
{
    struct context *c = calloc(1, sizeof(*c));
    if (!c || !fn || atomic_load(&stopping)) { free(c); return 0; }
    if (pthread_mutex_init(&c->io_lock, NULL)) { free(c); return 0; }
    if (pthread_mutex_init(&c->fence_lock, NULL)) {
        pthread_mutex_destroy(&c->io_lock);
        free(c);
        return 0;
    }
    if (pthread_mutex_init(&c->retire_lock, NULL)) {
        pthread_mutex_destroy(&c->fence_lock);
        pthread_mutex_destroy(&c->io_lock);
        free(c);
        return 0;
    }
    atomic_init(&c->users, 0);
    atomic_init(&c->lost, false);
    atomic_init(&c->closing, false);
    c->sock = c->wake_r = c->stop_w = c->stop_r = -1;
    c->direct = direct;
#ifndef PS5WL_PS5
    c->test_retire_gate = -1;
    const char *test_gate = getenv("GPUD_HOST_TEST_VENUS_RETIRE_GATE");
    if (test_gate && !strcmp(name, "idle-test-producer")) c->test_retire_gate = atoi(test_gate);
#endif
    int wake[2] = { -1, -1 }, stop[2] = { -1, -1 }, shm = -1, ctx_fd = -1;
    bool watcher_started = false;
    pthread_mutex_lock(&registry_lock);
    if (started && !atomic_load(&stopping) && context_count < max_contexts && next_id) {
        c->id = next_id++;
        context_count++;
    }
    pthread_mutex_unlock(&registry_lock);
    if (!c->id) goto fail;
    struct render_client_op_create_context_request req = { .header.op = RENDER_CLIENT_OP_CREATE_CONTEXT, .ctx_id = c->id };
    strncpy(req.ctx_name, name, sizeof(req.ctx_name) - 1);
    struct render_client_op_create_context_reply reply;
    control_acquire("create_context_control");
    bool received = control_fd >= 0 &&
        sock_send(control_fd, &req, sizeof(req), NULL, 0) &&
        sock_recv(control_fd, &reply, sizeof(reply), &ctx_fd);
    if (!received && control_fd >= 0) shutdown(control_fd, SHUT_RDWR);
    control_release();
    if (!received || !reply.ok || ctx_fd < 0) {
        gpud_note("venus context create refused by the render server name=%.31s", name);
        goto fail;
    }
    c->sock = ctx_fd; ctx_fd = -1;
    const size_t timeline_bytes = sizeof(atomic_uint) * RING_COUNT;
    shm = os_create_anonymous_file(timeline_bytes, "venus-timeline");
    if (shm < 0) goto fail;
    void *map = mmap(NULL, timeline_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
    if (map == MAP_FAILED) goto fail;
    c->timeline = map;
    for (unsigned i = 0; i < RING_COUNT; i++) atomic_init(&c->timeline[i], 0);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, wake) || socketpair(AF_UNIX, SOCK_STREAM, 0, stop)) goto fail;
    fcntl(wake[0], F_SETFL, O_NONBLOCK); fcntl(wake[1], F_SETFL, O_NONBLOCK);
    fcntl(wake[0], F_SETFD, FD_CLOEXEC); fcntl(wake[1], F_SETFD, FD_CLOEXEC);
    fcntl(stop[0], F_SETFD, FD_CLOEXEC); fcntl(stop[1], F_SETFD, FD_CLOEXEC);
    c->wake_r = wake[0]; c->stop_r = stop[0]; c->stop_w = stop[1];
    wake[0] = stop[0] = stop[1] = -1;
    const struct render_context_op_init_request init = {
        .header.op = RENDER_CONTEXT_OP_INIT, .flags = 4 | (direct ? GPUD_DIRECT_CONTEXT_FLAG : 0),
        .shmem_size = timeline_bytes,
    };
    const int init_fds[2] = { shm, wake[1] };
    if (!CONTEXT_SEND(c, init, init_fds, 2)) goto fail;
    close(shm); shm = -1;
    close(wake[1]); wake[1] = -1;                       /* the server holds the write end */
    c->retire = fn;
    c->on_lost = lost;
    c->opaque = opaque;
    c->fences_tail = &c->fences;
    if (ps5wl_thread_create(&c->thread, fence_thread, c)) { c->retire = NULL; goto fail; }
    watcher_started = true;
    pthread_mutex_lock(&registry_lock);
    if (atomic_load(&stopping)) {
        pthread_mutex_unlock(&registry_lock);
        goto fail;
    }
    c->next = contexts;
    contexts = c;
    unsigned count = context_count;
    uint32_t id = c->id;
    pthread_mutex_unlock(&registry_lock);
    gpud_note("venus context created id=%u name=%.160s contexts=%u", id, name, count);
    return id;
fail:
    if (watcher_started) {
        pthread_mutex_lock(&c->fence_lock);
        c->retire = NULL;
        c->on_lost = NULL;
        pthread_mutex_unlock(&c->fence_lock);
        shutdown(c->sock, SHUT_RDWR);
        ssize_t n;
        do { n = write(c->stop_w, "x", 1); } while (n < 0 && errno == EINTR);
        ps5wl_thread_join(c->thread, NULL);
    }
    if (c->sock >= 0) {
        close(c->sock);
        render_context_remove(c->id);
    }
    if (c->timeline) munmap((void *)c->timeline, sizeof(atomic_uint) * RING_COUNT);
    if (c->wake_r >= 0) close(c->wake_r);
    if (c->stop_r >= 0) close(c->stop_r);
    if (c->stop_w >= 0) close(c->stop_w);
    for (int i = 0; i < 2; i++) { if (wake[i] >= 0) close(wake[i]); if (stop[i] >= 0) close(stop[i]); }
    if (shm >= 0) close(shm);
    if (ctx_fd >= 0) close(ctx_fd);
    if (c->id) {
        pthread_mutex_lock(&registry_lock);
        context_count--;
        pthread_mutex_unlock(&registry_lock);
    }
    pthread_mutex_destroy(&c->retire_lock);
    pthread_mutex_destroy(&c->fence_lock);
    pthread_mutex_destroy(&c->io_lock);
    free(c);
    return 0;
}
void gpud_core_context_destroy(uint32_t id)
{
    pthread_mutex_lock(&registry_lock);
    struct context **p = &contexts;
    while (*p && (*p)->id != id) p = &(*p)->next;
    struct context *c = *p;
    if (!c) { pthread_mutex_unlock(&registry_lock); return; }
    *p = c->next;
    atomic_store(&c->closing, true);
    pthread_mutex_unlock(&registry_lock);

    pthread_mutex_lock(&c->fence_lock);
    c->retire = NULL;
    c->on_lost = NULL;
    pthread_mutex_unlock(&c->fence_lock);
    /* Cancel blocked I/O on the detached generation, then drain its pins and
     * callback owner. A callback that already took a snapshot finishes at join. */
    shutdown(c->sock, SHUT_RDWR);
    ssize_t n;
    do { n = write(c->stop_w, "x", 1); } while (n < 0 && errno == EINTR);
    const struct timespec pin_nap = {0, 500000};
    while (atomic_load_explicit(&c->users, memory_order_acquire))
        nanosleep(&pin_nap, NULL);
    ps5wl_thread_join(c->thread, NULL);
    render_context_remove(id);
    unsigned resources = 0;
    while (c->resources) { struct resource *r = c->resources; c->resources = r->next; drop_resource(r); resources++; }
    while (c->fences) { struct fence *f = c->fences; c->fences = f->next; atomic_fetch_sub_explicit(&fe_fence_live, 1, memory_order_relaxed); free(f); }
    close(c->sock); close(c->wake_r); close(c->stop_r); close(c->stop_w);
    munmap((void *)c->timeline, sizeof(atomic_uint) * RING_COUNT);
    pthread_mutex_destroy(&c->retire_lock);
    pthread_mutex_destroy(&c->fence_lock);
    pthread_mutex_destroy(&c->io_lock);
    free(c);
    pthread_mutex_lock(&registry_lock);
    unsigned count = --context_count;
    pthread_mutex_unlock(&registry_lock);
    gpud_note("venus context destroyed id=%u resources_released=%u contexts=%u", id, resources, count);
    venus_blob_flush(VENUS_BLOB_CORE, id);
}
/* Pin before taking the socket lane. No lock nesting between it and lookup. */
static struct context *context_acquire(uint32_t id)
{
    GPUD_PF_LOCK(&registry_lock, GPUD_LOCK_REGISTRY, id);
    struct context *c = contexts;
    while (c && c->id != id) c = c->next;
    if (c) atomic_fetch_add_explicit(&c->users, 1, memory_order_relaxed);
    GPUD_PF_UNLOCK(&registry_lock, GPUD_LOCK_REGISTRY);
    if (c) GPUD_PF_LOCK(&c->io_lock, GPUD_LOCK_IO, id);
    return c;
}

static void context_release(struct context *c)
{
    if (!c) return;
    GPUD_PF_UNLOCK(&c->io_lock, GPUD_LOCK_IO);
    atomic_fetch_sub_explicit(&c->users, 1, memory_order_release);
}

static bool context_live(struct context *c)
{
    return c && !atomic_load(&c->closing) && !atomic_load(&c->lost);
}

static void context_disconnect(struct context *c)
{
    fe_mark_lost(c);
    shutdown(c->sock, SHUT_RDWR);
}
bool gpud_core_submit(uint32_t ctx, void *data, uint32_t size)
{
    if (atomic_load(&stopping) || !size) return false;
    struct context *c = context_acquire(ctx);
    bool ok = context_live(c);
    if (ok) {
        struct render_context_op_submit_cmd_request req = { .header.op = RENDER_CONTEXT_OP_SUBMIT_CMD, .size = size };
        const size_t inlined = size < sizeof(req.cmd) ? size : sizeof(req.cmd);
        memcpy(req.cmd, data, inlined);
        ok = CONTEXT_SUBMIT(c, req, (const char *)data + inlined, size - inlined);
        if (!ok) context_disconnect(c);
    }
    context_release(c);
    return ok;
}
bool gpud_core_fence(uint32_t ctx, uint32_t flags, uint32_t ring, uint64_t fence)
{
    if (atomic_load(&stopping) || ring >= RING_COUNT || (flags & ~1u)) return false;
    struct context *c = context_acquire(ctx);
    bool ok = false;
    if (context_live(c)) {
        struct fence *f = malloc(sizeof(*f));
        if (f) {
            f->ring = ring; f->seqno = ++c->next_seqno[ring]; f->id = fence; f->next = NULL; f->enq_ns = venus_mono_ns();
            const struct render_context_op_submit_fence_request req = {
                .header.op = RENDER_CONTEXT_OP_SUBMIT_FENCE, .flags = flags, .ring_index = ring, .seqno = f->seqno,
            };
            GPUD_PF_START(at);
#if PS5WL_PF
            f->pf_enqueued = at;
#endif
            GPUD_PF_LOCK(&c->fence_lock, GPUD_LOCK_FENCE, ctx);
            bool queued = context_live(c);
            if (queued) {
                *c->fences_tail = f; c->fences_tail = &f->next;
                atomic_fetch_add_explicit(&fe_fence_live, 1, memory_order_relaxed);
                atomic_fetch_add_explicit(&fe_fence_enq, 1, memory_order_relaxed);
            }
            GPUD_PF_UNLOCK(&c->fence_lock, GPUD_LOCK_FENCE);
            if (!queued) {
                free(f);
            } else {
                ok = CONTEXT_SEND(c, req, NULL, 0);
                GPUD_PF_END(GPUD_FENCE_SEND, at, ctx, gpud_pf_pair(ring, req.seqno), fence);
                if (!ok) context_disconnect(c);
                else if (!atomic_exchange(&first_fence, true))
                    gpud_note("venus first fence ctx=%u ring=%u", ctx, ring);
            }
        }
    }
    context_release(c);
    return ok;
}
/* Watchdog read of the FN1 ledger. Never blocks: the registry and each context's fence lock are only try-locked, and a busy one is counted in
 * `busy` and left out of the oldest-fence scan. Contexts are pinned (users) like context_acquire, so context_destroy waits for the scan. */
void gpud_core_fe_stats(struct gpud_core_fe_stats *out)
{
    *out = (struct gpud_core_fe_stats){
        .fences_live = atomic_load_explicit(&fe_fence_live, memory_order_relaxed),
        .fences_enq = atomic_load_explicit(&fe_fence_enq, memory_order_relaxed),
        .lost_ctx = atomic_load_explicit(&fe_lost_ctx, memory_order_relaxed),
        .res_live = atomic_load_explicit(&fe_res_live, memory_order_relaxed),
        .blob_infl = atomic_load_explicit(&fe_blob_infl, memory_order_relaxed),
    };
    struct context *pins[GPUD_FE_PINS];
    unsigned n = 0;
    if (pthread_mutex_trylock(&registry_lock)) { out->busy++; return; }
    out->contexts = context_count;
    for (struct context *c = contexts; c && n < GPUD_FE_PINS; c = c->next) {
        atomic_fetch_add_explicit(&c->users, 1, memory_order_relaxed);
        pins[n++] = c;
    }
    pthread_mutex_unlock(&registry_lock);
    const uint64_t now = venus_mono_ns();
    for (unsigned i = 0; i < n; i++) {
        struct context *c = pins[i];
        if (pthread_mutex_trylock(&c->fence_lock)) {
            out->busy++;
        } else {
            if (c->fences && now > c->fences->enq_ns && now - c->fences->enq_ns >= out->oldest_fence_ns) {
                out->oldest_fence_ns = now - c->fences->enq_ns;
                out->oldest_ctx = c->id;
            }
            pthread_mutex_unlock(&c->fence_lock);
        }
        atomic_fetch_sub_explicit(&c->users, 1, memory_order_release);
    }
}
/* Flexible (SHM/anonymous) bytes this process can still map; Venus host-visible blobs are RADV SHM mappings charged to it. */
static long long flexible_available(void)
{
#ifdef PS5WL_PS5
    size_t available = 0;
    return sceKernelAvailableFlexibleMemorySize(&available) == 0 ? (long long)available : -1;
#else
    return -1;
#endif
}

/* Flexible memory left untouched by exportable images. Game start leaves ~100 MB free for minutes while five 32 MiB 4K images are live;
 * a 192 MiB floor refused the sixth (169 MB free, errno 12) though the kernel had room. 64 MiB covers allocator and stack growth. */
#define VENUS_LINEAR_FLEX_FLOOR (UINT64_C(64) << 20)
/* 480 MiB = fifteen 4K images.  It was 320 MiB (ten): BL4 on the 2026-12-19 00:03 launch had 9 live (the desktop's five plus its first swapchain), recreated its swapchain while the old
 * one was alive, was refused the eleventh image 162 times in a row (`gpud venus linear ... shared_live=335544320 refused=162`, 0.5 s apart, flexible memory 267 MiB free) and Unreal's
 * "GameThread timed out waiting for RenderThread after 120 seconds" ended the run.  The flexible-memory floor above is what really bounds the images; the cap is only a backstop. */
#define VENUS_LINEAR_MAX_LIVE (UINT64_C(480) << 20)
#define VENUS_LINEAR_GRANULE (UINT64_C(2) << 20)
static pthread_mutex_t linear_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t linear_live, linear_pending, linear_refusals;

static uint64_t venus_linear_charge(uint64_t size)
{
    return (size + VENUS_LINEAR_GRANULE - 1) & ~(VENUS_LINEAR_GRANULE - 1);
}

bool gpud_venus_linear_reserve(uint64_t size)
{
    if (!size || size > VENUS_LINEAR_MAX_LIVE) return false;
    const uint64_t charge = venus_linear_charge(size);
    pthread_mutex_lock(&linear_lock);
    bool fits = charge <= VENUS_LINEAR_MAX_LIVE - linear_live;
#ifdef PS5WL_PS5
    if (fits) {
        const long long available = flexible_available();
        fits = available >= 0 &&
            (uint64_t)available >= VENUS_LINEAR_FLEX_FLOOR + linear_pending + charge;
    }
#endif
    if (fits) {
        linear_live += charge;
        linear_pending += charge;
    } else {
        linear_refusals++;
    }
    pthread_mutex_unlock(&linear_lock);
    return fits;
}

void gpud_venus_linear_settle(uint64_t size, bool allocated)
{
    const uint64_t charge = venus_linear_charge(size);
    pthread_mutex_lock(&linear_lock);
    linear_pending -= charge;
    if (!allocated) {
        linear_live -= charge;
        linear_refusals++;
    }
    pthread_mutex_unlock(&linear_lock);
}

void gpud_venus_linear_release(uint64_t size)
{
    pthread_mutex_lock(&linear_lock);
    linear_live -= venus_linear_charge(size);
    pthread_mutex_unlock(&linear_lock);
}

enum gpud_linear_charge gpud_venus_linear_transfer(int fd, uint64_t size)
{
#ifdef PS5WL_PS5
    return shared_map_charge(fd, size, gpud_venus_linear_release) ?
        GPUD_LINEAR_MAP_OWNS : GPUD_LINEAR_REFUSED;
#else
    /* FreeBSD qualification with a software Vulkan ICD. It has no console
     * flexible-memory limit; validate the actual exported file regardless. */
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size < size)
        return GPUD_LINEAR_REFUSED;
    return GPUD_LINEAR_STAYS_VK;
#endif
}
#ifdef PS5WL_PS5
void ps5wl_gpud_log_venus_backing(void)
{
    const unsigned retained = direct_reap ? direct_reap() : 0;
    gpud_note("venus backing direct_blob_bytes=%" PRIuFAST64 " fd_blob_bytes=%" PRIuFAST64
              " direct_refusals=%" PRIuFAST64 " retained_bos=%u flexible_available=%lld",
              atomic_load_explicit(&venus_backing[1], memory_order_relaxed),
              atomic_load_explicit(&venus_backing[0], memory_order_relaxed),
              atomic_load_explicit(&direct_refusals, memory_order_relaxed), retained, flexible_available());
    if (venus_linear_enabled) {
        pthread_mutex_lock(&linear_lock);
        const uint64_t live = linear_live, pending = linear_pending, refusals = linear_refusals;
        pthread_mutex_unlock(&linear_lock);
        gpud_note("venus linear shared_live=%" PRIu64 " pending=%" PRIu64 " refused=%" PRIu64,
                  live, pending, refusals);
    }
}
#endif
bool gpud_core_blob(uint32_t ctx, uint32_t res, uint64_t blob, uint64_t size, uint32_t flags, struct gpud_blob *out)
{
    /* flags: MAPPABLE | SHAREABLE | CROSS_DEVICE */
    *out = (struct gpud_blob){ .fd = -1 };
    if (!res || !size || size > UINT64_MAX - 16383 || (flags & ~7u)) return false;
    GPUD_PF_START(pf_blob_start);
    const uint64_t backing_size = gpud_blob_fd_span(size);
    const char *failure = "missing-context/duplicate-resource/stopping";
    int fd = -1;
    atomic_fetch_add_explicit(&fe_blob_infl, 1, memory_order_relaxed);
    uint64_t phases[VENUS_BLOB_PHASE_COUNT] = {0};
    const uint64_t begin = venus_tick();
    struct context *c = context_acquire(ctx);
    const uint64_t locked = venus_tick();
    uint64_t phase_start = locked;
    phases[VENUS_BLOB_LOCK] = locked - begin;
    struct resource *entry = c ? c->resources : NULL;
    while (entry && entry->id != res) entry = entry->next;
    bool ok = false;
    if (!context_live(c) || entry || atomic_load(&stopping)) goto out;
    failure = "resource-record";
    entry = calloc(1, sizeof(*entry));
    if (!entry) goto out;
    failure = "render-server-create-resource";
    const struct render_context_op_create_resource_request req = {
        .header.op = RENDER_CONTEXT_OP_CREATE_RESOURCE, .res_id = res, .blob_id = blob, .blob_size = size, .blob_flags = flags,
    };
    struct render_context_op_create_resource_reply reply;
    uint64_t next = venus_tick();
    phases[VENUS_BLOB_PREP] = next - phase_start;
    phase_start = next;
    const bool sent = CONTEXT_SEND(c, req, NULL, 0);
    next = venus_tick();
    phases[VENUS_BLOB_CREATE_OR_SEND] = next - phase_start;
    phase_start = next;
    GPUD_PF_START(pf_recv_start);
    const bool received = sent && sock_recv(c->sock, &reply, sizeof(reply), &fd);
    next = venus_tick();
    GPUD_PF_END(GPUD_CORE_BLOB_RECV, pf_recv_start, ctx, res, received);
    if (sent) phases[VENUS_BLOB_RECV_OR_REPLY] = next - phase_start;
    phase_start = next;
    if (!received) {
        context_disconnect(c);
    } else if (reply.fd_type == VIRGL_RESOURCE_FD_INVALID) {
        /* refused: vkr logged why */
    } else if (!(fd >= 0 && (reply.fd_type == VIRGL_RESOURCE_FD_SHM ||
                             reply.fd_type == VIRGL_RESOURCE_FD_OPAQUE)) &&
               !(fd < 0 && c->direct && flags == 1 &&
                 (gpud_direct_aligned_size(size) || size >= GPUD_DIRECT_ROUND_MIN) &&   /* vkr rounds these (gpud_direct_route) */
                 reply.fd_type == VIRGL_RESOURCE_PS5_DIRECT &&
                 reply.vulkan_info.direct_handle != 0)) {
        failure = "renderer-fd-type";
        close(fd); fd = -1;
        const struct render_context_op_destroy_resource_request del = { .header.op = RENDER_CONTEXT_OP_DESTROY_RESOURCE, .res_id = res };
        (void)CONTEXT_SEND(c, del, NULL, 0);
    } else {
        ok = true;
        out->fd = fd;
        out->map_info = reply.map_info;
        if (reply.fd_type == VIRGL_RESOURCE_PS5_DIRECT)
            out->handle = reply.vulkan_info.direct_handle;
        entry->id = res;
        entry->scanout_fd = fd >= 0 && (flags & 2u) ? dup(fd) : -1;
        entry->serial = atomic_fetch_add_explicit(&next_blob_serial, 1, memory_order_relaxed);
        entry->direct = out->handle != 0;
        entry->backing_bytes = backing_size;
        if (fd >= 0 && (flags & 2u)) {
            const void *address;
            GPUD_PF_START(pf_map_start);
            entry->linear_map_hold = gpud_shared_map_retain(fd, backing_size, &address);
            GPUD_PF_END(GPUD_BLOB_MAP, pf_map_start, gpud_pf_request(),
                        gpud_pf_pair(res, entry->linear_map_hold != NULL), backing_size);
        }
        atomic_fetch_add_explicit(&venus_backing[entry->direct], backing_size, memory_order_relaxed);
        entry->next = c->resources; c->resources = entry;
        atomic_fetch_add_explicit(&fe_res_live, 1, memory_order_relaxed);
        if (!atomic_exchange(&first_blob, true)) gpud_note("venus first blob ctx=%u res=%u blob_id=%llu size=%llu flags=0x%x", ctx, res, (unsigned long long)blob, (unsigned long long)size, flags);
    }
    if (!ok) { if (fd >= 0) close(fd); fd = -1; free(entry); }
out:
    atomic_fetch_sub_explicit(&fe_blob_infl, 1, memory_order_relaxed);
    context_release(c);
    const uint64_t end = venus_tick();
    GPUD_PF_END(GPUD_BLOB_CREATE, pf_blob_start, gpud_pf_request(), gpud_pf_pair(res, ok), size);
    if (phases[VENUS_BLOB_CREATE_OR_SEND])
        phases[VENUS_BLOB_REGISTER] = end - phase_start;
    else
        phases[VENUS_BLOB_PREP] = end - phase_start;
    venus_blob_record(VENUS_BLOB_CORE, ctx, res, size, ok, begin, end, phases, NULL);
    if (!ok) {
        gpud_note("venus blob refuse ctx=%u res=%u blob=%llu size=%llu flags=0x%x stage=%s flexible_available=%lld",
                  ctx, res, (unsigned long long)blob, (unsigned long long)size, flags, failure, flexible_available());
        return false;
    }
    return true;
}
int gpud_core_import(uint32_t ctx, uint32_t res, int fd, uint64_t size)
{
    if (fd < 0) return EINVAL;
    if (!res || !size || size > SIZE_MAX) { close(fd); return EINVAL; }
    int error = ENOENT;
    struct context *c = context_acquire(ctx);
    if (atomic_load(&stopping)) { error = EBUSY; goto out; }
    if (!context_live(c)) goto out;
    struct resource *entry = c->resources;
    while (entry && entry->id != res) entry = entry->next;
    if (entry) { error = EEXIST; goto out; }
    entry = calloc(1, sizeof(*entry));
    if (!entry) { error = ENOMEM; goto out; }
    entry->scanout_fd = -1;
    const struct render_context_op_import_resource_request req = {
        .header.op = RENDER_CONTEXT_OP_IMPORT_RESOURCE, .res_id = res, .fd_type = VIRGL_RESOURCE_FD_SHM, .size = size,
    };
    if (!CONTEXT_SEND(c, req, &fd, 1)) {
        free(entry);
        context_disconnect(c);
        error = EINVAL;
        goto out;
    }
    entry->id = res;
    entry->next = c->resources; c->resources = entry;
    atomic_fetch_add_explicit(&fe_res_live, 1, memory_order_relaxed);
    error = 0;
out:
    context_release(c);
    close(fd);                                            /* the server holds its own copy */
    return error;
}
int gpud_core_scanout_blob(uint32_t ctx, uint32_t res, struct gpud_scanout_blob *out)
{
    *out = (struct gpud_scanout_blob){ .fd = -1 };
    struct context *c = context_acquire(ctx);
    if (!context_live(c) || atomic_load(&stopping)) {
        context_release(c);
        return ENOENT;
    }
    struct resource *entry = c->resources;
    while (entry && entry->id != res) entry = entry->next;
    int error = ENOTSUP;
    if (entry && entry->scanout_fd >= 0 && entry->backing_bytes) {
        int fd = dup(entry->scanout_fd);
        error = fd < 0 ? errno : 0;
        if (!error)
            *out = (struct gpud_scanout_blob){
                .fd = fd, .bytes = entry->backing_bytes, .serial = entry->serial
            };
    }
    context_release(c);
    return error;
}

bool gpud_core_unref(uint32_t ctx, uint32_t res)
{
    if (gpud_is_wedged()) return true;
    struct context *c = context_acquire(ctx);
    if (!c || atomic_load(&c->closing)) { context_release(c); return false; }
    struct resource **p = &c->resources;
    while (*p && (*p)->id != res) p = &(*p)->next;
    struct resource *entry = *p;
    if (entry) *p = entry->next;
    if (entry && context_live(c)) {
        const struct render_context_op_destroy_resource_request req = { .header.op = RENDER_CONTEXT_OP_DESTROY_RESOURCE, .res_id = res };
        if (!CONTEXT_SEND(c, req, NULL, 0)) context_disconnect(c);
    }
    const bool found = entry != NULL;
    drop_resource(entry);
    context_release(c);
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

/* A failed start can still own an active render worker. Never return to a
 * caller that may exit/release donor RAM until that worker has actually
 * stopped; retrying a no-progress drain keeps its native owner alive. */
static void gpud_start_cleanup_pause(void)
{
#ifdef PS5WL_PS5
    if (ps5_safety_grace) ps5_safety_grace(45000);
#endif
    const struct timespec pause = {.tv_sec = 1};
    nanosleep(&pause, NULL);
}

/* ---- the guest balloon's standing reserve (gpu-server/core/ps5_balloon_policy.h) ----------------------------------------------------------------------------
 * One thread, one job: from the direct pool's free bytes, the live Venus contexts and the allocations the balloon could not serve, decide how big the guest's
 * balloon should be and TARGET it.  Buffer allocations never wait for the guest (RADV falls through to the flexible spill when no group is ready); the core's
 * worker is the other thread: it lowers the target under guest pressure.  The loop ends in ps5wl_gpud_stop, before the contexts drain. */
static int balloon_io_query(void *ctx, uint64_t *target, uint64_t *actual)
{
    (void)ctx;
    struct ps5_balloon_ctl query = {.size = sizeof(query), .cmd = PS5_BALLOON_QUERY};
    const int rc = balloon_ctl_fn(PS5_BALLOON_CTL_OP, &query);
    *target = query.target_pages;
    *actual = query.actual_pages;
    return rc;
}

/* Whether the next TARGET carries PS5_BALLOON_F_STARVED (the policy sets it before each one).  A core without the flag answers EINVAL: then it is sent without, for good. */
static bool balloon_target_starved;
static bool balloon_starved_flag_refused;
static void balloon_io_starved_mode(void *ctx, bool starved) { (void)ctx; balloon_target_starved = starved; }

static int balloon_io_set_target(void *ctx, uint64_t want, uint64_t *kept)
{
    (void)ctx;
    const bool flagged = balloon_target_starved && !balloon_starved_flag_refused;
    struct ps5_balloon_ctl target = {.size = sizeof(target), .cmd = PS5_BALLOON_TARGET, .flags = flagged ? PS5_BALLOON_F_STARVED : 0, .target_pages = want};
    int rc = balloon_ctl_fn(PS5_BALLOON_CTL_OP, &target);
    if (flagged && (rc == -EINVAL || rc == EINVAL)) {
        balloon_starved_flag_refused = true;
        gpud_note("balloon policy: the core does not know the STARVED flag; targets go out without it");
        target = (struct ps5_balloon_ctl){.size = sizeof(target), .cmd = PS5_BALLOON_TARGET, .target_pages = want};
        rc = balloon_ctl_fn(PS5_BALLOON_CTL_OP, &target);
    }
    *kept = target.target_pages;
    return rc;
}

/* The core's QUERY does not depend on the free-memory walk, and the walk may give up (a pool in more than its 64 pieces): its total is then a lower bound, which
 * the policy reads as a tight pool, not as "no data". */
static uint64_t balloon_io_free(void *ctx, bool *exact)
{
    (void)ctx;
    int complete = 0;
    const uint64_t bytes = direct_free_total(&complete);
    *exact = complete != 0;
    return bytes;
}

static uint64_t balloon_io_lent(void *ctx) { (void)ctx; return balloon_lent_bytes(); }
static uint64_t balloon_io_starved(void *ctx) { (void)ctx; return balloon_take_starved(); }

static unsigned balloon_io_contexts(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&registry_lock);
    const unsigned contexts = context_count;
    pthread_mutex_unlock(&registry_lock);
    return contexts;
}

static uint64_t balloon_io_now(void *ctx)
{
    (void)ctx;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static void balloon_io_note(void *ctx, const char *what, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in)
{
    (void)ctx;
    if (what[0] == 'q')
        gpud_note("balloon policy: core QUERY rc=%d (target %" PRIu64 " actual %" PRIu64 " pages)%s", rc, in->target_pages, in->actual_pages,
                  rc ? "; no balloon yet, retrying every tick" : "");
    else
        gpud_note("balloon policy: target %" PRIu64 " -> %" PRIu64 " pages (kept %" PRIu64 ", rc=%d) actual=%" PRIu64 " lent=%" PRIu64
                  " MiB free_direct=%" PRIu64 " MiB%s contexts=%u starved=%" PRIu64 " KiB",
                  in->target_pages, a, b, rc, in->actual_pages, in->lent_bytes >> 20, in->direct_free_bytes >> 20,
                  in->free_exact ? "" : "+ (walk truncated)", in->contexts, in->starved_bytes >> 10);
}

static void *balloon_policy_main(void *unused)
{
    (void)unused;
    static const struct ps5_balloon_io io = {
        .query = balloon_io_query, .set_target = balloon_io_set_target, .free_bytes = balloon_io_free, .lent_bytes = balloon_io_lent,
        .starved_bytes = balloon_io_starved, .contexts = balloon_io_contexts, .now_ms = balloon_io_now, .note = balloon_io_note, .starved = balloon_io_starved_mode,
    };
    struct ps5_balloon_policy policy = {0};
    int last_rc = 1;       /* a QUERY result is logged when it changes, not every tick; the first one always */
    /* The thread starts with gpud, before the guest BOOT: QUERY fails until the balloon device exists, and the loop never gives up. */
    while (!atomic_load(&balloon_policy_stop)) {
        ps5_balloon_policy_poll(&policy, &io, &last_rc);
        /* 10 ms slices (was 5 x 50 ms): a buffer that found the balloon short records its demand in a counter (ps5wl_radv_balloon_starved_pending, Mesa 0132) and the poll runs within 50 ms
         * instead of up to 250 ms later (at most 20 polls a second: each walks the direct pool).  Only while the balloon answers: a failing QUERY clears nothing, and the counter would spin the poll. */
        for (int slice = 0; slice < 25 && !atomic_load(&balloon_policy_stop); slice++) {
            const struct timespec pause = {.tv_nsec = 10 * 1000 * 1000};
            nanosleep(&pause, NULL);
            if (slice >= 4 && last_rc == 0 && balloon_starved_pending && balloon_starved_pending() != 0)
                break;
        }
    }
    return NULL;
}

static void balloon_policy_start(void)
{
    if (balloon_policy_running || !balloon_ctl_fn)      /* no core ctl: no guest session, no balloon */
        return;
    if (!direct_free_total || !balloon_lent_bytes || !balloon_take_starved) {
        gpud_note("balloon policy not started: direct_free_total %s, lent_bytes %s, take_starved %s (a libvulkan without Mesa 0108?)",
                  direct_free_total ? "yes" : "NO", balloon_lent_bytes ? "yes" : "NO", balloon_take_starved ? "yes" : "NO");
        return;
    }
    atomic_store(&balloon_policy_stop, false);
    balloon_policy_running = pthread_create(&balloon_policy_thread, NULL, balloon_policy_main, NULL) == 0;
    gpud_note("balloon policy %s", balloon_policy_running ? "started" : "not started: pthread_create failed");
}

static void balloon_policy_halt(void)
{
    if (!balloon_policy_running) return;
    atomic_store(&balloon_policy_stop, true);
    pthread_join(balloon_policy_thread, NULL);
    balloon_policy_running = false;
}

int ps5wl_gpud_start(const struct ps5wl_gpud_config *config)
{
    const struct ps5wl_gpud_config zero = {0};
    if (!config) config = &zero;
    if (started) return -EALREADY;
    max_contexts = config->max_ctx ? config->max_ctx : GPUD_DEFAULT_CONTEXTS;
    atomic_store(&stopping, false);
    atomic_store(&wedged, false);
    atomic_store(&first_blob, false);
    atomic_store(&first_fence, false);
    renderer_fini_done = false;
#if PS5WL_GPUD_LOG_FWD
    {
        int fwd = gpud_logfwd_start(&logfwd, logfwd_emit, NULL); /* -EALREADY on a restart: the capture just stays */
        logger(VIRGL_LOG_LEVEL_INFO, fwd && fwd != -EALREADY ? "gpud log forwarding failed to start" : "gpud log forwarding of stderr on", NULL);
    }
#endif
    /* The stock vkr dlopens "libvulkan.so.1": load the PS5 library first so that name resolves to it. */
    if (!ps5wl_vulkan_library()) return -ENODEV;
#if PS5WL_PF
    const bool gpud_pf = ps5pf_enabled("gpud");
    const bool radv_pf = ps5pf_enabled("radv");
    if (gpud_pf) {
        gpud_pf_initialize();
        gpud_pf_thread_start();
    }
    ps5pf_init("gpud");
    virgl_pf_set_sink(gpud_pf ? ps5pf_rec : NULL);
    void (*radv_set_sink)(ps5pf_rec_fn) = ps5wl_vulkan_symbol("ps5wl_radv_pf_set_sink");
    if (radv_set_sink) radv_set_sink(radv_pf ? ps5pf_rec : NULL);
#endif
#ifdef PS5WL_PS5
    shared_map_retain = ps5wl_vulkan_symbol("ps5wl_radv_shared_map_retain");
    shared_map_release = ps5wl_vulkan_symbol("ps5wl_radv_shared_map_release");
    shared_map_charge = ps5wl_vulkan_symbol("ps5wl_radv_shared_map_charge");
    venus_linear_enabled = shared_map_retain && shared_map_release && shared_map_charge;
    if (!venus_linear_enabled) {
        static bool warned_missing_shared_map;
        if (!warned_missing_shared_map) {
            logger(VIRGL_LOG_LEVEL_INFO, "Venus linear unavailable: required PS5 shared-map symbols missing", NULL);
            warned_missing_shared_map = true;
        }
    }
#endif
    direct_available = config->direct_available;
    direct_register = config->direct_register;
    direct_release = config->direct_release;
    if (config->balloon_ctl) {
        void (*install)(int (*)(unsigned, void *)) = ps5wl_vulkan_symbol("ps5wl_radv_balloon_set_ctl");
        if (install) install(config->balloon_ctl);
    }
    balloon_lent_bytes = config->balloon_ctl ? ps5wl_vulkan_symbol("ps5wl_radv_balloon_lent_bytes") : NULL;
    balloon_reap_orphans = config->balloon_ctl ? ps5wl_vulkan_symbol("ps5wl_radv_balloon_reap_orphans") : NULL;
    balloon_reap_queue = config->balloon_ctl ? ps5wl_vulkan_symbol("ps5wl_radv_balloon_reap") : NULL;
    balloon_ctl_fn = config->balloon_ctl;
    balloon_take_starved = config->balloon_ctl ? ps5wl_vulkan_symbol("ps5wl_radv_balloon_take_starved") : NULL;
    balloon_starved_pending = config->balloon_ctl ? ps5wl_vulkan_symbol("ps5wl_radv_balloon_starved_pending") : NULL;
    direct_free_total = config->balloon_ctl ? ps5wl_vulkan_symbol("ps5wl_radv_direct_free_total") : NULL;
    if (direct_available) {
        direct_export = ps5wl_vulkan_symbol("ps5wl_radv_direct_export");
        direct_drop = ps5wl_vulkan_symbol("ps5wl_radv_direct_drop");
        direct_reap = ps5wl_vulkan_symbol("ps5wl_radv_direct_reap");
        direct_fits = ps5wl_vulkan_symbol("ps5wl_radv_direct_fits");
    }
    if (!render_server_start()) {
        while (render_server_stop(1000)) {
            gpud_note("venus start failed: render worker still alive; retaining owner and retrying cleanup");
            gpud_start_cleanup_pause();
        }
        return -ENODEV;
    }
    venus_profile_start();
    pthread_mutex_lock(&registry_lock);
    started = true;
    pthread_mutex_unlock(&registry_lock);
    const char *path = config->vtest_path;
    if (!path) path = getenv("VTEST_SOCKET_NAME");
    if (!path) path = PS5WL_GPUD_VTEST_PATH;
    int result = gpud_vtest_start(path);
    if (!result) result = gpud_render_start(config->render_path ? config->render_path : PS5WL_GPUD_RENDER_PATH);
    if (result) {
        while (ps5wl_gpud_stop(1000)) {
            gpud_note("gpud start failed: drain still refused; retaining owner and retrying cleanup");
            gpud_start_cleanup_pause();
        }
    }
    if (!result) balloon_policy_start();
    return result;
}
int ps5wl_gpud_stop(unsigned drain_ms)
{
    if (!started) return 0;
    gpud_note("HALT: gpud stop begin");
    atomic_store(&stopping, true);
    balloon_policy_halt();
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int shutdown_result = gpud_vtest_shutdown(drain_ms);
    if (shutdown_result)
        return -EBUSY; /* A shared-budget timeout is retryable, not a device wedge. */
    gpud_render_shutdown();
    clock_gettime(CLOCK_MONOTONIC, &end);
    int64_t elapsed = (end.tv_sec - start.tv_sec) * INT64_C(1000) +
                      (end.tv_nsec - start.tv_nsec) / 1000000;
    unsigned left = elapsed < drain_ms ? drain_ms - elapsed : 0;
    int result = gpud_vtest_drain(left);
    clock_gettime(CLOCK_MONOTONIC, &end);
    elapsed = (end.tv_sec - start.tv_sec) * INT64_C(1000) +
              (end.tv_nsec - start.tv_nsec) / 1000000;
    left = elapsed < drain_ms ? drain_ms - elapsed : 0;
    int render_result = gpud_render_drain(left);
    if (result || render_result)
        return -EBUSY; /* Retain ownership and retry rather than latching wedged. */
    if (gpud_is_wedged()) return -EBUSY;
    if (!renderer_fini_done) {
        clock_gettime(CLOCK_MONOTONIC, &end);
        elapsed = (end.tv_sec - start.tv_sec) * INT64_C(1000) +
                  (end.tv_nsec - start.tv_nsec) / 1000000;
        left = elapsed < drain_ms ? drain_ms - elapsed : 0;
        if (render_server_stop(left))
            return -EBUSY;
        renderer_fini_done = true;
    }
    /* vtest_drain joined clients, scanout reaper and virgl cleanup;
     * render_server_stop joined the stock server and Vulkan workers.
     * Each context is removed from this count only AFTER its fence thread
     * is joined and its entire outstanding fence list has been freed. */
    pthread_mutex_lock(&registry_lock);
    bool contexts_done = context_count == 0;
    pthread_mutex_unlock(&registry_lock);
    if (!contexts_done)
        return -EBUSY;
    if (direct_reap) direct_reap();
    if (balloon_reap_orphans) balloon_reap_orphans();
    if (balloon_reap_queue) balloon_reap_queue();
    if (balloon_lent_bytes && balloon_lent_bytes())
        return -EBUSY; /* A failed SDK unmap/core PUT is not permission to HALT RAM. */
    venus_profile_stop();
    pthread_mutex_lock(&registry_lock);
    started = false;
    pthread_mutex_unlock(&registry_lock);
    gpud_note("HALT: gpud stopped");
    return 0;
}
