#define _GNU_SOURCE 1
#include "wire.h"
#include "gpud_core.h"
#include "ps5wl_gpud.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>

#define PAGE_BYTES 16384u
#define HOST_QUOTA (1024u * 1024u)
#define MEMORY_BYTES (40u * PAGE_BYTES) /* 640 KiB: two exceed HOST_QUOTA */
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
/* Small typed encoder for the pinned Venus 1.2.0 protocol. Scalar fields are
 * packed at 4-byte boundaries; pointers/array lengths/handles are uint64_t.
 * Field order follows vn_protocol_{driver,renderer}_{instance,device,
 * device_memory,transport}.h; no native C Vulkan struct is put on the wire. */
struct encoder { unsigned char data[4096]; size_t size; };
static void u32(struct encoder *e, uint32_t v)
{
    CHECK(e->size + 4 <= sizeof(e->data));
    memcpy(e->data + e->size, &v, 4); e->size += 4;
}
static void u64(struct encoder *e, uint64_t v) { u32(e, v); u32(e, v >> 32); }
static void command(struct encoder *e, uint32_t op, bool reply) { u32(e, op); u32(e, reply); }
static uint32_t load32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t load64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void send_plain(struct gpud_wire *w, const void *p, size_t size)
{ CHECK(gpud_wire_send(w, p, size, NULL, 0)); }
static void submit(struct gpud_wire *w, struct encoder *e)
{
    struct render_context_op_submit_cmd_request req = {
        .header.op = RENDER_CONTEXT_OP_SUBMIT_CMD, .size = e->size,
    };
    size_t inline_size = e->size < sizeof(req.cmd) ? e->size : sizeof(req.cmd);
    memcpy(req.cmd, e->data, inline_size);
    send_plain(w, &req, sizeof(req));
    if (e->size > sizeof(req.cmd)) send_plain(w, e->data + sizeof(req.cmd), e->size - sizeof(req.cmd));
    e->size = 0;
}
static void fence(struct gpud_wire *w, atomic_uint *timeline, unsigned ring, uint32_t seq)
{
    struct render_context_op_submit_fence_request req = {
        .header.op = RENDER_CONTEXT_OP_SUBMIT_FENCE, .ring_index = ring, .seqno = seq,
    };
    send_plain(w, &req, sizeof(req));
    struct timespec start, now, delay = { .tv_nsec = 1000000 };
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (atomic_load_explicit(timeline + ring, memory_order_acquire) != seq) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        CHECK(now.tv_sec - start.tv_sec < 5);
        nanosleep(&delay, NULL);
    }
}
static int create_blob(struct gpud_wire *w, uint32_t id, uint64_t blob, uint64_t bytes)
{
    struct render_context_op_create_resource_request req = {
        .header.op = RENDER_CONTEXT_OP_CREATE_RESOURCE, .res_id = id,
        .blob_id = blob, .blob_size = bytes, .blob_flags = 1,
    };
    send_plain(w, &req, sizeof(req));
    struct render_context_op_create_resource_reply reply;
    int fds[GPUD_RENDER_MAX_FDS]; unsigned count;
    CHECK(gpud_wire_recv(w, &reply, sizeof(reply), fds, &count) == sizeof(reply));
    if (reply.fd_type == VIRGL_RESOURCE_FD_INVALID) { CHECK(count == 0); return -1; }
    CHECK(reply.fd_type == VIRGL_RESOURCE_FD_SHM && count == 1);
    struct stat st;
    CHECK(fstat(fds[0], &st) == 0 && (uint64_t)st.st_size >= bytes);
    CHECK((st.st_size % PAGE_BYTES) == 0);
    return fds[0];
}
static void seek_reply(struct encoder *e) { command(e, 179, false); u64(e, 0); }
static void result_ok(unsigned char *reply, uint32_t op)
{ CHECK(load32(reply) == op && load32(reply + 4) == 0); }

#ifdef PS5WL_GPUD_TEST_RENDER_CLOSE
static atomic_uint *init_test_context(struct gpud_wire *ctx)
{
    int fd = memfd_create("render-close-timelines", 0);
    CHECK(fd >= 0 && ftruncate(fd, PAGE_BYTES) == 0);
    atomic_uint *timeline = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(timeline != MAP_FAILED);
    struct render_context_op_init_request init = {
        .header.op = RENDER_CONTEXT_OP_INIT, .flags = 4, .shmem_size = PAGE_BYTES,
    };
    CHECK(gpud_wire_send(ctx, &init, sizeof(init), &fd, 1));
    close(fd);
    return timeline;
}

static void check_control_close_lane(struct gpud_wire *client, int gate)
{
    struct render_client_op_create_context_request create = {
        .header.op = RENDER_CLIENT_OP_CREATE_CONTEXT,
        .ctx_id = 18, .ctx_name = "render-close-gated",
    };
    struct render_client_op_create_context_reply created;
    int fds[GPUD_RENDER_MAX_FDS];
    unsigned count;
    send_plain(client, &create, sizeof(create));
    CHECK(gpud_wire_recv(client, &created, sizeof(created), fds, &count) == sizeof(created));
    CHECK(created.ok && count == 1);
    struct gpud_wire old = { .fd = fds[0], .stream = client->stream };
    atomic_uint *timeline = init_test_context(&old);
    fence(&old, timeline, 0, 1);
    struct render_client_op_destroy_context_request destroy = {
        .header.op = RENDER_CLIENT_OP_DESTROY_CONTEXT, .ctx_id = create.ctx_id,
    };
    send_plain(client, &destroy, sizeof(destroy));
    strcpy(create.ctx_name, "render-close-replacement");
    send_plain(client, &create, sizeof(create));
    struct pollfd ready = { .fd = client->fd, .events = POLLIN };
    CHECK(poll(&ready, 1, 1500) == 1 && (ready.revents & POLLIN));
    CHECK(gpud_wire_recv(client, &created, sizeof(created), fds, &count) == sizeof(created));
    CHECK(created.ok && count == 1);
    char byte;
    CHECK(recv(old.fd, &byte, 1, MSG_DONTWAIT) == 0);
    struct gpud_wire next = { .fd = fds[0], .stream = client->stream };
    atomic_uint *replacement = init_test_context(&next);
    fence(&next, replacement, 0, 2);

    struct render_client_op_reset_request reset = { .header.op = RENDER_CLIENT_OP_RESET };
    struct gpud_render_capset_request caps = { .op = GPUD_RENDER_GET_CAPSET, .capset_id = 4 };
    send_plain(client, &reset, sizeof(reset));
    send_plain(client, &caps, sizeof(caps));
    CHECK(poll(&ready, 1, 100) == 0); /* RESET still drains closing generations. */
    CHECK(write(gate, "\1", 1) == 1);
    CHECK(poll(&ready, 1, 1500) == 1 && (ready.revents & POLLIN));
    unsigned char cap_data[4096];
    CHECK(gpud_wire_recv(client, cap_data, sizeof(cap_data), fds, &count) >
          (ssize_t)sizeof(struct gpud_render_capset_reply) && !count);
    close(next.fd);
    munmap(replacement, PAGE_BYTES);
    close(old.fd);
    munmap(timeline, PAGE_BYTES);
    puts("PASS closing Venus generation does not block replacement control frame");
}
#endif

/* A disappearing guest leaves its Vulkan device live at context teardown.
 * Exercise vkr's implicit vkDeviceWaitIdle/vkDestroyDevice on every cycle. */
static void churn_retire(void *opaque, uint32_t ring, uint64_t fence_id)
{
    if (ring == 0)
        atomic_store_explicit((atomic_uint *)opaque, (unsigned)fence_id, memory_order_release);
}

static void churn_submit(uint32_t ctx, struct encoder *e)
{
    CHECK(gpud_core_submit(ctx, e->data, e->size));
    e->size = 0;
}

static void churn_fence(uint32_t ctx, atomic_uint *completed, unsigned seq)
{
    CHECK(gpud_core_fence(ctx, 0, 0, seq));
    struct timespec start, now, delay = { .tv_nsec = 1000000 };
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (atomic_load_explicit(completed, memory_order_acquire) != seq) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        CHECK(now.tv_sec - start.tv_sec < 5);
        nanosleep(&delay, NULL);
    }
}

static volatile sig_atomic_t churn_stop;
static void churn_signal(int signum) { (void)signum; churn_stop = 1; }

static void churn_devices(const char *vtest_path, const char *render_path, unsigned cycles)
{
    struct ps5wl_gpud_config config = {
        .vtest_path = vtest_path, .render_path = render_path, .max_ctx = 64,
    };
    CHECK(ps5wl_gpud_start(&config) == 0);
    signal(SIGTERM, churn_signal);
    signal(SIGINT, churn_signal);
    for (unsigned i = 1; i <= cycles && !churn_stop; i++) {
        atomic_uint completed = 0;
        char name[32];
        snprintf(name, sizeof(name), "device-churn-%u", i);
        uint32_t ctx = gpud_core_context_create(name, churn_retire, NULL, &completed, false);
        CHECK(ctx != 0);
        uint32_t res_id = gpud_core_new_resource_id();
        CHECK(res_id != 0);
        struct gpud_blob blob;
        CHECK(gpud_core_blob(ctx, res_id, 0, PAGE_BYTES, 1, &blob));
        CHECK(blob.fd >= 0);
        unsigned char *reply = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, blob.fd, 0);
        CHECK(reply != MAP_FAILED);
        close(blob.fd);
        struct encoder e = {0};
        command(&e, 178, false); u64(&e, 1); u32(&e, res_id); u64(&e, 0); u64(&e, PAGE_BYTES);
        command(&e, 0, true); u64(&e, 1); u32(&e, 1); u64(&e, 0); u32(&e, 0);
        u64(&e, 1); u32(&e, 0); u64(&e, 0); u64(&e, 0); u32(&e, 0);
        u64(&e, 0); u32(&e, 0); u32(&e, (1u << 22) | (1u << 12));
        u32(&e, 0); u64(&e, 0); u32(&e, 0); u64(&e, 0);
        u64(&e, 0); u64(&e, 1); u64(&e, 1);
        churn_submit(ctx, &e); churn_fence(ctx, &completed, 1); result_ok(reply, 0);
        seek_reply(&e); command(&e, 2, true); u64(&e, 1); u64(&e, 1);
        u32(&e, 1); u64(&e, 1); u64(&e, 2);
        churn_submit(ctx, &e); churn_fence(ctx, &completed, 2); result_ok(reply, 2);
        CHECK(load32(reply + 16) == 1 && load64(reply + 28) == 2);
        seek_reply(&e); command(&e, 11, true); u64(&e, 2); u64(&e, 1);
        u32(&e, 3); u64(&e, 0); u32(&e, 0); u32(&e, 1); u64(&e, 1);
        u32(&e, 2); u64(&e, 0); u32(&e, 0); u32(&e, 0); u32(&e, 1); u64(&e, 1); u32(&e, 0x3f800000);
        u32(&e, 0); u64(&e, 0); u32(&e, 0); u64(&e, 0); u64(&e, 0);
        u64(&e, 0); u64(&e, 1); u64(&e, 3);
        churn_submit(ctx, &e); churn_fence(ctx, &completed, 3); result_ok(reply, 11);
        gpud_core_context_destroy(ctx);
        CHECK(munmap(reply, PAGE_BYTES) == 0);
        if (i % 100 == 0) { printf("VENUS_DEVICE_CHURN completed=%u\n", i); fflush(stdout); }
    }
    while (!churn_stop) usleep(10000);
    CHECK(ps5wl_gpud_stop(5000) == 0);
}

/* Fences on a queue's own ring (ring_idx > 0) retire on that queue's sync thread, which calls the core's retire hook directly instead of waking the
 * context's fence thread through the wake socket. Retire a burst of them and check each one ran on a "vkr-queue-" thread, in submission order. */
struct sync_retired {
    pthread_mutex_t lock;
    atomic_uint ring0;
    unsigned ring1, from_sync;
    uint64_t last;
    bool in_order;
};
static void sync_retire(void *opaque, uint32_t ring, uint64_t fence_id)
{
    struct sync_retired *s = opaque;
    if (ring == 0) {
        atomic_store_explicit(&s->ring0, (unsigned)fence_id, memory_order_release);
        return;
    }
    char name[32] = "";
    pthread_getname_np(pthread_self(), name, sizeof(name));
    pthread_mutex_lock(&s->lock);
    s->ring1++;
    if (!strncmp(name, "vkr-queue-", 10)) s->from_sync++;
    if (fence_id != s->last + 1) s->in_order = false;
    s->last = fence_id;
    pthread_mutex_unlock(&s->lock);
}

static void sync_retire_test(const char *vtest_path, const char *render_path, unsigned fences)
{
    struct ps5wl_gpud_config config = {
        .vtest_path = vtest_path, .render_path = render_path, .max_ctx = 8,
    };
    CHECK(ps5wl_gpud_start(&config) == 0);
    struct sync_retired state = { .lock = PTHREAD_MUTEX_INITIALIZER, .in_order = true };
    atomic_init(&state.ring0, 0);
    uint32_t ctx = gpud_core_context_create("sync-retire", sync_retire, NULL, &state, false);
    CHECK(ctx != 0);
    uint32_t res_id = gpud_core_new_resource_id();
    struct gpud_blob blob;
    CHECK(res_id != 0 && gpud_core_blob(ctx, res_id, 0, PAGE_BYTES, 1, &blob));
    unsigned char *reply = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, blob.fd, 0);
    CHECK(reply != MAP_FAILED);
    close(blob.fd);
    struct encoder e = {0};
    command(&e, 178, false); u64(&e, 1); u32(&e, res_id); u64(&e, 0); u64(&e, PAGE_BYTES);
    command(&e, 0, true); u64(&e, 1); u32(&e, 1); u64(&e, 0); u32(&e, 0);
    u64(&e, 1); u32(&e, 0); u64(&e, 0); u64(&e, 0); u32(&e, 0);
    u64(&e, 0); u32(&e, 0); u32(&e, (1u << 22) | (1u << 12));
    u32(&e, 0); u64(&e, 0); u32(&e, 0); u64(&e, 0);
    u64(&e, 0); u64(&e, 1); u64(&e, 1);
    churn_submit(ctx, &e); churn_fence(ctx, &state.ring0, 1); result_ok(reply, 0);
    seek_reply(&e); command(&e, 2, true); u64(&e, 1); u64(&e, 1);
    u32(&e, 1); u64(&e, 1); u64(&e, 2);
    churn_submit(ctx, &e); churn_fence(ctx, &state.ring0, 2); result_ok(reply, 2);
    seek_reply(&e); command(&e, 11, true); u64(&e, 2); u64(&e, 1);
    u32(&e, 3); u64(&e, 0); u32(&e, 0); u32(&e, 1); u64(&e, 1);
    u32(&e, 2); u64(&e, 0); u32(&e, 0); u32(&e, 0); u32(&e, 1); u64(&e, 1); u32(&e, 0x3f800000);
    u32(&e, 0); u64(&e, 0); u32(&e, 0); u64(&e, 0); u64(&e, 0);
    u64(&e, 0); u64(&e, 1); u64(&e, 3);
    churn_submit(ctx, &e); churn_fence(ctx, &state.ring0, 3); result_ok(reply, 11);
    /* vkGetDeviceQueue2(device 3, {flags 0, family 0, index 0, timeline ring 1}, queue id 4) */
    command(&e, 155, false); u64(&e, 3);
    u64(&e, 1); u32(&e, 1000145003);
    u64(&e, 1); u32(&e, 1000384005); u64(&e, 0); u32(&e, 1);
    u32(&e, 0); u32(&e, 0); u32(&e, 0);
    u64(&e, 1); u64(&e, 4);
    churn_submit(ctx, &e); churn_fence(ctx, &state.ring0, 4);
    for (unsigned i = 1; i <= fences; i++) CHECK(gpud_core_fence(ctx, 0, 1, i));
    struct timespec start, now, delay = { .tv_nsec = 1000000 };
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        pthread_mutex_lock(&state.lock);
        const unsigned done = state.ring1;
        pthread_mutex_unlock(&state.lock);
        if (done >= fences) break;
        clock_gettime(CLOCK_MONOTONIC, &now);
        CHECK(now.tv_sec - start.tv_sec < 10);
        nanosleep(&delay, NULL);
    }
    pthread_mutex_lock(&state.lock);
    printf("SYNC_RETIRE fences=%u retired=%u on_sync_thread=%u in_order=%u\n", fences, state.ring1, state.from_sync, state.in_order);
    CHECK(state.ring1 == fences && state.from_sync == fences && state.in_order);
    pthread_mutex_unlock(&state.lock);
    /* One fence at a time: submit to retire, as the vtest layer sees it (not asserted; it is the number the direct retire is for). */
    uint64_t lat[200];
    for (unsigned i = 0; i < 200; i++) {
        const unsigned want = fences + 1 + i;
        clock_gettime(CLOCK_MONOTONIC, &start);
        CHECK(gpud_core_fence(ctx, 0, 1, want));
        while (__atomic_load_n(&state.ring1, __ATOMIC_ACQUIRE) < want) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            CHECK(now.tv_sec - start.tv_sec < 10);
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        lat[i] = (uint64_t)(now.tv_sec - start.tv_sec) * 1000000000u + (uint64_t)(now.tv_nsec - start.tv_nsec);
    }
    for (unsigned i = 1; i < 200; i++)
        for (unsigned j = i; j && lat[j - 1] > lat[j]; j--) { uint64_t t = lat[j]; lat[j] = lat[j - 1]; lat[j - 1] = t; }
    printf("SYNC_RETIRE_LATENCY serial=200 p50_us=%.1f p90_us=%.1f\n", lat[100] / 1000., lat[180] / 1000.);
    gpud_core_context_destroy(ctx);
    CHECK(munmap(reply, PAGE_BYTES) == 0);
    CHECK(ps5wl_gpud_stop(5000) == 0);
}


int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "--churn")) {
        churn_devices(argv[2], argv[3], (unsigned)strtoul(argv[4], NULL, 10));
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "--sync-retire")) {
        sync_retire_test(argv[2], argv[3], (unsigned)strtoul(argv[4], NULL, 10));
        return 0;
    }
    bool close_lane = false;
#ifdef PS5WL_GPUD_TEST_RENDER_CLOSE
    close_lane = argc == 3 && !strcmp(argv[2], "--close-lane");
#endif
    CHECK((argc == 2 || close_lane) && (!strcmp(argv[1], "stream") || !strcmp(argv[1], "seqpacket")));
    CHECK(setenv("PS5WL_RENDER_TRANSPORT", argv[1], 1) == 0);
#ifdef PS5WL_GPUD_TEST_RENDER_CLOSE
    int gate[2];
    if (close_lane) {
        char gate_fd[24];
        CHECK(pipe(gate) == 0);
        snprintf(gate_fd, sizeof(gate_fd), "%d", gate[0]);
        CHECK(setenv("GPUD_HOST_TEST_RENDER_CLOSE_GATE", gate_fd, 1) == 0);
    }
#endif
    char dir[] = "/tmp/ps5wl-render-XXXXXX";
    CHECK(mkdtemp(dir));
    char render_path[108], vtest_path[108];
    snprintf(render_path, sizeof(render_path), "%s/render", dir);
    snprintf(vtest_path, sizeof(vtest_path), "%s/vtest", dir);
    struct ps5wl_gpud_config config = { .render_path = render_path, .vtest_path = vtest_path,
        .max_ctx = 8 };
    CHECK(ps5wl_gpud_start(&config) == 0);
    struct gpud_wire client = { .fd = socket(AF_UNIX, !strcmp(argv[1], "stream") ? SOCK_STREAM : SOCK_SEQPACKET, 0),
                                .stream = !strcmp(argv[1], "stream") };
    CHECK(client.fd >= 0);
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strcpy(addr.sun_path, render_path);
    CHECK(connect(client.fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    struct render_client_op_init_request init = { .header.op = RENDER_CLIENT_OP_INIT };
    send_plain(&client, &init, sizeof(init));
    struct gpud_render_capset_request caps = { .op = GPUD_RENDER_GET_CAPSET, .capset_id = 4 };
    send_plain(&client, &caps, sizeof(caps));
    unsigned char cap_data[4096]; int fds[GPUD_RENDER_MAX_FDS]; unsigned count;
    ssize_t cap_size = gpud_wire_recv(&client, cap_data, sizeof(cap_data), fds, &count);
    CHECK(cap_size > (ssize_t)sizeof(struct gpud_render_capset_reply) && !count);
    struct gpud_render_capset_reply cap_reply;
    memcpy(&cap_reply, cap_data, sizeof(cap_reply));
    CHECK(cap_reply.capset_id == 4 && cap_reply.version == 0 && cap_reply.size == cap_size - sizeof(cap_reply));
#ifdef PS5WL_GPUD_TEST_RENDER_CLOSE
    if (close_lane) {
        check_control_close_lane(&client, gate[1]);
        close(client.fd);
        CHECK(ps5wl_gpud_stop(5000) == 0);
        close(gate[0]); close(gate[1]);
        CHECK(rmdir(dir) == 0);
        return 0;
    }
#endif
    struct render_client_op_create_context_request create = {
        .header.op = RENDER_CLIENT_OP_CREATE_CONTEXT, .ctx_id = 17, .ctx_name = "render-host-test",
    };
    send_plain(&client, &create, sizeof(create));
    struct render_client_op_create_context_reply created;
    CHECK(gpud_wire_recv(&client, &created, sizeof(created), fds, &count) == sizeof(created));
    CHECK(created.ok && count == 1);
    struct gpud_wire ctx = { .fd = fds[0], .stream = client.stream };
    int timeline_fd = memfd_create("render-timelines", 0);
    CHECK(timeline_fd >= 0 && ftruncate(timeline_fd, PAGE_BYTES) == 0);
    atomic_uint *timeline = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, timeline_fd, 0);
    CHECK(timeline != MAP_FAILED);
    memset(timeline, 0, PAGE_BYTES);
    struct render_context_op_init_request ci = {
        .header.op = RENDER_CONTEXT_OP_INIT, .flags = 4, .shmem_size = PAGE_BYTES,
    };
    CHECK(gpud_wire_send(&ctx, &ci, sizeof(ci), &timeline_fd, 1)); /* no eventfd */
    close(timeline_fd);
    /* A second supervisor reuses guest context id 17 but stalls before INIT.
     * It must neither block this client nor keep shutdown waiting forever. */
    struct gpud_wire stalled = { .fd = socket(AF_UNIX, client.stream ? SOCK_STREAM : SOCK_SEQPACKET, 0),
                                 .stream = client.stream };
    CHECK(stalled.fd >= 0 && connect(stalled.fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    send_plain(&stalled, &init, sizeof(init));
    send_plain(&stalled, &create, sizeof(create));
    CHECK(gpud_wire_recv(&stalled, &created, sizeof(created), fds, &count) == sizeof(created));
    CHECK(created.ok && count == 1);
    int stalled_ctx = fds[0];
    int reply_fd = create_blob(&ctx, 1, 0, PAGE_BYTES - 1); /* tests 16-KiB rounding */
    unsigned char *reply = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, reply_fd, 0);
    CHECK(reply != MAP_FAILED); close(reply_fd);
    struct encoder e = {0};
    command(&e, 178, false); u64(&e, 1); u32(&e, 1); u64(&e, 0); u64(&e, PAGE_BYTES);
    /* vkCreateInstance: instance id 1, API 1.1, no extensions/layers. */
    command(&e, 0, true); u64(&e, 1); u32(&e, 1); u64(&e, 0); u32(&e, 0);
    u64(&e, 1); u32(&e, 0); u64(&e, 0); u64(&e, 0); u32(&e, 0);
    u64(&e, 0); u32(&e, 0); u32(&e, (1u << 22) | (1u << 12));
    u32(&e, 0); u64(&e, 0); u32(&e, 0); u64(&e, 0);
    u64(&e, 0); u64(&e, 1); u64(&e, 1);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 1); result_ok(reply, 0);
    /* Enumerate one physical device and assign object id 2. */
    /* More than 256 bytes exercises upstream's second-record overflow path. */
    for (unsigned i = 0; i < 20; i++) seek_reply(&e);
    seek_reply(&e); command(&e, 2, true); u64(&e, 1); u64(&e, 1); u32(&e, 1); u64(&e, 1); u64(&e, 2);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 2); result_ok(reply, 2);
    CHECK(load32(reply + 16) == 1 && load64(reply + 28) == 2);
    seek_reply(&e); command(&e, 8, true); u64(&e, 2); u64(&e, 1); u64(&e, 32); u64(&e, 16);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 3);
    CHECK(load32(reply) == 8 && load32(reply + 12) > 0 && load32(reply + 12) <= 32);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < load32(reply + 12); i++)
        if ((load32(reply + 24 + i * 8) & 6u) == 6u) { type = i; break; }
    CHECK(type != UINT32_MAX);
    /* vkCreateDevice: one queue in family zero, no extensions/features. */
    seek_reply(&e); command(&e, 11, true); u64(&e, 2); u64(&e, 1);
    u32(&e, 3); u64(&e, 0); u32(&e, 0); u32(&e, 1); u64(&e, 1);
    u32(&e, 2); u64(&e, 0); u32(&e, 0); u32(&e, 0); u32(&e, 1); u64(&e, 1); u32(&e, 0x3f800000);
    u32(&e, 0); u64(&e, 0); u32(&e, 0); u64(&e, 0); u64(&e, 0);
    u64(&e, 0); u64(&e, 1); u64(&e, 3);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 4); result_ok(reply, 11);
    seek_reply(&e); command(&e, 21, true); u64(&e, 3); u64(&e, 1);
    u32(&e, 5); u64(&e, 0); u64(&e, MEMORY_BYTES); u32(&e, type);
    u64(&e, 0); u64(&e, 1); u64(&e, 4);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 5); result_ok(reply, 21);
    int blob_fd = create_blob(&ctx, 2, 4, MEMORY_BYTES);
    CHECK(blob_fd >= 0);
    unsigned char *memory = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, blob_fd, 0);
    CHECK(memory != MAP_FAILED);
    for (size_t i = 0; i < PAGE_BYTES; i++) memory[i] = (unsigned char)i;
    fence(&ctx, timeline, 0, 6);
    for (size_t i = 0; i < PAGE_BYTES; i++) CHECK(memory[i] == (unsigned char)i);
    /* Above validates shared host-pointer blob export, not GPU execution. */
    command(&e, 22, false); u64(&e, 3); u64(&e, 4); u64(&e, 0);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 7);
    /* Freeing Vulkan memory must not release the exported resource's charge. */
    CHECK(create_blob(&ctx, 3, 0, MEMORY_BYTES) == -1);
    /* The export and resource must outlive VkDeviceMemory's own host mapping. */
    CHECK(munmap(memory, PAGE_BYTES) == 0);
    memory = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, blob_fd, 0);
    CHECK(memory != MAP_FAILED); close(blob_fd);
    for (size_t i = 0; i < PAGE_BYTES; i++) CHECK(memory[i] == (unsigned char)i);
    /* Make vkr WRITE through the retained resource alias after vkFreeMemory.
     * Merely reading our client mapping would miss a dangling server alias. */
    command(&e, 178, false); u64(&e, 1); u32(&e, 2); u64(&e, 0); u64(&e, PAGE_BYTES);
    command(&e, 2, true); u64(&e, 1); u64(&e, 1); u32(&e, 0); u64(&e, 0);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 8);
    result_ok(memory, 2); CHECK(load32(memory + 16) > 0);
    command(&e, 178, false); u64(&e, 1); u32(&e, 1); u64(&e, 0); u64(&e, PAGE_BYTES);
    command(&e, 12, false); u64(&e, 3); u64(&e, 0);
    command(&e, 1, false); u64(&e, 1); u64(&e, 0);
    submit(&ctx, &e); fence(&ctx, timeline, 0, 9);
    struct render_context_op_destroy_resource_request unref = { .header.op = RENDER_CONTEXT_OP_DESTROY_RESOURCE, .res_id = 2 };
    send_plain(&ctx, &unref, sizeof(unref));
    /* Resource UNREF, not vkFreeMemory, now makes quota available again. */
    int quota_fd = create_blob(&ctx, 3, 0, MEMORY_BYTES);
    CHECK(quota_fd >= 0); close(quota_fd);
    printf("render %s: host quota=%u retained=%u, INVALID before UNREF, success after UNREF PASS\n",
           argv[1], HOST_QUOTA, MEMORY_BYTES);
    unref.res_id = 3; send_plain(&ctx, &unref, sizeof(unref));
    unref.res_id = 1; send_plain(&ctx, &unref, sizeof(unref));
    close(ctx.fd);
    struct render_client_op_destroy_context_request destroy = { .header.op = RENDER_CLIENT_OP_DESTROY_CONTEXT, .ctx_id = 17 };
    send_plain(&client, &destroy, sizeof(destroy));
    close(client.fd);
    CHECK(ps5wl_gpud_stop(5000) == 0);
    close(stalled_ctx); close(stalled.fd);
    munmap(memory, PAGE_BYTES); munmap(reply, PAGE_BYTES); munmap(timeline, PAGE_BYTES);
    CHECK(rmdir(dir) == 0);
    printf("render %s: Venus instance/device, retained host-pointer SHM blob, timeline seqno=9 PASS\n", argv[1]);
    return 0;
}
