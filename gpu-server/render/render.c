#include "render.h"
#include "wire.h"
#include "gpud_core.h"
#include "unix_listener.h"
#include "thread_profile.h"
#include "ps5wl_fpmode.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#ifdef PS5WL_PS5
#include "ps5log.h"
#endif

#define VENUS_CAPSET 4u
#define TIMELINE_BYTES 16384u
_Static_assert(sizeof(atomic_uint) == 4 && ATOMIC_INT_LOCK_FREE == 2,
               "render timelines require lock-free shared 32-bit atomics");
#define MAX_CONTEXTS_PER_CLIENT 64u
struct resource { struct resource *next; uint32_t id; };
struct context {
    struct context *next;
    pthread_t thread;
    struct gpud_wire wire;
    uint32_t guest_id, core_id;
    char name[33];
    atomic_uint *timelines;
    struct resource *resources;
    size_t timeline_size;
    atomic_bool done;
};
struct client {
    struct client *next;
    pthread_t thread;
    struct gpud_wire wire;
    struct context *contexts;
    struct context *closing;
    unsigned context_count; /* Includes closing generations until joined. */
    atomic_bool done;
    bool initialized;
};
static struct {
    pthread_mutex_t lock;
    pthread_t accept_thread;
    struct client *clients;
    int listener;
    int wake[2];
    bool running, stream;
    atomic_bool accept_done;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
} server = { .lock = PTHREAD_MUTEX_INITIALIZER, .listener = -1, .wake = { -1, -1 } };
/* Native render control/context workers scale with guest GPU clients. Avoid
 * reserving an unknown SDK-default stack for each of the 64 allowed contexts. */
static int render_thread_create(pthread_t *thread, void *(*entry)(void *), void *arg)
{
#ifdef PS5WL_PS5
    pthread_attr_t attr;
    int error = pthread_attr_init(&attr);
    if (error) return error;
    error = pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
    if (!error) error = pthread_create(thread, &attr, entry, arg);
    pthread_attr_destroy(&attr);
    if (error)
        ps5log("gpud render worker thread-create refused rc=%d stack_bytes=%u",
               error, 2u * 1024u * 1024u);
    return error;
#else
    return pthread_create(thread, NULL, entry, arg);
#endif
}

#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
static ssize_t profiled_recv(struct gpud_profile *profile, struct gpud_wire *wire,
                             void *buf, size_t size, int *fds, unsigned *count)
{
    struct gpud_profile_stamp start = gpud_profile_now();
    ssize_t n = gpud_wire_recv(wire, buf, size, fds, count);
    struct gpud_profile_stamp end = gpud_profile_now();
    gpud_profile_add(profile, GPUD_RECV, start, end);
    profile->read_wall_ns += end.wall_ns - start.wall_ns;
    profile->read_cpu_ns += end.cpu_ns - start.cpu_ns;
    return n;
}
#endif

static void retire(void *opaque, uint32_t ring, uint64_t fence)
{
    struct context *ctx = opaque;
    if (ring < ctx->timeline_size / sizeof(*ctx->timelines))
        atomic_store_explicit(&ctx->timelines[ring], (uint32_t)fence, memory_order_release);
}

static void context_lost(void *opaque)
{
    struct context *ctx = opaque;
    shutdown(ctx->wire.fd, SHUT_RDWR);
}

static bool context_init(struct context *ctx, const struct render_context_op_init_request *req,
                         int fd)
{
    struct stat st;
    if (ctx->core_id || req->flags != VENUS_CAPSET ||
        req->shmem_size != TIMELINE_BYTES || fstat(fd, &st) || st.st_size < TIMELINE_BYTES)
        return false;
    ctx->timelines = mmap(NULL, req->shmem_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ctx->timelines == MAP_FAILED) { ctx->timelines = NULL; return false; }
    ctx->timeline_size = req->shmem_size;
    for (size_t i = 0; i < req->shmem_size / sizeof(*ctx->timelines); i++)
        atomic_init(&ctx->timelines[i], 0);
    ctx->core_id = gpud_core_context_create(ctx->name, retire, context_lost, ctx, false);
    return ctx->core_id != 0;
}

static bool context_dispatch(struct context *ctx, struct gpud_profile *profile)
{
    union render_context_op_request req;
    int fds[GPUD_RENDER_MAX_FDS];
    unsigned count;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    ssize_t n = profiled_recv(profile, &ctx->wire, &req, sizeof(req), fds, &count);
#else
    ssize_t n = gpud_wire_recv(&ctx->wire, &req, sizeof(req), fds, &count);
#endif
    if (n < (ssize_t)sizeof(req.header)) {
        for (unsigned i = 0; i < count; i++) close(fds[i]);
        return false;
    }
    bool ok = false;
    if (req.header.op == RENDER_CONTEXT_OP_INIT) {
        ok = n == sizeof(req.init) && count == 1 && context_init(ctx, &req.init, fds[0]);
    } else if (!count && ctx->core_id) {
        switch (req.header.op) {
        case RENDER_CONTEXT_OP_NOP:
            ok = n == sizeof(req.nop);
            break;
        case RENDER_CONTEXT_OP_CREATE_RESOURCE: {
            if (n != sizeof(req.create_resource) || !req.create_resource.res_id ||
                !req.create_resource.blob_size || req.create_resource.blob_size > UINT64_MAX - 16383 ||
                (req.create_resource.blob_flags & ~1u)) break;
            struct resource *record = ctx->resources;
            while (record && record->id != req.create_resource.res_id) record = record->next;
            if (record) break; /* upstream asserts on duplicate resource IDs */
            record = malloc(sizeof(*record));
            if (!record) break;
            struct render_context_op_create_resource_reply reply = { .fd_type = VIRGL_RESOURCE_FD_INVALID };
            uint64_t size = (req.create_resource.blob_size + 16383) & ~UINT64_C(16383);
            struct gpud_blob backing;
            const bool created = gpud_core_blob(ctx->core_id, req.create_resource.res_id,
                                                req.create_resource.blob_id, size,
                                                req.create_resource.blob_flags, &backing);
            int fd = backing.fd;
            if (created) {
                reply.map_info = backing.map_info;
                reply.fd_type = VIRGL_RESOURCE_FD_SHM;
                *record = (struct resource){ ctx->resources, req.create_resource.res_id };
                ctx->resources = record;
            } else free(record);
            ok = gpud_wire_send(&ctx->wire, &reply, sizeof(reply), fd >= 0 ? &fd : NULL, fd >= 0);
            if (fd >= 0) close(fd);
            break;
        }
        case RENDER_CONTEXT_OP_DESTROY_RESOURCE:
            if (n != sizeof(req.destroy_resource)) break;
            gpud_core_unref(ctx->core_id, req.destroy_resource.res_id);
            struct resource **link = &ctx->resources;
            while (*link && (*link)->id != req.destroy_resource.res_id) link = &(*link)->next;
            if (*link) { struct resource *old = *link; *link = old->next; free(old); }
            ok = true;
            break;
        case RENDER_CONTEXT_OP_SUBMIT_FENCE:
            if (n != sizeof(req.submit_fence) || (req.submit_fence.flags & ~1u) ||
                req.submit_fence.ring_index >= 64) break;
            ok = gpud_core_fence(ctx->core_id, req.submit_fence.flags,
                                 req.submit_fence.ring_index, req.submit_fence.seqno);
            break;
        case RENDER_CONTEXT_OP_SUBMIT_CMD: {
            if (n != sizeof(req.submit_cmd) || !req.submit_cmd.size ||
                req.submit_cmd.size % 4 || req.submit_cmd.size > GPUD_RENDER_MAX_FRAME) break;
            void *cmd = req.submit_cmd.cmd;
            if (req.submit_cmd.size > sizeof(req.submit_cmd.cmd)) {
                cmd = malloc(req.submit_cmd.size);
                if (!cmd) break;
                memcpy(cmd, req.submit_cmd.cmd, sizeof(req.submit_cmd.cmd));
                unsigned extra_count;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
                ssize_t extra = profiled_recv(profile, &ctx->wire, (char *)cmd + sizeof(req.submit_cmd.cmd),
                                              req.submit_cmd.size - sizeof(req.submit_cmd.cmd), fds, &extra_count);
#else
                ssize_t extra = gpud_wire_recv(&ctx->wire, (char *)cmd + sizeof(req.submit_cmd.cmd),
                                               req.submit_cmd.size - sizeof(req.submit_cmd.cmd), fds, &extra_count);
#endif
                for (unsigned i = 0; i < extra_count; i++) close(fds[i]);
                if (extra != (ssize_t)(req.submit_cmd.size - sizeof(req.submit_cmd.cmd)) || extra_count) {
                    free(cmd);
                    break;
                }
            }
            ok = gpud_core_submit(ctx->core_id, cmd, req.submit_cmd.size);
            if (cmd != req.submit_cmd.cmd) free(cmd);
            break;
        }
        default: break; /* imports and unknown operations have no supported semantics */
        }
    }
    for (unsigned i = 0; i < count; i++) close(fds[i]);
    return ok;
}

static void *context_run(void *arg)
{
    struct context *ctx = arg;
    (void)ps5wl_fp_mode_default();
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    struct gpud_profile profile;
    gpud_profile_init(&profile, "gpud-context");
    for (;;) {
        struct pollfd ready = { .fd = ctx->wire.fd, .events = POLLIN };
        struct gpud_profile_stamp begin = gpud_profile_now();
        int rc = poll(&ready, 1, 15000);
        gpud_profile_add(&profile, GPUD_POLL, begin, gpud_profile_now());
        gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 0);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) { if (!rc) continue; break; }
        begin = gpud_profile_now();
        uint64_t read_wall = profile.read_wall_ns, read_cpu = profile.read_cpu_ns;
        bool ok = context_dispatch(ctx, &profile);
        gpud_profile_work(&profile, begin, gpud_profile_now(), read_wall, read_cpu);
        if (!ok) break;
    }
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#else
    while (context_dispatch(ctx, NULL)) {}
#endif
#ifdef PS5WL_GPUD_TEST_RENDER_CLOSE
    const char *gate = getenv("GPUD_HOST_TEST_RENDER_CLOSE_GATE");
    if (gate && !strcmp(ctx->name, "render-close-gated")) {
        struct pollfd release = { .fd = atoi(gate), .events = POLLIN };
        while (poll(&release, 1, -1) < 0 && errno == EINTR) {}
    }
#endif
    if (ctx->core_id) gpud_core_context_destroy(ctx->core_id);
    if (ctx->timelines) munmap(ctx->timelines, ctx->timeline_size);
    while (ctx->resources) {
        struct resource *next = ctx->resources->next;
        free(ctx->resources);
        ctx->resources = next;
    }
    shutdown(ctx->wire.fd, SHUT_RDWR);
    atomic_store_explicit(&ctx->done, true, memory_order_release);
    return NULL;
}

static void close_context(struct client *client, struct context **link)
{
    struct context *ctx = *link;
    *link = ctx->next;
    shutdown(ctx->wire.fd, SHUT_RDWR);
    ctx->next = client->closing;
    client->closing = ctx;
}

/* The control stream owns both lists. DESTROY withdraws an ID and cancels
 * only its socket; RESET/disconnect require the full close barrier. The
 * context worker withdraws callbacks and mappings before publishing done. */
static void reap_contexts(struct client *client, bool wait)
{
    struct context **link = &client->closing;
    while (*link) {
        struct context *ctx = *link;
        if (!wait && !atomic_load_explicit(&ctx->done, memory_order_acquire)) {
            link = &ctx->next;
            continue;
        }
        *link = ctx->next;
        pthread_join(ctx->thread, NULL);
        close(ctx->wire.fd);
        free(ctx);
        client->context_count--;
    }
}

static void drain_contexts(struct client *client)
{
    while (client->contexts) close_context(client, &client->contexts);
    reap_contexts(client, true);
}

static bool create_context(struct client *client, const struct render_client_op_create_context_request *req)
{
    struct render_client_op_create_context_reply reply = { .ok = false };
    reap_contexts(client, false);
    for (struct context *c = client->contexts; c; c = c->next)
        if (c->guest_id == req->ctx_id) return gpud_wire_send(&client->wire, &reply, sizeof(reply), NULL, 0);
    struct context *ctx = client->context_count < MAX_CONTEXTS_PER_CLIENT && req->ctx_id ?
                          calloc(1, sizeof(*ctx)) : NULL;
    int pair[2];
    if (!ctx) return gpud_wire_send(&client->wire, &reply, sizeof(reply), NULL, 0);
    if (socketpair(AF_UNIX, client->wire.stream ? SOCK_STREAM : SOCK_SEQPACKET, 0, pair)) {
        free(ctx);
        return gpud_wire_send(&client->wire, &reply, sizeof(reply), NULL, 0);
    }
    if (gpud_wire_cloexec(pair[0]) || gpud_wire_cloexec(pair[1])) goto fail;
    ctx->wire = (struct gpud_wire){ pair[0], client->wire.stream };
    ctx->guest_id = req->ctx_id;
    memcpy(ctx->name, req->ctx_name, sizeof(req->ctx_name));
    atomic_init(&ctx->done, false);
    if (render_thread_create(&ctx->thread, context_run, ctx)) goto fail;
    ctx->next = client->contexts;
    client->contexts = ctx;
    client->context_count++;
    reply.ok = true;
    bool ok = gpud_wire_send(&client->wire, &reply, sizeof(reply), &pair[1], 1);
    close(pair[1]);
    return ok;
fail:
    close(pair[0]);
    close(pair[1]);
    free(ctx);
    return gpud_wire_send(&client->wire, &reply, sizeof(reply), NULL, 0);
}

static bool client_dispatch(struct client *client, struct gpud_profile *profile)
{
    union { union render_client_op_request upstream; struct gpud_render_capset_request capset; } req;
    int fds[GPUD_RENDER_MAX_FDS];
    unsigned count;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    ssize_t n = profiled_recv(profile, &client->wire, &req, sizeof(req), fds, &count);
#else
    ssize_t n = gpud_wire_recv(&client->wire, &req, sizeof(req), fds, &count);
#endif
    for (unsigned i = 0; i < count; i++) close(fds[i]);
    if (n < (ssize_t)sizeof(req.upstream.header) || count) return false;
    if (req.upstream.header.op == RENDER_CLIENT_OP_INIT) {
        if (n != sizeof(req.upstream.init) || client->initialized) return false;
        client->initialized = true; /* vkr was already initialized in this process */
        return true;
    }
    if (!client->initialized) return false;
    switch ((unsigned)req.upstream.header.op) {
    case RENDER_CLIENT_OP_NOP: return n == sizeof(req.upstream.nop);
    case RENDER_CLIENT_OP_RESET:
        if (n != sizeof(req.upstream.reset)) return false;
        drain_contexts(client);
        return true;
    case RENDER_CLIENT_OP_CREATE_CONTEXT:
        return n == sizeof(req.upstream.create_context) && create_context(client, &req.upstream.create_context);
    case RENDER_CLIENT_OP_DESTROY_CONTEXT: {
        if (n != sizeof(req.upstream.destroy_context)) return false;
        struct context **link = &client->contexts;
        while (*link && (*link)->guest_id != req.upstream.destroy_context.ctx_id) link = &(*link)->next;
        if (*link) close_context(client, link);
        reap_contexts(client, false);
        return true;
    }
    case GPUD_RENDER_GET_CAPSET: {
        if (n != sizeof(req.capset) || req.capset.capset_id != VENUS_CAPSET || req.capset.version) return false;
        size_t bytes = gpud_core_capset(NULL);
        if (bytes > GPUD_RENDER_MAX_FRAME - sizeof(struct gpud_render_capset_reply)) return false;
        struct gpud_render_capset_reply *reply = calloc(1, sizeof(*reply) + bytes);
        if (!reply) return false;
        *reply = (struct gpud_render_capset_reply){ VENUS_CAPSET, 0, bytes };
        gpud_core_capset(reply + 1);
        bool ok = gpud_wire_send(&client->wire, reply, sizeof(*reply) + bytes, NULL, 0);
        free(reply);
        return ok;
    }
    default: return false;
    }
}

static void *client_run(void *arg)
{
    struct client *client = arg;
    (void)ps5wl_fp_mode_default();
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    struct gpud_profile profile;
    gpud_profile_init(&profile, "gpud-control");
    for (;;) {
        struct pollfd ready = { .fd = client->wire.fd, .events = POLLIN };
        struct gpud_profile_stamp begin = gpud_profile_now();
        int rc = poll(&ready, 1, 15000);
        gpud_profile_add(&profile, GPUD_POLL, begin, gpud_profile_now());
        gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 0);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) { if (!rc) continue; break; }
        begin = gpud_profile_now();
        uint64_t read_wall = profile.read_wall_ns, read_cpu = profile.read_cpu_ns;
        bool ok = client_dispatch(client, &profile);
        gpud_profile_work(&profile, begin, gpud_profile_now(), read_wall, read_cpu);
        if (!ok) break;
    }
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#else
    while (client_dispatch(client, NULL)) {}
#endif
    drain_contexts(client);
    shutdown(client->wire.fd, SHUT_RDWR);
    atomic_store(&client->done, true);
    return NULL;
}

/* Only the accept worker removes clients while it is live. Detach completed
 * clients under the lock, but never hold the lock across pthread_join: the
 * shutdown/drain thread must be able to observe completion at its deadline. */
static void reap_clients(bool all)
{
    struct client *retired = NULL;
    pthread_mutex_lock(&server.lock);
    struct client **link = &server.clients;
    while (*link) {
        struct client *client = *link;
        if (!all && !atomic_load_explicit(&client->done, memory_order_acquire)) {
            link = &client->next;
            continue;
        }
        *link = client->next;
        client->next = retired;
        retired = client;
    }
    pthread_mutex_unlock(&server.lock);
    while (retired) {
        struct client *client = retired;
        retired = client->next;
        pthread_join(client->thread, NULL);
        close(client->wire.fd);
        free(client);
    }
}

static void *accept_run(void *unused)
{
    (void)unused;
    (void)ps5wl_fp_mode_default();
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    struct gpud_profile profile;
    gpud_profile_init(&profile, "gpud-accept");
#endif
    for (;;) {
        struct pollfd ready[2] = {
            { .fd = server.listener, .events = POLLIN },
            { .fd = server.wake[0], .events = POLLIN },
        };
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        struct gpud_profile_stamp begin = gpud_profile_now();
        int result = poll(ready, 2, 15000);
        gpud_profile_add(&profile, GPUD_POLL, begin, gpud_profile_now());
        gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 0);
        if (!result) continue;
#else
        int result = poll(ready, 2, -1);
#endif
        if (result < 0) { if (errno == EINTR) continue; break; }
        if (ready[1].revents || (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if (!(ready[0].revents & POLLIN)) continue;
        int fd = accept(server.listener, NULL, NULL);
        if (fd < 0) { if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue; break; }
        /* BSD may inherit O_NONBLOCK; context/control sockets must block. */
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK)) { close(fd); continue; }
        struct client *client = calloc(1, sizeof(*client));
        if (!client || gpud_wire_cloexec(fd)) { free(client); close(fd); continue; }
        client->wire = (struct gpud_wire){ fd, server.stream };
        atomic_init(&client->done, false);
        reap_clients(false);
        if (render_thread_create(&client->thread, client_run, client)) {
            close(fd);
            free(client);
            continue;
        }
        pthread_mutex_lock(&server.lock);
        /* Shutdown may race worker creation. Publish the client for drain
         * either way, and cancel its input if shutdown already took its snapshot. */
        if (!server.running) shutdown(fd, SHUT_RDWR);
        client->next = server.clients;
        server.clients = client;
        pthread_mutex_unlock(&server.lock);
    }
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#endif
    atomic_store(&server.accept_done, true);
    return NULL;
}

int gpud_render_start(const char *path)
{
    if (!path || !*path || strlen(path) >= sizeof(server.path)) return -EINVAL;
    const char *transport = getenv("PS5WL_RENDER_TRANSPORT");
    if (transport && strcmp(transport, "stream") && strcmp(transport, "seqpacket")) return -EINVAL;
    if (server.listener >= 0) return -EALREADY;
    server.stream = !transport || !strcmp(transport, "stream");
    int fd = socket(AF_UNIX, server.stream ? SOCK_STREAM : SOCK_SEQPACKET, 0);
    if (fd < 0) return -errno;
    if (gpud_wire_cloexec(fd) ||
        gpud_unix_bind(fd, path, server.stream ? SOCK_STREAM : SOCK_SEQPACKET)) {
        int error = errno; close(fd); return -error;
    }
    if (listen(fd, 16)) { int error = errno; close(fd); unlink(path); return -error; }
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) || pipe(server.wake)) {
        int error = errno; close(fd); unlink(path); return -error;
    }
    flags = fcntl(server.wake[1], F_GETFL);
    if (flags < 0 || fcntl(server.wake[1], F_SETFL, flags | O_NONBLOCK) ||
        gpud_wire_cloexec(server.wake[0]) || gpud_wire_cloexec(server.wake[1])) {
        int error = errno;
        close(server.wake[0]); close(server.wake[1]);
        server.wake[0] = server.wake[1] = -1;
        close(fd); unlink(path); return -error;
    }
    server.listener = fd;
    strcpy(server.path, path);
    server.running = true;
    atomic_init(&server.accept_done, false);
    int error = render_thread_create(&server.accept_thread, accept_run, NULL);
    if (error) {
        close(fd); unlink(path);
        close(server.wake[0]); close(server.wake[1]);
        server.wake[0] = server.wake[1] = -1;
        server.listener = -1; server.running = false; return -error;
    }
    return 0;
}

void gpud_render_shutdown(void)
{
    if (server.listener < 0) return;
    pthread_mutex_lock(&server.lock);
    server.running = false;
    char byte = 1;
    ssize_t written;
    do { written = write(server.wake[1], &byte, 1); } while (written < 0 && errno == EINTR);
    /* EAGAIN means a prior shutdown already queued a wake byte. */
    for (struct client *c = server.clients; c; c = c->next) shutdown(c->wire.fd, SHUT_RDWR);
    pthread_mutex_unlock(&server.lock);
}

int gpud_render_drain(unsigned drain_ms)
{
    if (server.listener < 0) return 0;
    struct timespec start, now, pause = { .tv_nsec = 1000000 };
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        bool done = atomic_load_explicit(&server.accept_done, memory_order_acquire);
        pthread_mutex_lock(&server.lock);
        for (struct client *c = server.clients; c; c = c->next)
            done = done && atomic_load_explicit(&c->done, memory_order_acquire);
        pthread_mutex_unlock(&server.lock);
        if (done) break;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
                          (now.tv_nsec - start.tv_nsec) / 1000000;
        if (elapsed >= drain_ms) return -EBUSY;
        nanosleep(&pause, NULL);
    }
    /* accept_done is published only after the accept loop leaves its last
     * client insertion. Client done is published after all its context joins
     * and GPU resource destruction; timeout above preserves every live owner. */
    pthread_join(server.accept_thread, NULL);
    reap_clients(true);
    close(server.listener);
    close(server.wake[0]); close(server.wake[1]);
    server.wake[0] = server.wake[1] = -1;
    server.listener = -1;
    unlink(server.path);
    return 0;
}
