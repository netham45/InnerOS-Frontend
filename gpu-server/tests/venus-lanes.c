#define _POSIX_C_SOURCE 200809L
#include "venus_lanes.h"
#include "vkr_command_buffer.h"
#include "vkr_device.h"
#include "vkr_ring.h"
#include "vkr_transport.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

struct trace {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    bool release_first;
    unsigned finished, entered;
    unsigned completed[6], ncompleted;
    uint32_t heads[300];
    atomic_uint nheads;
    unsigned commits, dropped;
};
struct action {
    struct trace *trace;
    unsigned id;
    bool hold, fail;
};

static void run(void *data)
{
    const struct action *a = data;
    struct trace *t = a->trace;
    pthread_mutex_lock(&t->mutex);
    t->entered |= 1u << a->id;
    pthread_cond_broadcast(&t->cond);
    while (a->hold && !t->release_first) pthread_cond_wait(&t->cond, &t->mutex);
    assert(t->ncompleted < 6);
    t->completed[t->ncompleted++] = a->id;
    t->finished |= 1u << a->id;
    pthread_cond_broadcast(&t->cond);
    pthread_mutex_unlock(&t->mutex);
}

static bool commit_action(void *data, bool publish)
{
    const struct action *a = data;
    if (publish) a->trace->commits++;
    else a->trace->dropped++;
    return !a->fail;
}

static void publish(void *data, uint32_t head)
{
    struct trace *t = data;
    unsigned i = atomic_load_explicit(&t->nheads, memory_order_relaxed);
    assert(i < 300);
    t->heads[i] = head;
    atomic_store_explicit(&t->nheads, i + 1, memory_order_release);
}

struct drain_arg { struct venus_lanes *q; struct trace *t; bool ok; };
static void *drain_thread(void *arg)
{
    struct drain_arg *a = arg;
    a->ok = venus_lanes_drain(a->q, a->t, publish);
    return NULL;
}

static struct action *add(struct venus_lanes *q, enum venus_lane_family family,
                          const void *pool, struct trace *t, unsigned id,
                          bool hold, bool fail, bool exclusive)
{
    struct action *a = venus_lanes_record(q, family, pool, exclusive, sizeof(*a), run, commit_action);
    assert(a);
    *a = (struct action){t, id, hold, fail};
    return a;
}

static void test_parallel(enum venus_lane_family family, bool fail_first)
{
    int pool_a, pool_b;
    struct venus_lanes *q = venus_lanes_create(true, NULL);
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    assert(q);
    add(q, family, &pool_a, &t, 0, true, fail_first, false);
    assert(venus_lanes_seal(q, UINT32_MAX - 3));
    add(q, family == VENUS_LANE_COMMAND ? VENUS_LANE_DESCRIPTOR : VENUS_LANE_COMMAND,
        &pool_b, &t, 1, false, false, false);
    assert(venus_lanes_seal(q, 12));
    add(q, family, &pool_a, &t, 2, false, false, false);
    assert(venus_lanes_seal(q, 20));
    struct drain_arg a = {q, &t, false};
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, drain_thread, &a));
    struct timespec until;
    assert(!clock_gettime(CLOCK_REALTIME, &until));
    until.tv_sec += 2;
    pthread_mutex_lock(&t.mutex);
    while (!(t.finished & (1u << 1))) assert(!pthread_cond_timedwait(&t.cond, &t.mutex, &until));
    assert(t.finished == (1u << 1)); /* same-pool job 2 cannot pass job 0 */
    assert(!atomic_load_explicit(&t.nheads, memory_order_acquire));
    t.release_first = true;
    pthread_cond_signal(&t.cond);
    pthread_mutex_unlock(&t.mutex);
    assert(!pthread_join(thread, NULL));
    assert(t.ncompleted == (fail_first ? 2 : 3) &&
           t.completed[0] == 1 && t.completed[1] == 0);
    assert(a.ok == !fail_first);
    if (fail_first) {
        assert(!t.nheads && t.commits == 1 && t.dropped == 2);
    } else {
        assert(t.completed[2] == 2);
        assert(t.nheads == 3 && t.heads[0] == UINT32_MAX - 3 && t.heads[1] == 12 && t.heads[2] == 20);
        assert(t.commits == 3 && !t.dropped);
    }
    const struct venus_lane_stats stats = venus_lanes_collect(q);
    assert(stats.waves == 1 && stats.wide == 1 && stats.wide_jobs == 3 && stats.max_jobs == 3);
    venus_lanes_destroy(q);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

static void test_cross_family_dependency(void)
{
    int command_pool, descriptor_pool;
    struct venus_lanes *q = venus_lanes_create(true, NULL);
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    assert(q);
    add(q, VENUS_LANE_COMMAND, &command_pool, &t, 0, true, false, false);
    struct action *mutation = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &descriptor_pool,
                                                   false, sizeof(*mutation), run, commit_action);
    assert(mutation);
    *mutation = (struct action){ &t, 1, false, false };
    venus_lanes_order_descriptor_mutation(q, mutation);
    add(q, VENUS_LANE_COMMAND, &command_pool, &t, 2, false, false, false);
    assert(venus_lanes_seal(q, 40));
    struct drain_arg a = { q, &t, false };
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, drain_thread, &a));
    struct timespec deadline;
    assert(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_nsec += 50000000;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&t.mutex);
    while (!t.finished) {
        int status = pthread_cond_timedwait(&t.cond, &t.mutex, &deadline);
        if (status == ETIMEDOUT) break;
        assert(status == 0);
    }
    assert(!t.finished);
    t.release_first = true;
    pthread_cond_broadcast(&t.cond);
    pthread_mutex_unlock(&t.mutex);
    assert(!pthread_join(thread, NULL));
    assert(a.ok && t.ncompleted == 3);
    assert(t.completed[0] == 0 && t.completed[1] == 1 && t.completed[2] == 2);
    assert(t.nheads == 1 && t.heads[0] == 40 && t.commits == 3);
    venus_lanes_destroy(q);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

static void test_allocation_command_overlap(bool mutation)
{
    int descriptor_pool, command_pool;
    struct venus_lanes *q = venus_lanes_create(true, NULL);
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    assert(q);
    struct action *desc = add(q, VENUS_LANE_DESCRIPTOR, &descriptor_pool, &t,
                              0, true, false, false);
    if (mutation) {
        const uint64_t set = 19;
        venus_lanes_order_descriptor_mutation(q, desc);
        venus_lanes_note_descriptor_sets(q, desc, &set, 1);
    } else {
        venus_lanes_mark_changing_ids(q);
    }
    struct action *command = add(q, VENUS_LANE_COMMAND, &command_pool, &t,
                                  1, false, false, false);
    if (mutation) venus_lanes_depend_on_sets(q, command, NULL, 0);
    assert(venus_lanes_seal(q, 77));
    struct drain_arg a = { q, &t, false };
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, drain_thread, &a));
    struct timespec deadline;
    assert(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec += 2;
    pthread_mutex_lock(&t.mutex);
    while (!(t.finished & (1u << 1)))
        assert(!pthread_cond_timedwait(&t.cond, &t.mutex, &deadline));
    assert(t.finished == (1u << 1) && !t.nheads);
    t.release_first = true;
    pthread_cond_broadcast(&t.cond);
    pthread_mutex_unlock(&t.mutex);
    assert(!pthread_join(thread, NULL));
    assert(a.ok && t.ncompleted == 2 && t.completed[0] == 1 && t.completed[1] == 0);
    assert(t.nheads == 1 && t.heads[0] == 77 && t.commits == 2);
    venus_lanes_destroy(q);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

static void test_set_dependencies(void)
{
    int descriptor_pool, command_pool;
    const uint64_t set_a = 101, set_b = 202;
    struct venus_lanes *q = venus_lanes_create(true, NULL);
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    assert(q);
    struct action *a = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &descriptor_pool,
                                          false, sizeof(*a), run, commit_action);
    assert(a);
    *a = (struct action){ &t, 0, false, false };
    venus_lanes_order_descriptor_mutation(q, a);
    venus_lanes_note_descriptor_sets(q, a, &set_a, 1);
    a = venus_lanes_record(q, VENUS_LANE_COMMAND, &command_pool,
                           false, sizeof(*a), run, commit_action);
    assert(a);
    *a = (struct action){ &t, 1, false, false };
    venus_lanes_depend_on_sets(q, a, &set_b, 1);
    a = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &descriptor_pool,
                           false, sizeof(*a), run, commit_action);
    assert(a);
    *a = (struct action){ &t, 2, true, false };
    venus_lanes_order_descriptor_mutation(q, a);
    venus_lanes_note_descriptor_sets(q, a, &set_b, 1);
    a = venus_lanes_record(q, VENUS_LANE_COMMAND, &command_pool,
                           false, sizeof(*a), run, commit_action);
    assert(a);
    *a = (struct action){ &t, 3, false, false };
    venus_lanes_depend_on_sets(q, a, &set_a, 1);
    add(q, VENUS_LANE_COMMAND, &command_pool, &t, 4, false, false, false);
    assert(venus_lanes_seal(q, 42));
    struct drain_arg arg = { q, &t, false };
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, drain_thread, &arg));
    struct timespec deadline;
    assert(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec += 2;
    pthread_mutex_lock(&t.mutex);
    while (!(t.finished & (1u << 3)))
        assert(!pthread_cond_timedwait(&t.cond, &t.mutex, &deadline));
    assert((t.finished & 31) == ((1u << 0) | (1u << 1) | (1u << 3)));
    assert(!atomic_load_explicit(&t.nheads, memory_order_acquire));
    t.release_first = true;
    pthread_cond_broadcast(&t.cond);
    pthread_mutex_unlock(&t.mutex);
    assert(!pthread_join(thread, NULL));
    assert(arg.ok && t.ncompleted == 5 && t.completed[3] == 2 && t.completed[4] == 4);
    assert(t.nheads == 1 && t.heads[0] == 42 && t.commits == 5);
    venus_lanes_destroy(q);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

static void test_reused_handle_and_multi_bind(void)
{
    int descriptor_pool, command_pool;
    const uint64_t reused = 17, other = 19;
    struct venus_lanes *q = venus_lanes_create(true, NULL);
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    assert(q);
    for (unsigned wave = 0; wave < 2; wave++) {
        struct action *mutation = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR,
                              &descriptor_pool, wave == 0, sizeof(*mutation), run, commit_action);
        assert(mutation);
        *mutation = (struct action){ &t, 0, true, false };
        venus_lanes_order_descriptor_mutation(q, mutation);
        if (wave) venus_lanes_note_descriptor_sets(q, mutation, &reused, 1);
        struct action *bind = venus_lanes_record(q, VENUS_LANE_COMMAND,
                             &command_pool, false, sizeof(*bind), run, commit_action);
        assert(bind);
        *bind = (struct action){ &t, 1, false, false };
        const uint64_t names[] = { other, 0, reused };
        venus_lanes_depend_on_sets(q, bind, names, 3);
        assert(venus_lanes_seal(q, wave + 1));
        struct drain_arg arg = { q, &t, false };
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, drain_thread, &arg));
        struct timespec until;
        assert(!clock_gettime(CLOCK_REALTIME, &until));
        until.tv_nsec += 50000000;
        if (until.tv_nsec >= 1000000000) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000;
        }
        pthread_mutex_lock(&t.mutex);
        while (t.finished == 0) {
            int status = pthread_cond_timedwait(&t.cond, &t.mutex, &until);
            if (status == ETIMEDOUT) break;
            assert(status == 0);
        }
        assert(!t.finished);
        t.release_first = true;
        pthread_cond_broadcast(&t.cond);
        pthread_mutex_unlock(&t.mutex);
        assert(!pthread_join(thread, NULL));
        assert(arg.ok && t.ncompleted == 2 && t.completed[0] == 0 && t.completed[1] == 1);
        assert(t.nheads == 1 && t.heads[0] == wave + 1);
        pthread_mutex_lock(&t.mutex);
        t.release_first = false;
        t.finished = t.ncompleted = 0;
        pthread_mutex_unlock(&t.mutex);
        atomic_store(&t.nheads, 0);
    }
    venus_lanes_destroy(q);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

static void test_grouped_allocations(void)
{
    int pool;
    struct venus_lanes *q = venus_lanes_create(false, NULL);
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    assert(q);
    for (unsigned id = 0; id < 3; id++) {
        struct action *a = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &pool,
                                              false, sizeof(*a), run, commit_action);
        assert(a);
        *a = (struct action){ &t, id, false, false };
        venus_lanes_mark_changing_ids(q);
        assert(venus_lanes_changing_ids(q));
        assert(venus_lanes_seal(q, id));
    }
    assert(!venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &pool, true, 1, run, NULL));
    assert(venus_lanes_drain(q, &t, publish));
    assert(t.ncompleted == 3 && t.completed[0] == 0 &&
           t.completed[1] == 1 && t.completed[2] == 2);
    assert(t.commits == 3 && t.nheads == 3 && !venus_lanes_changing_ids(q));
    venus_lanes_destroy(q);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

static void test_namespace_and_capacity(void)
{
    int pool_a, pool_b, pool_c;
    struct venus_lanes *q = venus_lanes_create(false, NULL);
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    assert(q);
    add(q, VENUS_LANE_DESCRIPTOR, &pool_a, &t, 0, false, false, true);
    assert(venus_lanes_changing_ids(q));
    assert(!venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &pool_a, false, 1, run, NULL));
    add(q, VENUS_LANE_DESCRIPTOR, &pool_b, &t, 1, false, false, false);
    assert(!venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &pool_b, true, 1, run, NULL));
    assert(!venus_lanes_record(q, VENUS_LANE_COMMAND, &pool_c, true, 1, run, NULL));
    unsigned i = 0;
    while (venus_lanes_seal(q, i)) i++;
    assert(i > 100 && i < 300);
    assert(venus_lanes_drain(q, &t, publish));
    assert(t.nheads == i && !venus_lanes_pending(q) && !venus_lanes_changing_ids(q));
    for (unsigned j = 0; j < i; j++) assert(t.heads[j] == j);
    assert(t.completed[0] == 0 && t.completed[1] == 1 && t.commits == 2);
    venus_lanes_destroy(q);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

enum { RING_BYTES = 128 * 1024, CTRL_BYTES = 16, REPLY_BYTES = 16 };
struct wire { unsigned char bytes[128]; size_t size; };

static void put32(struct wire *w, uint32_t n)
{
    assert(sizeof(w->bytes) - w->size >= sizeof(n));
    memcpy(w->bytes + w->size, &n, sizeof(n));
    w->size += sizeof(n);
}

static void put64(struct wire *w, uint64_t n)
{
    assert(sizeof(w->bytes) - w->size >= sizeof(n));
    memcpy(w->bytes + w->size, &n, sizeof(n));
    w->size += sizeof(n);
}

static void draw(struct wire *w, uint64_t buffer, uint32_t vertex)
{
    put32(w, VK_COMMAND_TYPE_vkCmdDraw_EXT);
    put32(w, 0);
    put64(w, buffer);
    put32(w, vertex);
    put32(w, 1);
    put32(w, 7);
    put32(w, 9);
}

static struct trace *native_trace; /* one fixture at a time */
static VKAPI_ATTR void VKAPI_CALL fake_draw(VkCommandBuffer buffer, uint32_t vertex,
                                           uint32_t instances, uint32_t first, uint32_t base)
{
    assert(instances == 1 && first == 7 && base == 9);
    const uintptr_t id = (uintptr_t)buffer - 101;
    assert(id < 2 && vertex == id + 4);
    struct action a = { native_trace, id, !id, false };
    run(&a);
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_end(VkCommandBuffer buffer)
{
    assert((uintptr_t)buffer == 101);
    pthread_mutex_lock(&native_trace->mutex);
    assert((native_trace->finished & 3) == 3);
    native_trace->finished |= 4;
    pthread_mutex_unlock(&native_trace->mutex);
    return VK_ERROR_DEVICE_LOST;
}

static VKAPI_ATTR void VKAPI_CALL fake_destroy(VkDevice dev, VkCommandPool pool,
                                              const VkAllocationCallbacks *callbacks)
{
    assert((uintptr_t)dev == 91 && (uintptr_t)pool == 202 && !callbacks);
    pthread_mutex_lock(&native_trace->mutex);
    assert((native_trace->finished & 3) == 3);
    native_trace->finished |= 8;
    pthread_mutex_unlock(&native_trace->mutex);
}

enum { SEQNO_ROUNDS = 4096 };
static const uint32_t seqno_start = UINT32_MAX - SEQNO_ROUNDS;

struct seqno_race {
    struct vkr_context ctx;
    struct vkr_ring ring;
    atomic_uint acknowledged;
    uint32_t payload;
};

static int race_waiter(void *data)
{
    struct seqno_race *r = data;
    for (unsigned i = 1; i <= SEQNO_ROUNDS; i++) {
        assert(vkr_context_wait_ring_seqno(&r->ctx, &r->ring, seqno_start + 4 * i));
        assert(r->payload == i);
        atomic_store_explicit(&r->acknowledged, i, memory_order_release);
    }
    return 0;
}

static void test_seqno_registration(void)
{
    atomic_uint head = seqno_start;
    struct seqno_race r = { .ring = { .id = 1, .control.head = &head } };
    assert(mtx_init(&r.ctx.wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&r.ctx.wait_ring.cond) == thrd_success);
    thrd_t waiter;
    assert(thrd_create(&waiter, race_waiter, &r) == thrd_success);
    for (unsigned i = 1; i <= SEQNO_ROUNDS; i++) {
        while (atomic_load_explicit(&r.acknowledged, memory_order_acquire) != i - 1)
            thrd_yield();
        /* Alternate a known active waiter with a registration/publication race.
         * The intermediate head never satisfies the wait, including at wrap.
         */
        if (i & 1)
            while (!atomic_load_explicit(&r.ctx.wait_ring.active, memory_order_acquire))
                thrd_yield();
        vkr_context_publish_ring_head(&r.ctx, &r.ring, seqno_start + 4 * i - 2);
        r.payload = i;
        vkr_context_publish_ring_head(&r.ctx, &r.ring, seqno_start + 4 * i);
    }
    int result;
    assert(thrd_join(waiter, &result) == thrd_success && !result);
    assert(r.acknowledged == SEQNO_ROUNDS && !r.ctx.wait_ring.active);
    cnd_destroy(&r.ctx.wait_ring.cond);
    mtx_destroy(&r.ctx.wait_ring.mutex);
}

struct stop_arg { struct vkr_ring *ring; atomic_bool done; };
static void *stop_ring(void *data)
{
    struct stop_arg *arg = data;
    assert(vkr_ring_stop(arg->ring));
    atomic_store(&arg->done, true);
    return NULL;
}

struct destroy_arg { struct vkr_context *ctx; atomic_bool entered; };
static void *destroy_pool(void *data)
{
    struct destroy_arg *arg = data;
    struct wire w = {0};
    put32(&w, VK_COMMAND_TYPE_vkDestroyCommandPool_EXT);
    put32(&w, 0);
    put64(&w, 90);
    put64(&w, 22);
    put64(&w, 0); /* NULL allocator */
    atomic_store(&arg->entered, true);
    assert(vkr_context_submit_cmd(arg->ctx, w.bytes, w.size));
    return NULL;
}

static void test_ring(bool stop)
{
    struct trace t = { .mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };
    native_trace = &t;
    struct vkr_context c = { .ctx_id = 13, .lane_mode = 2 };
    assert(mtx_init(&c.object_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c.resource_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c.lane_guard, mtx_plain) == thrd_success);
    assert(mtx_init(&c.wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&c.wait_ring.cond) == thrd_success);
    list_inithead(&c.rings);
    assert(vkr_object_table_init(&c.object_table));
    assert(vkr_object_table_init(&c.set_table));
    c.resource_table = _mesa_hash_table_create(NULL, _mesa_hash_u32, _mesa_key_u32_equal);
    assert(c.resource_table);
    assert(vkr_cs_decoder_init(&c.decoder, &c) == thrd_success);
    c.dispatch.data = &c;
    c.dispatch.decoder = (struct vn_cs_decoder *)&c.decoder;
    vkr_context_init_command_pool_dispatch(&c);
    vkr_context_init_command_buffer_dispatch(&c);
    vkr_context_init_transport_dispatch(&c);

    struct vkr_device dev = {
        .base = { .type = VK_OBJECT_TYPE_DEVICE, .id = 90,
                  .handle.device = (VkDevice)(uintptr_t)91 },
        .proc_table = { .CmdDraw = fake_draw, .EndCommandBuffer = fake_end,
                        .DestroyCommandPool = fake_destroy },
    };
    assert(mtx_init(&dev.object_mutex, mtx_plain) == thrd_success);
    list_inithead(&dev.objects);
    vkr_context_add_object(&c, &dev.base);
    struct vkr_command_pool *pools[2];
    struct vkr_command_buffer *buf[2];
    for (unsigned i = 0; i < 2; i++) {
        pools[i] = calloc(1, sizeof(*pools[i]));
        buf[i] = calloc(1, sizeof(*buf[i]));
        assert(pools[i] && buf[i]);
        pools[i]->base.type = VK_OBJECT_TYPE_COMMAND_POOL;
        pools[i]->base.id = 21 + i;
        pools[i]->base.handle.command_pool = (VkCommandPool)(uintptr_t)(201 + i);
        list_inithead(&pools[i]->command_buffers);
        vkr_device_add_object(&c, &dev, &pools[i]->base);
        buf[i]->base.type = VK_OBJECT_TYPE_COMMAND_BUFFER;
        buf[i]->base.id = 11 + i;
        buf[i]->base.handle.command_buffer = (VkCommandBuffer)(uintptr_t)(101 + i);
        buf[i]->pool = pools[i];
        buf[i]->device = &dev;
        list_add(&buf[i]->base.track_head, &pools[i]->command_buffers);
        vkr_context_add_object(&c, &buf[i]->base);
    }
    struct wire indirect = {0};
    draw(&indirect, 11, 4);
    draw(&indirect, 12, 5);
    unsigned char *mem = calloc(1, CTRL_BYTES + RING_BYTES + REPLY_BYTES);
    assert(mem);
    struct vkr_resource memory = {
        .res_id = 1, .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = mem,
        .size = CTRL_BYTES + RING_BYTES + REPLY_BYTES,
    };
    struct vkr_resource stream = {
        .res_id = 2, .fd_type = VIRGL_RESOURCE_FD_SHM, .u.data = indirect.bytes, .size = indirect.size,
    };
    assert(_mesa_hash_table_insert(c.resource_table, &memory.res_id, &memory));
    assert(_mesa_hash_table_insert(c.resource_table, &stream.res_id, &stream));
    struct vkr_ring_layout layout = {
        .resource = &memory, .head = {0, 4}, .tail = {4, 8}, .status = {8, 12},
        .buffer = {CTRL_BYTES, CTRL_BYTES + RING_BYTES}, .extra = {12, 16},
    };
    struct vkr_ring *ring = vkr_ring_create(&layout, &c, 10000);
    assert(ring);
    ring->id = 7;
    list_add(&ring->head, &c.rings);
    vkr_cs_encoder_set_stream(&ring->encoder, &memory, CTRL_BYTES + RING_BYTES, REPLY_BYTES);
    const uint32_t start = UINT32_MAX - 15;
    ring->buffer.cur = start;
    atomic_store(ring->control.head, start);
    struct wire w = {0};
    put32(&w, VK_COMMAND_TYPE_vkExecuteCommandStreamsMESA_EXT);
    put32(&w, 0);
    put32(&w, 1);           /* streamCount */
    put64(&w, 1);           /* pStreams */
    put32(&w, stream.res_id);
    put64(&w, 0);           /* offset */
    put64(&w, stream.size);
    put64(&w, 0);           /* pReplyPositions */
    put32(&w, 0);           /* dependencyCount */
    put64(&w, 0);           /* pDependencies */
    put32(&w, 0);           /* flags */
    put32(&w, VK_COMMAND_TYPE_vkEndCommandBuffer_EXT);
    put32(&w, VK_COMMAND_GENERATE_REPLY_BIT_EXT);
    put64(&w, 11);
    for (unsigned i = 0; i < w.size; i++)
        mem[CTRL_BYTES + ((start + i) & (RING_BYTES - 1))] = w.bytes[i];
    const uint32_t target = start + w.size;
    atomic_store((atomic_uint *)ring->control.tail, target);
    vkr_ring_start(ring);
    assert(ring->started);

    struct timespec until;
    assert(!clock_gettime(CLOCK_REALTIME, &until));
    until.tv_sec += 2;
    pthread_mutex_lock(&t.mutex);
    /* Stop only once the held job is running on a worker: a job still queued
     * when the ring stops is dropped by design, which would race this test. */
    while (!(t.finished & 2) || !(t.entered & 1))
        assert(!pthread_cond_timedwait(&t.cond, &t.mutex, &until));
    assert(t.finished == 2 && vkr_ring_load_head(ring) == start);
    struct stop_arg stopping = { .ring = ring };
    pthread_t stopper;
    struct destroy_arg destroy = { .ctx = &c };
    pthread_t other;
    if (stop) {
        assert(!pthread_create(&stopper, NULL, stop_ring, &stopping));
        const struct timespec delay = {.tv_nsec = 1000000};
        unsigned i = 0;
        while (ring->started && i++ < 1000) nanosleep(&delay, NULL);
        assert(!ring->started && !stopping.done);
    } else {
        assert(mtx_trylock(&c.lane_guard) == thrd_busy);
        assert(!pthread_create(&other, NULL, destroy_pool, &destroy));
        const struct timespec delay = {.tv_nsec = 1000000};
        unsigned i = 0;
        while (!destroy.entered && i++ < 1000) nanosleep(&delay, NULL);
        assert(destroy.entered && vkr_context_get_object(&c, 22));
    }
    t.release_first = true;
    pthread_cond_signal(&t.cond);
    pthread_mutex_unlock(&t.mutex);

    uint32_t reply[2];
    if (stop) {
        assert(!pthread_join(stopper, NULL) && stopping.done);
        assert(vkr_ring_load_head(ring) == start && t.finished == 3);
        memcpy(reply, mem + CTRL_BYTES + RING_BYTES, sizeof(reply));
        assert(!reply[0] && !reply[1]);
    } else {
        assert(vkr_context_wait_ring_seqno(&c, ring, target));
        assert(!vkr_context_get_fatal(&c) && vkr_ring_load_head(ring) == target);
        memcpy(reply, mem + CTRL_BYTES + RING_BYTES, sizeof(reply));
        assert(reply[0] == VK_COMMAND_TYPE_vkEndCommandBuffer_EXT);
        assert((int32_t)reply[1] == VK_ERROR_DEVICE_LOST);
        assert(!pthread_join(other, NULL) && t.finished == 15);
        assert(!vkr_context_get_object(&c, 22) && !vkr_context_get_object(&c, 12));
        assert(vkr_ring_stop(ring));
    }

    vkr_cs_encoder_fini(&ring->encoder);
    vkr_cs_decoder_fini(&ring->decoder);
    vkr_ring_destroy(ring);
    _mesa_hash_table_destroy(c.resource_table, NULL);
    vkr_object_table_fini(&c.object_table, NULL);
    vkr_object_table_fini(&c.set_table, NULL);
    free(pools[0]);
    free(buf[0]);
    if (stop) {
        free(pools[1]);
        free(buf[1]);
    }
    mtx_destroy(&dev.object_mutex);
    vkr_cs_decoder_fini(&c.decoder);
    cnd_destroy(&c.wait_ring.cond);
    mtx_destroy(&c.wait_ring.mutex);
    mtx_destroy(&c.lane_guard);
    mtx_destroy(&c.resource_mutex);
    mtx_destroy(&c.object_mutex);
    free(mem);
    pthread_cond_destroy(&t.cond);
    pthread_mutex_destroy(&t.mutex);
}

static unsigned budget_completed, budget_published;

static void count_allocation(void *data)
{
    (void)data;
    budget_completed++;
}

static void count_head(void *data, uint32_t head)
{
    (void)data;
    assert(head == budget_published);
    budget_published++;
}

static int compare_budget_ns(const void *left, const void *right)
{
    const uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

static void replay_head(void *data, uint32_t head)
{
    (void)data;
    assert(head == ++budget_published);
}


/* A frame uses one descriptor pool and one command pool. Its first bind names
 * the pending allocation and waits for that commit; update must then drain
 * before its wrapper lookup, followed by a second bind and draw. */
struct replay_job {
    unsigned us;
    uint64_t native, produce;
    const uint64_t *pending;
};
static void replay_run(void *data)
{
    struct replay_job *job = data;
    struct timespec delay = { .tv_nsec = job->us * 1000 };
    assert(!nanosleep(&delay, NULL));
    if (job->pending) assert(*job->pending == job->produce);
    else if (job->produce) job->native = job->produce;
}

static uint64_t replay_stream(bool legacy)
{
    enum { FRAMES = 24, NATIVE_US = 80 };
    int descriptor_pool, command_pool;
    uint32_t head = 0;
    uint64_t waves = 0;
    struct venus_lanes *q = venus_lanes_create(true, NULL);
    assert(q);
    struct timespec start, end;
    assert(!clock_gettime(CLOCK_MONOTONIC, &start));
    for (unsigned frame = 0; frame < FRAMES; frame++) {
        /* Allocate: native handle is unavailable until its commit. */
        struct replay_job *job = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR,
                         &descriptor_pool, false, sizeof(*job), replay_run, NULL);
        assert(job);
        *job = (struct replay_job){ .us = NATIVE_US, .produce = frame + 1 };
        venus_lanes_note_allocation(q, job, frame + 1, &job->native);
        venus_lanes_mark_changing_ids(q);
        assert(venus_lanes_seal(q, ++head));
        if (legacy) {
            assert(venus_lanes_drain(q, NULL, replay_head));
            waves++;
        }
        job = venus_lanes_record(q, VENUS_LANE_COMMAND, &command_pool,
                                  false, sizeof(*job), replay_run, NULL);
        assert(job);
        *job = (struct replay_job){ .us = NATIVE_US };
        assert(venus_lanes_seal(q, ++head));
        job = venus_lanes_record(q, VENUS_LANE_COMMAND, &command_pool,
                                  false, sizeof(*job), replay_run, NULL);
        assert(job);
        *job = (struct replay_job){ .us = NATIVE_US };
        if (!legacy) {
            const void *native;
            unsigned lane, ticket;
            assert(venus_lanes_pending_set(q, frame + 1, &native, &lane, &ticket));
            job->pending = native;
            job->produce = frame + 1;
            venus_lanes_depend_on_allocation(q, job, lane, ticket);
        }
        assert(venus_lanes_seal(q, ++head));
        assert(venus_lanes_drain(q, NULL, replay_head));
        waves++;
        /* Now update the newly published set, rebind it, then draw. */
        const uint64_t set = frame + 1;
        job = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &descriptor_pool,
                                  false, sizeof(*job), replay_run, NULL);
        assert(job);
        *job = (struct replay_job){ .us = NATIVE_US };
        venus_lanes_order_descriptor_mutation(q, job);
        venus_lanes_note_descriptor_sets(q, job, &set, 1);
        assert(venus_lanes_seal(q, ++head));
        if (legacy) {
            assert(venus_lanes_drain(q, NULL, replay_head));
            waves++;
        }
        job = venus_lanes_record(q, VENUS_LANE_COMMAND, &command_pool,
                                  false, sizeof(*job), replay_run, NULL);
        assert(job);
        *job = (struct replay_job){ .us = NATIVE_US };
        if (!legacy) venus_lanes_depend_on_sets(q, job, &set, 1);
        assert(venus_lanes_seal(q, ++head));
        job = venus_lanes_record(q, VENUS_LANE_COMMAND, &command_pool,
                                  false, sizeof(*job), replay_run, NULL);
        assert(job);
        *job = (struct replay_job){ .us = NATIVE_US };
        assert(venus_lanes_seal(q, ++head));
        assert(venus_lanes_drain(q, NULL, replay_head));
        waves++;
    }
    assert(!clock_gettime(CLOCK_MONOTONIC, &end));
    const struct venus_lane_stats stats = venus_lanes_collect(q);
    assert(stats.waves == waves);
    venus_lanes_destroy(q);
    return (uint64_t)(end.tv_sec - start.tv_sec) * 1000000000 +
           end.tv_nsec - start.tv_nsec;
}

static void test_dxvk_replay(void)
{
    enum { ROUNDS = 5 };
    for (unsigned mode = 0; mode < 2; mode++) {
        uint64_t elapsed[ROUNDS];
        for (unsigned i = 0; i < ROUNDS; i++) {
            budget_published = 0;
            elapsed[i] = replay_stream(mode == 0);
            assert(budget_published == 24 * 6);
        }
        qsort(elapsed, ROUNDS, sizeof(elapsed[0]), compare_budget_ns);
        printf("venus-lanes DXVK replay: mode=%s frames=24 waves/frame=%u "
               "p50_ns/frame=%llu p95_ns/frame=%llu\n",
               mode ? "split" : "before-serial", mode ? 2 : 4,
               (unsigned long long)(elapsed[ROUNDS / 2] / 24),
               (unsigned long long)(elapsed[ROUNDS - 1] / 24));
    }
}

static void test_descriptor_allocation_budget(void)
{
    /* 2,000 single-set allocations on one pool, same callback/head workload
     * with and without the old exclusive allocation barrier. This isolates
     * lane bookkeeping, not the native Vulkan allocation cost. */
    enum { SETS = 2000, ROUNDS = 16 };
    for (unsigned mode = 0; mode < 2; mode++) {
        const bool grouped = mode != 0;
        uint64_t elapsed[ROUNDS], waves = 0;
        for (unsigned round = 0; round < ROUNDS; round++) {
            int pool;
            budget_completed = budget_published = 0;
            struct venus_lanes *q = venus_lanes_create(false, NULL);
            assert(q);
            struct timespec start, end;
            assert(!clock_gettime(CLOCK_MONOTONIC, &start));
            for (unsigned i = 0; i < SETS; i++) {
                void *sample = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &pool,
                                                  !grouped, sizeof(unsigned), count_allocation, NULL);
                if (!sample) {
                    assert(venus_lanes_drain(q, NULL, count_head));
                    sample = venus_lanes_record(q, VENUS_LANE_DESCRIPTOR, &pool,
                                                !grouped, sizeof(unsigned), count_allocation, NULL);
                }
                assert(sample);
                if (grouped) venus_lanes_mark_changing_ids(q);
                assert(venus_lanes_changing_ids(q));
                *(unsigned *)sample = 0;
                assert(venus_lanes_seal(q, i));
            }
            assert(venus_lanes_drain(q, NULL, count_head));
            assert(!clock_gettime(CLOCK_MONOTONIC, &end));
            const struct venus_lane_stats stats = venus_lanes_collect(q);
            assert(stats.jobs == SETS && budget_completed == SETS && budget_published == SETS);
            assert(stats.waves == (grouped ? (SETS + 255) / 256 : SETS));
            waves += stats.waves;
            elapsed[round] = (uint64_t)(end.tv_sec - start.tv_sec) * 1000000000 +
                             end.tv_nsec - start.tv_nsec;
            venus_lanes_destroy(q);
        }
        qsort(elapsed, ROUNDS, sizeof(elapsed[0]), compare_budget_ns);
        printf("venus-lanes allocation budget: mode=%s sets/frame=%u waves/frame=%llu "
               "p50_ns/frame=%llu p95_ns/frame=%llu\n",
               grouped ? "grouped" : "exclusive", SETS, (unsigned long long)(waves / ROUNDS),
               (unsigned long long)elapsed[(ROUNDS - 1) / 2],
               (unsigned long long)elapsed[ROUNDS - 1]);
    }
}


int main(void)
{
    test_parallel(VENUS_LANE_COMMAND, false);
    test_parallel(VENUS_LANE_DESCRIPTOR, false);
    test_parallel(VENUS_LANE_DESCRIPTOR, true);
    test_cross_family_dependency();
    test_allocation_command_overlap(false);
    test_allocation_command_overlap(true);
    test_grouped_allocations();
    test_set_dependencies();
    test_reused_handle_and_multi_bind();
    test_namespace_and_capacity();
    test_seqno_registration();
    test_ring(false);
    test_ring(true);
    test_descriptor_allocation_budget();
    test_dxvk_replay();
    puts("venus-lanes: mixed-family overlap, mutation dependencies, pool FIFO, seqno/fatal drain passed");
    return 0;
}
