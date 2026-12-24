/* Real Venus contexts torn down in bursts: the vkr_context_destroy order of patches 0159 (ring monitor before the rings and ring_mutex) and 0162 (submit gate
 * after the ring threads), in the real code instead of the model of vkr-teardown-order.c.
 *
 * Each of N threads builds a real context (vkr_context_create: the pinned libvulkan loader is dlopened, no instance is made), imports a shared-memory resource for the ring
 * through the real import path, creates a ring on it exactly as vkCreateRingMESA does, starts a ring monitor with a period of a few microseconds (the monitor thread
 * locks ring_mutex on every wake), starts the ring thread (which starts the stream workers), and writes empty vkQueueBindSparse commands on a fake device and queue:
 * each takes the submit gate (alias_mutex) on the ring thread.  The threads meet at a barrier with commands still queued and destroy their contexts at once (the console
 * closes 8 to 15 within 340 ms).  Under ThreadSanitizer the pre-0159 order is a lock of a destroyed ring_mutex by the monitor and the pre-0162 order a lock of a destroyed alias_mutex
 * by the ring thread; the patched order is clean.  Needs the PS5 variant of the renderer (the submit gate is PS5 code): built by the venus-context-teardown meson test
 * with -DPS5WL_PS5=1 and tests/host-ps5-stubs; exits 77 (skipped) when libvulkan cannot be loaded.
 *   setarch -R env LD_PRELOAD=tsan-c11-shim.so venus-context-teardown-test [contexts rounds]      (default 12 contexts, 40 rounds) */
#define _GNU_SOURCE
#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_queue.h"
#include "vkr_ring.h"
#include "vkr_transport.h"

#include <assert.h>
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { RING_BYTES = 128 * 1024, CTRL_BYTES = 16, REPLY_BYTES = 4096, ID_DEV = 90, ID_QUEUE = 91, RES_RING = 5, COMMANDS = 300 };

static atomic_uint submits;
static VKAPI_ATTR VkResult VKAPI_CALL fake_bind_sparse(VkQueue queue, uint32_t count, const VkBindSparseInfo *infos, VkFence fence)
{
    (void)queue; (void)count; (void)infos; (void)fence;
    atomic_fetch_add(&submits, 1);
    return VK_SUCCESS;
}
static void retire(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id) { (void)ctx_id; (void)ring_idx; (void)fence_id; }

struct wire { uint8_t bytes[64]; size_t n; };
static void put32(struct wire *w, uint32_t v) { memcpy(w->bytes + w->n, &v, 4); w->n += 4; }
static void put64(struct wire *w, uint64_t v) { memcpy(w->bytes + w->n, &v, 8); w->n += 8; }
/* an empty vkQueueBindSparse: command type, flags, queue id, no bind infos, no fence */
static struct wire bind_sparse(void)
{
    struct wire w = { .n = 0 };
    put32(&w, VK_COMMAND_TYPE_vkQueueBindSparse_EXT);
    put32(&w, 0);
    put64(&w, ID_QUEUE);
    put32(&w, 0);
    put64(&w, 0);
    put64(&w, 0);
    return w;
}

static void object(struct vkr_object *o, VkObjectType type, uint64_t id, uint64_t handle)
{
    o->type = type;
    o->id = id;
    o->handle.u64 = handle;
}

struct shared {
    pthread_barrier_t ready, go;
    unsigned rounds;
    atomic_uint skipped, destroyed, monitors;
};
struct job {
    struct shared *shared;
    uint32_t ctx_id;
};

/* A context with a ring on a shared-memory resource, a ring monitor, a device and a queue; `COMMANDS` commands written and not waited for. */
static struct vkr_context *build_context(uint32_t ctx_id, struct vkr_ring **ring_out, uint32_t *tail_out)
{
    struct vkr_context *ctx = vkr_context_create(ctx_id, retire, 4, "test");
    if (!ctx) return NULL;
    const size_t size = CTRL_BYTES + RING_BYTES + REPLY_BYTES;
    const int fd = memfd_create("venus-context-teardown", 0);
    assert(fd >= 0 && ftruncate(fd, (off_t)size) == 0);
    assert(vkr_context_import_resource(ctx, RES_RING, VIRGL_RESOURCE_FD_SHM, fd, size)); /* takes the descriptor */
    const struct vkr_resource *res = vkr_context_get_resource(ctx, RES_RING);
    assert(res);

    struct vkr_device *dev = calloc(1, sizeof(*dev));
    object(&dev->base, VK_OBJECT_TYPE_DEVICE, ID_DEV, 1);
    dev->proc_table = (struct vn_device_proc_table){ .QueueBindSparse = fake_bind_sparse };
    assert(mtx_init(&dev->object_mutex, mtx_plain) == thrd_success);
    list_inithead(&dev->objects);
    vkr_context_add_object(ctx, &dev->base);
    struct vkr_queue *queue = calloc(1, sizeof(*queue));
    object(&queue->base, VK_OBJECT_TYPE_QUEUE, ID_QUEUE, 92);
    queue->context = ctx;
    queue->device = dev;
    assert(mtx_init(&queue->vk_mutex, mtx_plain) == thrd_success);
    vkr_context_add_object(ctx, &queue->base);

    struct vkr_ring_layout layout = {
        .resource = res, .head = {0, 4}, .tail = {4, 8}, .status = {8, 12},
        .buffer = {CTRL_BYTES, CTRL_BYTES + RING_BYTES}, .extra = {12, 16},
    };
    struct vkr_ring *ring = vkr_ring_create(&layout, ctx, UINT64_C(1) << 40);
    assert(ring);
    ring->id = 7;
    vkr_cs_encoder_set_stream(&ring->encoder, res, CTRL_BYTES + RING_BYTES, REPLY_BYTES);
    mtx_lock(&ctx->ring_mutex);
    list_addtail(&ring->head, &ctx->rings);
    mtx_unlock(&ctx->ring_mutex);
    assert(vkr_context_ring_monitor_init(ctx, 5));   /* the monitor wakes every 5 us and locks ring_mutex */
    ring->monitor = true;
    vkr_ring_start(ring);
    /* No pause here: a monitor stopped before its thread first ran is a case of the handshake (patch 0165), and the burst below reaches it as often as the load allows. */

    uint32_t tail = 0;
    const struct wire cmd = bind_sparse();
    for (unsigned i = 0; i < COMMANDS; i++) {
        while ((uint32_t)(tail + cmd.n - vkr_ring_load_head(ring)) > RING_BYTES) sched_yield();
        uint8_t *buffer = (uint8_t *)res->u.data + CTRL_BYTES;
        for (size_t b = 0; b < cmd.n; b++) buffer[(tail + b) & (RING_BYTES - 1)] = cmd.bytes[b];
        tail += (uint32_t)cmd.n;
        atomic_store((atomic_uint *)ring->control.tail, tail);
    }
    *ring_out = ring;
    *tail_out = tail;
    return ctx;
}

/* Threads of the process whose name starts with "vkr-ringmon": the ring monitor(s) (vkr 0207: one for every context). */
static unsigned ring_monitor_threads(void)
{
    unsigned n = 0;
    DIR *tasks = opendir("/proc/self/task");
    if (!tasks) return 0;
    for (struct dirent *t; (t = readdir(tasks)); ) {
        char path[64], name[32] = "";
        snprintf(path, sizeof(path), "/proc/self/task/%s/comm", t->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(name, sizeof(name), f) && !strncmp(name, "vkr-ringmon", 11)) n++;
        fclose(f);
    }
    closedir(tasks);
    return n;
}

static void *burst_thread(void *arg)
{
    struct job *job = arg;
    for (unsigned round = 0; round < job->shared->rounds; round++) {
        struct vkr_ring *ring = NULL;
        uint32_t tail = 0;
        struct vkr_context *ctx = build_context(job->ctx_id, &ring, &tail);
        if (!ctx) atomic_fetch_add(&job->shared->skipped, 1);
        pthread_barrier_wait(&job->shared->ready);
        if (!ctx) {
            pthread_barrier_wait(&job->shared->go);
            continue;
        }
        if (job->ctx_id == 100) {                        /* every context of the round is built, each with its ring monitored */
            const unsigned seen = ring_monitor_threads();
            if (seen > atomic_load(&job->shared->monitors)) atomic_store(&job->shared->monitors, seen);
        }
        pthread_barrier_wait(&job->shared->go);         /* every context destroyed at once, commands still queued */
        vkr_context_destroy(ctx);
        atomic_fetch_add(&job->shared->destroyed, 1);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const unsigned contexts = argc > 1 ? (unsigned)atoi(argv[1]) : 12;
    const unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 40;
    assert(contexts >= 2 && contexts <= 64 && rounds);
    struct shared shared = { .rounds = rounds };
    pthread_barrier_init(&shared.ready, NULL, contexts);
    pthread_barrier_init(&shared.go, NULL, contexts);
    pthread_t threads[64];
    struct job jobs[64];
    for (unsigned i = 0; i < contexts; i++) {
        jobs[i] = (struct job){ &shared, 100 + i };
        assert(pthread_create(&threads[i], NULL, burst_thread, &jobs[i]) == 0);
    }
    for (unsigned i = 0; i < contexts; i++) pthread_join(threads[i], NULL);
    if (atomic_load(&shared.skipped)) {
        puts("venus-context-teardown: SKIP (libvulkan could not be loaded)");
        return 77;
    }
    assert(atomic_load(&shared.destroyed) == contexts * rounds);
    if (atomic_load(&shared.monitors) != 1) {
        fprintf(stderr, "venus-context-teardown: %u ring monitor threads for %u monitored contexts (want one for all)\n", atomic_load(&shared.monitors), contexts);
        return 1;
    }
    printf("venus-context-teardown: %u rounds of %u concurrent context teardowns passed (%u submits ran)\n", rounds, contexts, atomic_load(&submits));
    return 0;
}
