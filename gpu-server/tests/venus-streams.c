/* Stream-level parallel replay of vkExecuteCommandStreamsMESA.
 *
 * Part 1 drives the scheduler alone: owner FIFO, ownership concurrency, head
 * hold-back, touch, join, ordered, stop and capacity.
 * Part 2 replays recorded command mixes through the real ring and decoders
 * with a fake native Vulkan, serially and on workers, and compares every
 * command each native object saw plus the object table and the ring head.
 * Part 3 is the hostile guest, stop and fatal cases.
 * `venus-streams --bench` measures the ring critical path of a synthetic mix.
 */
#define _POSIX_C_SOURCE 200809L
#include "venus_streams.h"
#include "venus_place.h"
#include "vkr_command_buffer.h"
#include "vkr_descriptor_set.h"
#include "vkr_device.h"
#include "vkr_queue.h"
#include "vkr_ring.h"
#include "vkr_streams.h"
#include "vkr_transport.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void spin_ns(uint64_t ns)
{
    if (!ns) return;
    const uint64_t end = now_ns() + ns;
    while (now_ns() < end) {
    }
}

static void sleep_ms(unsigned ms)
{
    struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };
    nanosleep(&t, NULL);
}

#define WAIT_UNTIL(cond, ms_limit)                                           \
    do {                                                                     \
        const uint64_t until_ = now_ns() + (uint64_t)(ms_limit) * 1000000u;  \
        while (!(cond)) {                                                    \
            assert(now_ns() < until_ && "timed out: " #cond);                \
            sleep_ms(1);                                                     \
        }                                                                    \
    } while (0)

/* ------------------------------------------------------------------ part 1 */

struct hold {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    bool release[8];
    unsigned started, finished;
    unsigned start_order[16], finish_order[16];
    uint32_t heads[64];
    unsigned nheads;
    atomic_uint runs;
};

struct sjob {
    struct hold *h;
    unsigned id;
    bool hold, ordered;
    uint64_t seq;
    struct venus_streams **q;
};

static void sched_run(void *payload, void *user, unsigned worker, uint64_t seq)
{
    (void)worker;
    struct sjob *j = payload;
    struct hold *h = user;
    atomic_fetch_add(&h->runs, 1);
    pthread_mutex_lock(&h->mutex);
    h->start_order[h->started++] = j->id;
    pthread_cond_broadcast(&h->cond);
    pthread_mutex_unlock(&h->mutex);
    if (j->ordered) assert(venus_streams_ordered(*j->q, seq));
    pthread_mutex_lock(&h->mutex);
    while (j->hold && !h->release[j->id]) pthread_cond_wait(&h->cond, &h->mutex);
    h->finish_order[h->finished++] = j->id;
    pthread_cond_broadcast(&h->cond);
    pthread_mutex_unlock(&h->mutex);
}

static void sched_head(void *ring, uint32_t head)
{
    struct hold *h = ring;
    /* Called with the scheduler lock held. */
    assert(h->nheads < 64);
    h->heads[h->nheads++] = head;
}

static void hold_init(struct hold *h)
{
    memset(h, 0, sizeof(*h));
    pthread_mutex_init(&h->mutex, NULL);
    pthread_cond_init(&h->cond, NULL);
}

static void hold_release(struct hold *h, unsigned id)
{
    pthread_mutex_lock(&h->mutex);
    h->release[id] = true;
    pthread_cond_broadcast(&h->cond);
    pthread_mutex_unlock(&h->mutex);
}

#define HOLD_WAIT(h, expr_)                                                  \
    do {                                                                     \
        struct timespec until_;                                              \
        clock_gettime(CLOCK_REALTIME, &until_);                              \
        until_.tv_sec += 5;                                                  \
        pthread_mutex_lock(&(h)->mutex);                                     \
        while (!(expr_)) assert(!pthread_cond_timedwait(&(h)->cond, &(h)->mutex, &until_)); \
        pthread_mutex_unlock(&(h)->mutex);                                   \
    } while (0)

static uint64_t submit(struct venus_streams **q, struct hold *h, const void *owner,
                       unsigned id, bool hold, bool ordered, uint32_t start)
{
    struct sjob *j = venus_streams_reserve(*q, sizeof(*j));
    assert(j);
    *j = (struct sjob){ h, id, hold, ordered, 0, q };
    return venus_streams_submit(*q, owner, start);
}

static bool started(struct hold *h, unsigned id)
{
    for (unsigned i = 0; i < h->started; i++)
        if (h->start_order[i] == id) return true;
    return false;
}

static bool finished(struct hold *h, unsigned id)
{
    for (unsigned i = 0; i < h->finished; i++)
        if (h->finish_order[i] == id) return true;
    return false;
}

static void test_owner_rules(void)
{
    int a, b;
    struct hold h;
    hold_init(&h);
    struct venus_streams *q = venus_streams_create(3, NULL, sched_run, &h, &h, sched_head, 100);
    assert(q);
    submit(&q, &h, &a, 0, true, false, 100);
    submit(&q, &h, &a, 1, false, false, 110);
    submit(&q, &h, &b, 2, true, false, 120);
    HOLD_WAIT(&h, started(&h, 0) && started(&h, 2));
    /* Two owners ran at once; the second job of owner a waits behind the first. */
    sleep_ms(30);
    pthread_mutex_lock(&h.mutex);
    assert(!started(&h, 1) && h.started == 2);
    pthread_mutex_unlock(&h.mutex);
    assert(!venus_streams_idle(q));
    hold_release(&h, 2);
    HOLD_WAIT(&h, finished(&h, 2));
    sleep_ms(20);
    pthread_mutex_lock(&h.mutex);
    assert(!started(&h, 1));
    pthread_mutex_unlock(&h.mutex);
    hold_release(&h, 0);
    assert(venus_streams_join_all(q));
    assert(h.finished == 3);
    unsigned first_a = 99, second_a = 99;
    for (unsigned i = 0; i < 3; i++) {
        if (h.finish_order[i] == 0) first_a = i;
        if (h.finish_order[i] == 1) second_a = i;
    }
    assert(first_a < second_a && venus_streams_idle(q));
    const struct venus_stream_stats st = venus_streams_collect(q);
    assert(st.jobs == 3 && st.max_inflight == 3 && !st.aborted);
    venus_streams_destroy(q);
}

static void test_head_hold_back(void)
{
    int a, b;
    struct hold h;
    hold_init(&h);
    struct venus_streams *q = venus_streams_create(2, NULL, sched_run, &h, &h, sched_head, UINT32_MAX - 3);
    assert(q);
    /* Heads wrap: the oldest job starts before the wrap, later ones after. */
    submit(&q, &h, &a, 0, true, false, UINT32_MAX - 3);
    venus_streams_publish(q, 4);
    submit(&q, &h, &b, 1, false, false, 4);
    venus_streams_publish(q, 40);
    HOLD_WAIT(&h, finished(&h, 1));
    sleep_ms(20);
    /* Job 1 is done, job 0 is not: nothing moved past job 0's start. */
    pthread_mutex_lock(&h.mutex);
    assert(h.nheads == 0);
    pthread_mutex_unlock(&h.mutex);
    venus_streams_publish(q, 50);
    hold_release(&h, 0);
    assert(venus_streams_join_all(q));
    venus_streams_publish(q, 50);
    assert(h.nheads >= 1);
    for (unsigned i = 0; i < h.nheads; i++) {
        assert((int32_t)(h.heads[i] - (UINT32_MAX - 3)) > 0);
        if (i) assert((int32_t)(h.heads[i] - h.heads[i - 1]) > 0);
    }
    assert(h.heads[h.nheads - 1] == 50);
    venus_streams_destroy(q);
}

struct touch_arg { struct venus_streams *q; const void *owner; atomic_bool done, ok; };
/* A reply is shown past a job that still runs; the head does not go back for it, and moves on when it ends. */
static void test_answer(void)
{
    int a;
    struct hold h;
    hold_init(&h);
    struct venus_streams *q = venus_streams_create(2, NULL, sched_run, &h, &h, sched_head, 0);
    assert(q);
    submit(&q, &h, &a, 0, true, false, 0);
    HOLD_WAIT(&h, started(&h, 0));
    venus_streams_answer(q, 40);
    assert(h.nheads == 1 && h.heads[0] == 40 && !venus_streams_idle(q));
    venus_streams_publish(q, 60);
    submit(&q, &h, &a, 1, false, false, 60);
    assert(h.nheads == 1);
    hold_release(&h, 0);
    assert(venus_streams_join_all(q));
    venus_streams_publish(q, 70);
    for (unsigned i = 1; i < h.nheads; i++) assert(h.heads[i] > h.heads[i - 1]);
    assert(h.heads[h.nheads - 1] == 70);
    venus_streams_destroy(q);
}

static void *touch_thread(void *p)
{
    struct touch_arg *t = p;
    atomic_store(&t->ok, venus_streams_touch(t->q, t->owner));
    atomic_store(&t->done, true);
    return NULL;
}

static void test_touch_join_ordered(void)
{
    int a, b, c;
    struct hold h;
    hold_init(&h);
    struct venus_streams *q = venus_streams_create(3, NULL, sched_run, &h, &h, sched_head, 0);
    assert(q);
    submit(&q, &h, &a, 0, true, false, 0);
    HOLD_WAIT(&h, started(&h, 0));
    /* An owner without jobs does not wait. */
    assert(venus_streams_touch(q, &b));
    struct touch_arg t = { .q = q, .owner = &a };
    pthread_t th;
    assert(!pthread_create(&th, NULL, touch_thread, &t));
    sleep_ms(30);
    assert(!atomic_load(&t.done));
    hold_release(&h, 0);
    assert(!pthread_join(th, NULL) && atomic_load(&t.ok));

    /* ordered: job 3 may not run its shared-state command before job 2 ends. */
    submit(&q, &h, &a, 2, true, false, 10);
    submit(&q, &h, &b, 3, false, true, 20);
    submit(&q, &h, &c, 4, false, true, 30);
    HOLD_WAIT(&h, started(&h, 2) && started(&h, 3) && started(&h, 4));
    sleep_ms(30);
    pthread_mutex_lock(&h.mutex);
    assert(!finished(&h, 3) && !finished(&h, 4));
    pthread_mutex_unlock(&h.mutex);
    hold_release(&h, 2);
    assert(venus_streams_join_all(q));
    unsigned pos2 = 99, pos3 = 99, pos4 = 99;
    for (unsigned i = 0; i < h.finished; i++) {
        if (h.finish_order[i] == 2) pos2 = i;
        if (h.finish_order[i] == 3) pos3 = i;
        if (h.finish_order[i] == 4) pos4 = i;
    }
    assert(pos2 < pos3 && pos2 < pos4);
    const struct venus_stream_stats st = venus_streams_collect(q);
    assert(st.ordered_waits == 2 && st.touch_waits == 1);
    venus_streams_destroy(q);
}

struct join_arg { struct venus_streams *q; atomic_bool done, ok; };
static void *join_thread(void *p)
{
    struct join_arg *j = p;
    atomic_store(&j->ok, venus_streams_join_all(j->q));
    atomic_store(&j->done, true);
    return NULL;
}

static void *stop_thread(void *q)
{
    venus_streams_stop(q);
    return NULL;
}

static void test_stop(void)
{
    int a, b;
    struct hold h;
    hold_init(&h);
    atomic_bool running = true;
    struct venus_streams *q = venus_streams_create(2, &running, sched_run, &h, &h, sched_head, 0);
    assert(q);
    submit(&q, &h, &a, 0, true, false, 0);
    submit(&q, &h, &b, 1, true, false, 5);
    HOLD_WAIT(&h, started(&h, 0) && started(&h, 1));
    /* Queued behind running jobs of the same owners: dropped on stop. */
    submit(&q, &h, &a, 2, false, false, 10);
    submit(&q, &h, &b, 3, false, false, 15);
    struct join_arg j = { .q = q };
    pthread_t th;
    assert(!pthread_create(&th, NULL, join_thread, &j));
    sleep_ms(20);
    assert(!atomic_load(&j.done));
    atomic_store(&running, false); /* the ring was stopped */
    assert(venus_streams_cancelled(q));
    hold_release(&h, 0);
    hold_release(&h, 1);
    venus_streams_stop(q);
    assert(!pthread_join(th, NULL));
    assert(atomic_load(&h.runs) == 2 && !started(&h, 2) && !started(&h, 3));
    assert(!venus_streams_reserve(q, 8));
    assert(!venus_streams_submit(q, &a, 0));
    /* Nothing is in flight, but the dropped jobs make a join a refusal: the
     * commands it guards must not run against half-recorded state. */
    assert(venus_streams_idle(q) && !venus_streams_join_all(q));
    const struct venus_stream_stats st = venus_streams_collect(q);
    assert(st.aborted == 2);
    venus_streams_destroy(q);

    /* A stop wakes a producer blocked in touch. */
    hold_init(&h);
    q = venus_streams_create(2, NULL, sched_run, &h, &h, sched_head, 0);
    assert(q);
    submit(&q, &h, &a, 0, true, false, 0);
    HOLD_WAIT(&h, started(&h, 0));
    struct touch_arg t = { .q = q, .owner = &a };
    assert(!pthread_create(&th, NULL, touch_thread, &t));
    sleep_ms(20);
    assert(!atomic_load(&t.done));
    pthread_t stopper;
    assert(!pthread_create(&stopper, NULL, stop_thread, q));
    WAIT_UNTIL(atomic_load(&t.done), 2000);
    assert(!atomic_load(&t.ok));
    hold_release(&h, 0);
    assert(!pthread_join(stopper, NULL) && !pthread_join(th, NULL));
    venus_streams_destroy(q);
}

struct flood { struct hold *h; atomic_uint order[4], total; unsigned last[4]; };
static atomic_uint flood_bad;
static unsigned flood_last[4];
static atomic_uint flood_done;

struct fjob { unsigned owner, index; };
static void flood_run(void *payload, void *user, unsigned worker, uint64_t seq)
{
    (void)user; (void)worker; (void)seq;
    struct fjob *j = payload;
    /* Same owner never runs concurrently and always in submit order. */
    static atomic_uint busy[4];
    if (atomic_fetch_add(&busy[j->owner], 1)) atomic_fetch_add(&flood_bad, 1);
    if (flood_last[j->owner] != j->index) atomic_fetch_add(&flood_bad, 1);
    flood_last[j->owner] = j->index + 1;
    spin_ns(2000);
    atomic_fetch_sub(&busy[j->owner], 1);
    atomic_fetch_add(&flood_done, 1);
}

static void test_capacity(void)
{
    int owners[4];
    struct venus_streams *q = venus_streams_create(4, NULL, flood_run, NULL, NULL, NULL, 0);
    assert(q);
    enum { JOBS = VENUS_STREAMS_JOBS * 6 };
    unsigned next[4] = {0};
    for (unsigned i = 0; i < JOBS; i++) {
        struct fjob *j = venus_streams_reserve(q, sizeof(*j));
        assert(j);
        const unsigned o = (i * 7 + i / 5) % 4;
        *j = (struct fjob){ o, next[o]++ };
        assert(venus_streams_submit(q, &owners[o], i));
    }
    assert(venus_streams_join_all(q));
    assert(atomic_load(&flood_done) == JOBS && !atomic_load(&flood_bad));
    const struct venus_stream_stats st = venus_streams_collect(q);
    assert(st.jobs == JOBS && st.max_inflight <= VENUS_STREAMS_JOBS);
    /* A job beyond the per-job limit is refused; the byte budget makes the
     * producer wait for retirement instead of failing. */
    assert(!venus_streams_reserve(q, VENUS_STREAMS_MAX_JOB_BYTES + 1));
    atomic_store(&flood_done, 0);
    memset(flood_last, 0, sizeof(flood_last));
    memset(next, 0, sizeof(next));
    for (unsigned i = 0; i < 24; i++) {
        struct fjob *j = venus_streams_reserve(q, VENUS_STREAMS_MAX_JOB_BYTES);
        assert(j);
        *j = (struct fjob){ 0, next[0]++ };
        assert(venus_streams_submit(q, &owners[0], 0));
    }
    assert(venus_streams_join_all(q) && atomic_load(&flood_done) == 24);
    venus_streams_destroy(q);
}

/* -------------------------------------------------------------- the model */

enum {
    NPOOL = 4, CBPP = 3, NCB = NPOOL * CBPP, MAXEV = 8192,
    RING_BYTES = 128 * 1024, CTRL_BYTES = 16, REPLY_BYTES = 4096,
    ARENA_BYTES = 40 << 20,
    ID_DEV = 90, ID_QUEUE = 91, ID_POOL = 200, ID_CB = 100, ID_PIPE = 300, ID_LAYOUT = 400,
    ID_DPOOL = 500, ID_DSLAYOUT = 600, ID_SET = 100000,
    RES_MEM = 1, RES_ARENA = 2,
};

enum { EV_DRAW = 1, EV_PIPE, EV_SETS, EV_END, EV_RESET, EV_SCISSOR, EV_BEGIN };
static uint64_t ev(unsigned kind, uint64_t arg) { return ((uint64_t)kind << 56) | (arg & 0xffffffffffffffu); }

struct snapshot { unsigned n[NCB]; };

struct model {
    atomic_uint cb_n[NCB];
    uint64_t cb_ev[NCB][MAXEV];
    atomic_uint cb_ends[NCB];
    atomic_int pool_busy[NPOOL];
    atomic_uint next_set;
    atomic_uint ring_calls, offthread_calls;
    pthread_t ring_tid;
    atomic_bool ring_tid_set;
    /* work per native call, for the benchmark */
    uint64_t draw_ns, update_ns, alloc_ns, reset_ns, submit_ns;
    atomic_uint updates, allocs, dpool_resets, submits, destroys, cpool_resets, binds_dropped;
    /* expectations indexed by call number */
    struct snapshot *expect_submit, *expect_cpool_reset, *expect_destroy;
    unsigned submit_hash_n;
    uint64_t submit_hash[4096];
    /* a native call on this cb blocks until released */
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int hold_cb;
    bool hold_entered, hold_released;
    /* the soft-miss test counts these */
    atomic_uint bind_calls;
    /* native call counter for the sets a bind saw */
    uint64_t bind_hash[NCB];
};
static struct model M;

static unsigned cb_index(VkCommandBuffer cb) { return (unsigned)((uintptr_t)cb - 1000); }

static void model_reset(void)
{
    pthread_mutex_destroy(&M.mutex);
    pthread_cond_destroy(&M.cond);
    memset(&M, 0, sizeof(M));
    pthread_mutex_init(&M.mutex, NULL);
    pthread_cond_init(&M.cond, NULL);
    M.hold_cb = -1;
    atomic_store(&M.next_set, 1);
}

static void note_thread(bool ring_level)
{
    if (ring_level && !atomic_load(&M.ring_tid_set)) {
        M.ring_tid = pthread_self();
        atomic_store(&M.ring_tid_set, true);
    }
    atomic_fetch_add(&M.ring_calls, 1);
}

static void cb_enter(unsigned cb)
{
    const unsigned pool = cb / CBPP;
    /* The owner's streams never overlap, so no two threads record into one pool. */
    assert(atomic_fetch_add(&M.pool_busy[pool], 1) == 0);
    if (atomic_load(&M.ring_tid_set) && !pthread_equal(pthread_self(), M.ring_tid))
        atomic_fetch_add(&M.offthread_calls, 1);
    pthread_mutex_lock(&M.mutex);
    if (M.hold_cb == (int)cb && !M.hold_released) {
        M.hold_entered = true;
        pthread_cond_broadcast(&M.cond);
        while (!M.hold_released) pthread_cond_wait(&M.cond, &M.mutex);
    }
    pthread_mutex_unlock(&M.mutex);
}

static void cb_leave(unsigned cb) { atomic_fetch_sub(&M.pool_busy[cb / CBPP], 1); }

static void cb_event(unsigned cb, uint64_t e)
{
    const unsigned n = atomic_load_explicit(&M.cb_n[cb], memory_order_relaxed);
    if (n < MAXEV) M.cb_ev[cb][n] = e; /* huge inline streams only count */
    atomic_store_explicit(&M.cb_n[cb], n + 1, memory_order_release);
}

static VKAPI_ATTR void VKAPI_CALL fake_draw(VkCommandBuffer cmd, uint32_t vertex,
                                           uint32_t instances, uint32_t first, uint32_t base)
{
    assert(instances == 1 && first == 7 && base == 9);
    const unsigned cb = cb_index(cmd);
    cb_enter(cb);
    spin_ns(M.draw_ns);
    cb_event(cb, ev(EV_DRAW, vertex));
    cb_leave(cb);
}

static VKAPI_ATTR void VKAPI_CALL fake_pipe(VkCommandBuffer cmd, VkPipelineBindPoint point,
                                           VkPipeline pipe)
{
    assert(point == VK_PIPELINE_BIND_POINT_GRAPHICS);
    const unsigned cb = cb_index(cmd);
    cb_enter(cb);
    cb_event(cb, ev(EV_PIPE, (uintptr_t)pipe));
    cb_leave(cb);
}

static VKAPI_ATTR void VKAPI_CALL fake_scissor(VkCommandBuffer cmd, uint32_t first,
                                              uint32_t count, const VkRect2D *rects)
{
    assert(count == 1 && rects);
    const unsigned cb = cb_index(cmd);
    cb_enter(cb);
    cb_event(cb, ev(EV_SCISSOR, ((uint64_t)first << 32) | (uint32_t)rects[0].extent.width));
    cb_leave(cb);
}

static VKAPI_ATTR void VKAPI_CALL fake_bind(VkCommandBuffer cmd, VkPipelineBindPoint point,
                                           VkPipelineLayout layout, uint32_t first, uint32_t count,
                                           const VkDescriptorSet *sets, uint32_t dynamics,
                                           const uint32_t *offsets)
{
    (void)point; (void)offsets;
    assert(layout == (VkPipelineLayout)(uintptr_t)(ID_LAYOUT + 1) && !dynamics && sets);
    const unsigned cb = cb_index(cmd);
    cb_enter(cb);
    uint64_t h = first;
    for (uint32_t i = 0; i < count; i++) {
        assert(sets[i]);
        h = h * 1000003u + (uint64_t)(uintptr_t)sets[i];
    }
    M.bind_hash[cb] = h;
    atomic_fetch_add(&M.bind_calls, 1);
    cb_event(cb, ev(EV_SETS, h));
    cb_leave(cb);
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_end(VkCommandBuffer cmd)
{
    const unsigned cb = cb_index(cmd);
    cb_enter(cb);
    cb_event(cb, ev(EV_END, 0));
    atomic_fetch_add_explicit(&M.cb_ends[cb], 1, memory_order_release);
    cb_leave(cb);
    return VK_SUCCESS;
}

static void same_count(const char *what, unsigned call, unsigned cb, unsigned got, unsigned want)
{
    if (got == want) return;
    fprintf(stderr, "%s #%u: buffer %u has %u native calls, expected %u\n", what, call, cb, got, want);
    abort();
}

static void check_snapshot(const char *what, unsigned call, const struct snapshot *want, unsigned pool)
{
    for (unsigned cb = pool * CBPP; cb < (pool + 1) * CBPP; cb++)
        same_count(what, call, cb, atomic_load(&M.cb_n[cb]), want->n[cb]);
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_reset_cpool(VkDevice dev, VkCommandPool pool,
                                                      VkCommandPoolResetFlags flags)
{
    (void)dev; (void)flags;
    note_thread(true);
    const unsigned p = (unsigned)((uintptr_t)pool - 2000);
    const unsigned k = atomic_fetch_add(&M.cpool_resets, 1);
    /* Every stream recorded into this pool before the reset has finished. */
    check_snapshot("pool reset", k, &M.expect_cpool_reset[k], p);
    for (unsigned cb = p * CBPP; cb < (p + 1) * CBPP; cb++) cb_event(cb, ev(EV_RESET, k));
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL fake_destroy_cpool(VkDevice dev, VkCommandPool pool,
                                                    const VkAllocationCallbacks *cbs)
{
    (void)dev; (void)cbs;
    note_thread(true);
    const unsigned p = (unsigned)((uintptr_t)pool - 2000);
    const unsigned k = atomic_fetch_add(&M.destroys, 1);
    check_snapshot("pool destroy", k, &M.expect_destroy[k], p);
}

/* A queue submit no longer joins the streams, and Venus refuses vkQueueWaitIdle, so an empty vkQueueBindSparse (which does join
 * every stream) is the barrier of the tests that need one. */
static VKAPI_ATTR VkResult VKAPI_CALL fake_bind_sparse(VkQueue queue, uint32_t count, const VkBindSparseInfo *infos, VkFence fence)
{
    (void)queue; (void)infos; (void)fence;
    assert(!count);
    note_thread(true);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_submit(VkQueue queue, uint32_t count,
                                                 const VkSubmitInfo *submits, VkFence fence)
{
    (void)queue; (void)fence;
    note_thread(true);
    const unsigned k = atomic_fetch_add(&M.submits, 1);
    uint64_t h = 0;
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t j = 0; j < submits[i].commandBufferCount; j++) {
            const unsigned cb = cb_index(submits[i].pCommandBuffers[j]);
            /* Everything recorded before this submit is complete, and ended. */
            same_count("queue submit", k, cb, atomic_load_explicit(&M.cb_n[cb], memory_order_acquire),
                       M.expect_submit[k].n[cb]);
            assert(atomic_load(&M.cb_ends[cb]));
            h = h * 1000003u + M.cb_ev[cb][M.expect_submit[k].n[cb] - 1] + cb;
        }
    }
    spin_ns(M.submit_ns);
    assert(k < 4096);
    M.submit_hash[k] = h;
    M.submit_hash_n = k + 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL fake_update(VkDevice dev, uint32_t writes,
                                             const VkWriteDescriptorSet *w, uint32_t copies,
                                             const VkCopyDescriptorSet *c)
{
    (void)dev; (void)w; (void)c;
    assert(!writes && !copies);
    note_thread(true);
    atomic_fetch_add(&M.updates, 1);
    spin_ns(M.update_ns);
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_alloc(VkDevice dev, const VkDescriptorSetAllocateInfo *info,
                                                VkDescriptorSet *sets)
{
    (void)dev;
    note_thread(true);
    for (uint32_t i = 0; i < info->descriptorSetCount; i++)
        sets[i] = (VkDescriptorSet)(uintptr_t)(ID_SET * 10 + atomic_fetch_add(&M.next_set, 1));
    atomic_fetch_add(&M.allocs, 1);
    spin_ns(M.alloc_ns);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_reset_dpool(VkDevice dev, VkDescriptorPool pool,
                                                      VkDescriptorPoolResetFlags flags)
{
    (void)dev; (void)pool; (void)flags;
    note_thread(true);
    atomic_fetch_add(&M.dpool_resets, 1);
    spin_ns(M.reset_ns);
    return VK_SUCCESS;
}

/* ---------------------------------------------------------------- wire */

struct wire { uint8_t *p; size_t n, cap; };

static void w_need(struct wire *w, size_t n)
{
    if (w->n + n <= w->cap) return;
    w->cap = (w->n + n) * 2 + 256;
    w->p = realloc(w->p, w->cap);
    assert(w->p);
}
static void put32(struct wire *w, uint32_t v) { w_need(w, 4); memcpy(w->p + w->n, &v, 4); w->n += 4; }
static void put64(struct wire *w, uint64_t v) { w_need(w, 8); memcpy(w->p + w->n, &v, 8); w->n += 8; }
static void head(struct wire *w, uint32_t type, uint32_t flags) { put32(w, type); put32(w, flags); }

static void w_draw(struct wire *w, unsigned cb, uint32_t vertex)
{
    head(w, VK_COMMAND_TYPE_vkCmdDraw_EXT, 0);
    put64(w, ID_CB + cb); put32(w, vertex); put32(w, 1); put32(w, 7); put32(w, 9);
}
static void w_pipe(struct wire *w, unsigned cb, unsigned pipe)
{
    head(w, VK_COMMAND_TYPE_vkCmdBindPipeline_EXT, 0);
    put64(w, ID_CB + cb); put32(w, VK_PIPELINE_BIND_POINT_GRAPHICS); put64(w, ID_PIPE + pipe);
}
static void w_scissor(struct wire *w, unsigned cb, uint32_t first, uint32_t width)
{
    head(w, VK_COMMAND_TYPE_vkCmdSetScissor_EXT, 0);
    put64(w, ID_CB + cb); put32(w, first); put32(w, 1); put64(w, 1);
    put32(w, 0); put32(w, 0); put32(w, width); put32(w, 5); /* offset x,y; extent w,h */
}
static void w_bind(struct wire *w, unsigned cb, uint32_t first, unsigned n, const uint64_t *sets)
{
    head(w, VK_COMMAND_TYPE_vkCmdBindDescriptorSets_EXT, 0);
    put64(w, ID_CB + cb); put32(w, VK_PIPELINE_BIND_POINT_GRAPHICS); put64(w, ID_LAYOUT);
    put32(w, first); put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n; i++) put64(w, sets[i]);
    put32(w, 0); put64(w, 0);
}
static void w_end(struct wire *w, unsigned cb, uint32_t flags)
{
    head(w, VK_COMMAND_TYPE_vkEndCommandBuffer_EXT, flags);
    put64(w, ID_CB + cb);
}
static void w_update(struct wire *w)
{
    head(w, VK_COMMAND_TYPE_vkUpdateDescriptorSets_EXT, 0);
    put64(w, ID_DEV); put32(w, 0); put64(w, 0); put32(w, 0); put64(w, 0);
}
static void w_alloc(struct wire *w, unsigned dpool, unsigned n, const uint64_t *ids)
{
    head(w, VK_COMMAND_TYPE_vkAllocateDescriptorSets_EXT, 0);
    put64(w, ID_DEV); put64(w, 1);
    put32(w, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO); put64(w, 0);
    put64(w, ID_DPOOL + dpool); put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n; i++) put64(w, ID_DSLAYOUT);
    put64(w, n);
    for (unsigned i = 0; i < n; i++) put64(w, ids[i]);
}
static void w_reset_dpool(struct wire *w, unsigned dpool)
{
    head(w, VK_COMMAND_TYPE_vkResetDescriptorPool_EXT, 0);
    put64(w, ID_DEV); put64(w, ID_DPOOL + dpool); put32(w, 0);
}
static void w_reset_cpool(struct wire *w, unsigned pool)
{
    head(w, VK_COMMAND_TYPE_vkResetCommandPool_EXT, 0);
    put64(w, ID_DEV); put64(w, ID_POOL + pool); put32(w, 0);
}
static void w_destroy_cpool(struct wire *w, unsigned pool)
{
    head(w, VK_COMMAND_TYPE_vkDestroyCommandPool_EXT, 0);
    put64(w, ID_DEV); put64(w, ID_POOL + pool); put64(w, 0);
}
static void w_submit(struct wire *w, unsigned n, const unsigned *cbs)
{
    head(w, VK_COMMAND_TYPE_vkQueueSubmit_EXT, 0);
    put64(w, ID_QUEUE);
    put32(w, n ? 1 : 0);
    if (!n) { put64(w, 0); put64(w, 0); return; }
    put64(w, 1);
    put32(w, VK_STRUCTURE_TYPE_SUBMIT_INFO); put64(w, 0);
    put32(w, 0); put64(w, 0); put64(w, 0);
    put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n; i++) put64(w, ID_CB + cbs[i]);
    put32(w, 0); put64(w, 0);
    put64(w, 0); /* no fence */
}
static void w_join_barrier(struct wire *w)
{
    head(w, VK_COMMAND_TYPE_vkQueueBindSparse_EXT, 0);
    put64(w, ID_QUEUE);
    put32(w, 0); put64(w, 0); /* no bind infos */
    put64(w, 0);              /* no fence */
}

/* Stream storage: one big shared-memory resource, appended to. */
struct arena { uint8_t *mem; size_t used; };

static size_t arena_put(struct arena *a, const struct wire *w)
{
    const size_t at = a->used;
    assert(at + w->n <= ARENA_BYTES);
    memcpy(a->mem + at, w->p, w->n);
    a->used += (w->n + 7) & ~(size_t)7;
    return at;
}

static void w_exec(struct wire *w, unsigned n, const size_t *offset, const size_t *size, bool reply)
{
    head(w, VK_COMMAND_TYPE_vkExecuteCommandStreamsMESA_EXT, 0);
    put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n; i++) { put32(w, RES_ARENA); put64(w, offset[i]); put64(w, size[i]); }
    if (reply) {
        put64(w, n);
        for (unsigned i = 0; i < n; i++) put64(w, 0);
    } else {
        put64(w, 0);
    }
    put32(w, 0); put64(w, 0); put32(w, 0);
}

/* ------------------------------------------------------------- fixture */

struct fixture {
    struct vkr_context c;
    struct vkr_device *dev;
    struct vkr_queue *queue;
    struct vkr_command_pool *pools[NPOOL];
    struct vkr_command_buffer *cbs[NCB];
    struct vkr_descriptor_pool *dpools[2];
    struct vkr_ring *ring;
    uint8_t *mem;
    struct vkr_resource memory, stream;
    struct arena arena;
    uint32_t tail;
    unsigned workers;
    pthread_t stopper;
};

static void obj(struct vkr_object *o, VkObjectType type, uint64_t id, uint64_t handle)
{
    o->type = type;
    o->id = id;
    o->handle.u64 = handle;
}

static struct fixture *fx_create(unsigned workers, uint32_t start_head)
{
    model_reset();
    struct fixture *f = calloc(1, sizeof(*f));
    assert(f);
    struct vkr_context *c = &f->c;
    c->ctx_id = 13;
    c->stream_workers = workers;
    f->workers = workers;
    assert(mtx_init(&c->object_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c->resource_mutex, mtx_plain) == thrd_success);
    assert(mtx_init(&c->wait_ring.mutex, mtx_plain) == thrd_success);
    assert(cnd_init(&c->wait_ring.cond) == thrd_success);
    list_inithead(&c->rings);
    assert(vkr_object_table_init(&c->object_table));
    assert(vkr_object_table_init(&c->set_table));
    c->resource_table = _mesa_hash_table_create(NULL, _mesa_hash_u32, _mesa_key_u32_equal);
    assert(c->resource_table);
    assert(vkr_cs_decoder_init(&c->decoder, c) == thrd_success);
    assert(vkr_cs_encoder_init(&c->encoder, &c->cs_fatal_error) == thrd_success);
    c->dispatch.data = c;
    c->dispatch.encoder = (struct vn_cs_encoder *)&c->encoder;
    c->dispatch.decoder = (struct vn_cs_decoder *)&c->decoder;
    vkr_context_init_transport_dispatch(c);
    vkr_context_init_command_pool_dispatch(c);
    vkr_context_init_command_buffer_dispatch(c);
    vkr_context_init_descriptor_pool_dispatch(c);
    vkr_context_init_descriptor_set_dispatch(c);
    vkr_context_init_queue_dispatch(c);

    f->dev = calloc(1, sizeof(*f->dev));
    assert(f->dev);
    obj(&f->dev->base, VK_OBJECT_TYPE_DEVICE, ID_DEV, 1);
    f->dev->proc_table = (struct vn_device_proc_table){
        .CmdDraw = fake_draw, .CmdBindPipeline = fake_pipe, .CmdSetScissor = fake_scissor,
        .CmdBindDescriptorSets = fake_bind, .EndCommandBuffer = fake_end,
        .ResetCommandPool = fake_reset_cpool, .DestroyCommandPool = fake_destroy_cpool,
        .QueueSubmit = fake_submit, .QueueBindSparse = fake_bind_sparse, .UpdateDescriptorSets = fake_update,
        .AllocateDescriptorSets = fake_alloc, .ResetDescriptorPool = fake_reset_dpool,
    };
    assert(mtx_init(&f->dev->object_mutex, mtx_plain) == thrd_success);
    list_inithead(&f->dev->objects);
    vkr_context_add_object(c, &f->dev->base);

    f->queue = calloc(1, sizeof(*f->queue));
    assert(f->queue);
    obj(&f->queue->base, VK_OBJECT_TYPE_QUEUE, ID_QUEUE, 92);
    f->queue->context = c;
    f->queue->device = f->dev;
    assert(mtx_init(&f->queue->vk_mutex, mtx_plain) == thrd_success);
    vkr_context_add_object(c, &f->queue->base);

    for (unsigned p = 0; p < NPOOL; p++) {
        f->pools[p] = calloc(1, sizeof(*f->pools[p]));
        assert(f->pools[p]);
        obj(&f->pools[p]->base, VK_OBJECT_TYPE_COMMAND_POOL, ID_POOL + p, 2000 + p);
        list_inithead(&f->pools[p]->command_buffers);
        vkr_device_add_object(c, f->dev, &f->pools[p]->base);
        for (unsigned i = 0; i < CBPP; i++) {
            const unsigned cb = p * CBPP + i;
            f->cbs[cb] = calloc(1, sizeof(*f->cbs[cb]));
            assert(f->cbs[cb]);
            obj(&f->cbs[cb]->base, VK_OBJECT_TYPE_COMMAND_BUFFER, ID_CB + cb, 1000 + cb);
            f->cbs[cb]->pool = f->pools[p];
            f->cbs[cb]->device = f->dev;
            list_add(&f->cbs[cb]->base.track_head, &f->pools[p]->command_buffers);
            vkr_context_add_object(c, &f->cbs[cb]->base);
        }
    }
    for (unsigned i = 0; i < 4; i++) {
        struct vkr_object *p = calloc(1, sizeof(*p));
        assert(p);
        obj(p, VK_OBJECT_TYPE_PIPELINE, ID_PIPE + i, 3000 + i);
        vkr_context_add_object(c, p);
    }
    struct vkr_object *layout = calloc(1, sizeof(*layout));
    assert(layout);
    obj(layout, VK_OBJECT_TYPE_PIPELINE_LAYOUT, ID_LAYOUT, ID_LAYOUT + 1);
    vkr_context_add_object(c, layout);
    struct vkr_descriptor_set_layout *dsl = calloc(1, sizeof(*dsl));
    assert(dsl);
    obj(&dsl->base, VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, ID_DSLAYOUT, 611);
    vkr_context_add_object(c, &dsl->base);
    for (unsigned i = 0; i < 2; i++) {
        f->dpools[i] = calloc(1, sizeof(*f->dpools[i]));
        assert(f->dpools[i]);
        obj(&f->dpools[i]->base, VK_OBJECT_TYPE_DESCRIPTOR_POOL, ID_DPOOL + i, 700 + i);
        vkr_context_add_object(c, &f->dpools[i]->base);
    }

    const size_t mem_size = CTRL_BYTES + RING_BYTES + REPLY_BYTES;
    f->mem = calloc(1, mem_size);
    f->arena.mem = calloc(1, ARENA_BYTES);
    assert(f->mem && f->arena.mem);
    f->memory = (struct vkr_resource){ .res_id = RES_MEM, .fd_type = VIRGL_RESOURCE_FD_SHM,
                                       .u.data = f->mem, .size = mem_size };
    f->stream = (struct vkr_resource){ .res_id = RES_ARENA, .fd_type = VIRGL_RESOURCE_FD_SHM,
                                       .u.data = f->arena.mem, .size = ARENA_BYTES };
    assert(_mesa_hash_table_insert(c->resource_table, &f->memory.res_id, &f->memory));
    assert(_mesa_hash_table_insert(c->resource_table, &f->stream.res_id, &f->stream));
    struct vkr_ring_layout layout_r = {
        .resource = &f->memory, .head = {0, 4}, .tail = {4, 8}, .status = {8, 12},
        .buffer = {CTRL_BYTES, CTRL_BYTES + RING_BYTES}, .extra = {12, 16},
    };
    f->ring = vkr_ring_create(&layout_r, c, UINT64_C(1) << 40);
    assert(f->ring);
    f->ring->id = 7;
    list_add(&f->ring->head, &c->rings);
    vkr_cs_encoder_set_stream(&f->ring->encoder, &f->memory, CTRL_BYTES + RING_BYTES, REPLY_BYTES);
    f->ring->buffer.cur = f->tail = start_head;
    atomic_store(f->ring->control.head, start_head);
    atomic_store((atomic_uint *)f->ring->control.tail, start_head);
    return f;
}

static void fx_start(struct fixture *f)
{
    vkr_ring_start(f->ring);
    assert(f->ring->started);
}

static void fx_stop_ring(struct fixture *f)
{
    if (f->ring->started) assert(vkr_ring_stop(f->ring));
}

static void fx_destroy(struct fixture *f)
{
    fx_stop_ring(f);
    vkr_cs_encoder_fini(&f->ring->encoder);
    vkr_ring_destroy(f->ring);
    for (unsigned i = 0; i < 2; i++) vkr_descriptor_pool_release(&f->c, f->dpools[i]);
    _mesa_hash_table_destroy(f->c.resource_table, NULL);
    vkr_object_table_fini(&f->c.object_table, free);
    vkr_object_table_fini(&f->c.set_table, free);
    mtx_destroy(&f->dev->object_mutex);
    mtx_destroy(&f->queue->vk_mutex);
    vkr_cs_encoder_fini(&f->c.encoder);
    vkr_cs_decoder_fini(&f->c.decoder);
    cnd_destroy(&f->c.wait_ring.cond);
    mtx_destroy(&f->c.wait_ring.mutex);
    mtx_destroy(&f->c.resource_mutex);
    mtx_destroy(&f->c.object_mutex);
    free(f->mem);
    free(f->arena.mem);
    free(f);
}

/* The guest: append to the ring, wait for space on the published head. */
static bool guest_write(struct fixture *f, const void *data, size_t n)
{
    assert(n < RING_BYTES / 2);
    const uint64_t until = now_ns() + UINT64_C(20000) * 1000000;
    while ((uint32_t)(f->tail + n - vkr_ring_load_head(f->ring)) > RING_BYTES) {
        if (vkr_context_get_fatal(&f->c) || now_ns() > until) return false;
        sched_yield();
    }
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++)
        f->mem[CTRL_BYTES + ((f->tail + i) & (RING_BYTES - 1))] = p[i];
    f->tail += (uint32_t)n;
    atomic_store((atomic_uint *)f->ring->control.tail, f->tail);
    return true;
}

static bool guest_wait_drained(struct fixture *f, unsigned ms)
{
    const uint64_t until = now_ns() + (uint64_t)ms * 1000000;
    while (vkr_ring_load_head(f->ring) != f->tail) {
        if (vkr_context_get_fatal(&f->c) || now_ns() > until) return false;
        sched_yield();
    }
    return true;
}

/* ------------------------------------------------------------ the mixes */

struct stream_rec { unsigned cb, ordinal; atomic_uint end_off; };

struct script {
    struct wire *chunk;       /* ring commands, in order */
    unsigned *kind;           /* 0 plain, 1 = exec chunk with stream record index+1 */
    unsigned nchunk, capchunk;
    unsigned frames;
    struct stream_rec *streams;
    unsigned nstream;
    unsigned expect_n[NCB];   /* running expected event counts */
    uint64_t *expect_ev[NCB];
    struct snapshot *submit, *cpool_reset, *destroy;
    unsigned nsubmit, ncpool_reset, ndestroy;
    unsigned ends[NCB];
    unsigned sets_alive;
};

static struct wire *chunk_new(struct script *s, unsigned kind)
{
    if (s->nchunk == s->capchunk) {
        s->capchunk = s->capchunk ? s->capchunk * 2 : 256;
        s->chunk = realloc(s->chunk, s->capchunk * sizeof(*s->chunk));
        s->kind = realloc(s->kind, s->capchunk * sizeof(*s->kind));
        assert(s->chunk && s->kind);
    }
    s->chunk[s->nchunk] = (struct wire){0};
    s->kind[s->nchunk] = kind;
    return &s->chunk[s->nchunk++];
}

static void expect(struct script *s, unsigned cb, uint64_t e)
{
    if (!s->expect_ev[cb]) s->expect_ev[cb] = calloc(MAXEV, sizeof(uint64_t));
    assert(s->expect_n[cb] < MAXEV);
    s->expect_ev[cb][s->expect_n[cb]++] = e;
}

static void snap(struct snapshot **list, unsigned *n, const struct script *s)
{
    *list = realloc(*list, (*n + 1) * sizeof(**list));
    for (unsigned cb = 0; cb < NCB; cb++) (*list)[*n].n[cb] = s->expect_n[cb];
    (*n)++;
}

static uint64_t rng_state;
static uint32_t rnd(void)
{
    rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rng_state >> 33);
}

/* The exec chunk of a recording whose last command is the stream's own end:
 * the monitor checks that the ring head never passes it before the end ran. */
static void exec_chunk(struct script *s, unsigned n, const size_t *off, const size_t *size,
                       unsigned cb, unsigned ordinal)
{
    struct wire *w = chunk_new(s, 0);
    if (ordinal) {
        s->streams = realloc(s->streams, (s->nstream + 1) * sizeof(*s->streams));
        assert(s->streams);
        s->streams[s->nstream].cb = cb;
        s->streams[s->nstream].ordinal = ordinal;
        atomic_init(&s->streams[s->nstream].end_off, 0);
        s->kind[s->nchunk - 1] = ++s->nstream;
    }
    w_exec(w, n, off, size, false);
}

/* One recorded command buffer, as the guest driver emits it: bind pipeline,
 * scissor, bind this frame's sets, draws, end. The shape varies per cb:
 * 0 whole buffer in one stream, 1 end issued directly on the ring, 2 two
 * segments in one call, 3 all on the ring, 4 two streams back to back. */
static void record(struct script *s, struct arena *arena, unsigned cb, unsigned shape,
                   unsigned frame, const uint64_t *sets, unsigned nsets, uint64_t set_hash)
{
    struct wire head_part = {0}, draw_part = {0};
    const unsigned pipe = rnd() % 4;
    const unsigned draws = 3 + rnd() % 20;
    w_pipe(&head_part, cb, pipe);
    expect(s, cb, ev(EV_PIPE, 3000 + pipe));
    w_scissor(&head_part, cb, frame & 3, 100 + frame);
    expect(s, cb, ev(EV_SCISSOR, ((uint64_t)(frame & 3) << 32) | (100 + frame)));
    w_bind(&head_part, cb, 0, nsets, sets);
    expect(s, cb, ev(EV_SETS, set_hash));
    for (unsigned i = 0; i < draws; i++) {
        w_draw(&draw_part, cb, frame * 1000 + i);
        expect(s, cb, ev(EV_DRAW, frame * 1000 + i));
    }
    expect(s, cb, ev(EV_END, 0));
    s->ends[cb]++;
    const unsigned ordinal = s->ends[cb];

    switch (shape) {
    case 0: {
        w_end(&draw_part, cb, 0);
        struct wire body = {0};
        w_need(&body, head_part.n + draw_part.n);
        memcpy(body.p, head_part.p, head_part.n);
        memcpy(body.p + head_part.n, draw_part.p, draw_part.n);
        body.n = head_part.n + draw_part.n;
        size_t off = arena_put(arena, &body), size = body.n;
        exec_chunk(s, 1, &off, &size, cb, ordinal);
        free(body.p);
        break;
    }
    case 1: {
        struct wire body = {0};
        w_need(&body, head_part.n + draw_part.n);
        memcpy(body.p, head_part.p, head_part.n);
        memcpy(body.p + head_part.n, draw_part.p, draw_part.n);
        body.n = head_part.n + draw_part.n;
        size_t off = arena_put(arena, &body), size = body.n;
        exec_chunk(s, 1, &off, &size, cb, 0);
        w_end(chunk_new(s, 0), cb, 0);
        free(body.p);
        break;
    }
    case 2: {
        w_end(&draw_part, cb, 0);
        size_t off[2] = { arena_put(arena, &head_part), arena_put(arena, &draw_part) };
        size_t size[2] = { head_part.n, draw_part.n };
        exec_chunk(s, 2, off, size, cb, ordinal);
        break;
    }
    case 3: {
        struct wire *w = chunk_new(s, 0);
        w_need(w, head_part.n + draw_part.n);
        memcpy(w->p, head_part.p, head_part.n);
        memcpy(w->p + head_part.n, draw_part.p, draw_part.n);
        w->n = head_part.n + draw_part.n;
        w_end(w, cb, 0);
        break;
    }
    default: {
        w_end(&draw_part, cb, 0);
        size_t offa = arena_put(arena, &head_part), sizea = head_part.n;
        size_t offb = arena_put(arena, &draw_part), sizeb = draw_part.n;
        exec_chunk(s, 1, &offa, &sizea, cb, 0);
        exec_chunk(s, 1, &offb, &sizeb, cb, 0);
        break;
    }
    }
    free(head_part.p);
    free(draw_part.p);
}

/* Draw the expected hash of the sets a bind saw: sets are numbered in the order
 * the ring allocates them, which is the script order, so the native handle of
 * the k-th allocated set is known here. */
static uint64_t bind_hash_for(unsigned nsets, unsigned first_alloc_index)
{
    uint64_t h = 0; /* first == 0 */
    for (unsigned i = 0; i < nsets; i++)
        h = h * 1000003u + (uint64_t)(ID_SET * 10 + first_alloc_index + i);
    return h;
}

static void script_free(struct script *s)
{
    for (unsigned i = 0; i < s->nchunk; i++) free(s->chunk[i].p);
    free(s->chunk);
    free(s->kind);
    free(s->streams);
    free(s->submit);
    free(s->cpool_reset);
    free(s->destroy);
    for (unsigned cb = 0; cb < NCB; cb++) free(s->expect_ev[cb]);
    memset(s, 0, sizeof(*s));
}

/* A frame: updates and allocations on the ring, recordings (streams and
 * direct), a submit, a pool reset now and then. Returns the number of sets. */
static void gen_mix(struct script *s, struct arena *arena, uint64_t seed, unsigned frames)
{
    rng_state = seed;
    s->frames = frames;
    unsigned next_set_id = 1, alloc_index = 1;
    uint64_t sets[2];
    for (unsigned f = 0; f < frames; f++) {
        for (unsigned i = 0, n = 2 + rnd() % 6; i < n; i++) w_update(chunk_new(s, 0));
        const unsigned dpool = f & 1;
        const unsigned nsets = 1 + rnd() % 2;
        for (unsigned i = 0; i < nsets; i++) sets[i] = ID_SET + next_set_id++;
        w_alloc(chunk_new(s, 0), dpool, nsets, sets);
        const unsigned first_alloc = alloc_index;
        alloc_index += nsets;

        unsigned recorded[4], nrec = 0;
        const unsigned ncb = 2 + rnd() % 3;
        for (unsigned k = 0; k < ncb; k++) {
            const unsigned pool = (f + k) % NPOOL;
            const unsigned cb = pool * CBPP + (f / NPOOL + k) % CBPP;
            bool dup = false;
            for (unsigned r = 0; r < nrec; r++) dup |= recorded[r] == cb;
            if (dup) continue;
            /* A pool that was recorded into since its last reset is reset first
             * (the native pool reset appends a reset event to each buffer). */
            if (s->expect_n[cb] && (rnd() & 1)) {
                snap(&s->cpool_reset, &s->ncpool_reset, s);
                for (unsigned i = pool * CBPP; i < (pool + 1) * CBPP; i++)
                    expect(s, i, ev(EV_RESET, s->ncpool_reset - 1));
                w_reset_cpool(chunk_new(s, 0), pool);
            }
            record(s, arena, cb, rnd() % 5, f, sets, nsets, bind_hash_for(nsets, first_alloc));
            recorded[nrec++] = cb;
            for (unsigned i = 0, n = rnd() % 4; i < n; i++) w_update(chunk_new(s, 0));
        }
        /* The other pool's sets are no longer in use: reset it. No join: this
         * frame's streams may still be recording while it runs. */
        w_reset_dpool(chunk_new(s, 0), (f + 1) & 1);
        snap(&s->submit, &s->nsubmit, s);
        w_submit(chunk_new(s, 0), nrec, recorded);
    }
}

/* A random walk over the same vocabulary, in any order the guest could emit it: descriptor updates and allocations on two
 * pools, recordings of any buffer in any of the five shapes (binding sets of either pool, buffers recorded twice before a
 * submit, a pool reset under a pending buffer), submits of any subset, resets of a descriptor pool only once no pending
 * buffer bound its sets (the rule that makes the reset's invalidation harmless), command pool resets anywhere. The model
 * expectations are written as in gen_mix, so every run is checked against them as well as against the serial replay. */
static void gen_fuzz(struct script *s, struct arena *arena, uint64_t seed, unsigned ops)
{
    rng_state = seed;
    s->frames = ops;
    struct live { uint64_t id; unsigned native; } live[2][8];
    unsigned nlive[2] = {0, 0}, next_set_id = 1, alloc_index = 1;
    bool pending[NCB] = {0};
    unsigned bound[NCB] = {0};
    for (unsigned op = 0; op < ops; op++) {
        const unsigned r = rnd() % 100;
        if (r < 15) {
            for (unsigned i = 0, n = 1 + rnd() % 3; i < n; i++) w_update(chunk_new(s, 0));
        } else if (r < 35) {
            const unsigned d = rnd() & 1, n = 1 + rnd() % 2;
            if (nlive[d] + n > 8) continue;
            uint64_t ids[2];
            for (unsigned i = 0; i < n; i++) {
                ids[i] = ID_SET + next_set_id++;
                live[d][nlive[d]++] = (struct live){ ids[i], alloc_index++ };
            }
            w_alloc(chunk_new(s, 0), d, n, ids);
        } else if (r < 68) {
            const unsigned cb = rnd() % NCB, pool = cb / CBPP;
            unsigned d = rnd() & 1;
            if (!nlive[d]) d ^= 1;
            if (!nlive[d]) continue;
            if (s->expect_n[cb] && (rnd() & 1)) {
                snap(&s->cpool_reset, &s->ncpool_reset, s);
                for (unsigned i = pool * CBPP; i < (pool + 1) * CBPP; i++) {
                    expect(s, i, ev(EV_RESET, s->ncpool_reset - 1));
                    pending[i] = false;
                    bound[i] = 0;
                }
                w_reset_cpool(chunk_new(s, 0), pool);
            }
            const unsigned nsets = nlive[d] > 1 && (rnd() & 1) ? 2 : 1;
            const unsigned first = rnd() % (nlive[d] - nsets + 1);
            uint64_t ids[2], h = 0;
            for (unsigned i = 0; i < nsets; i++) {
                ids[i] = live[d][first + i].id;
                h = h * 1000003u + (uint64_t)(ID_SET * 10 + live[d][first + i].native);
            }
            record(s, arena, cb, rnd() % 5, op, ids, nsets, h);
            pending[cb] = true;
            bound[cb] |= 1u << d;
        } else if (r < 75) {
            const unsigned d = rnd() & 1;
            bool busy = false;
            for (unsigned cb = 0; cb < NCB; cb++) busy |= pending[cb] && (bound[cb] & (1u << d));
            if (busy) continue;
            w_reset_dpool(chunk_new(s, 0), d);
            nlive[d] = 0;
        } else if (r < 92) {
            unsigned list[4], n = 0;
            if (rnd() % 4 == 0) { /* a fence or semaphore signal: names no buffer, waits for no stream */
                snap(&s->submit, &s->nsubmit, s);
                w_submit(chunk_new(s, 0), 0, NULL);
                continue;
            }
            const unsigned want = 1 + rnd() % 4;
            for (unsigned k = 0, cb = rnd() % NCB; k < NCB && n < want; k++, cb = (cb + 1) % NCB)
                if (pending[cb]) list[n++] = cb;
            if (!n) continue;
            snap(&s->submit, &s->nsubmit, s);
            w_submit(chunk_new(s, 0), n, list);
            for (unsigned i = 0; i < n; i++) { pending[list[i]] = false; bound[list[i]] = 0; }
        } else {
            const unsigned pool = rnd() % NPOOL;
            snap(&s->cpool_reset, &s->ncpool_reset, s);
            for (unsigned i = pool * CBPP; i < (pool + 1) * CBPP; i++) {
                expect(s, i, ev(EV_RESET, s->ncpool_reset - 1));
                pending[i] = false;
                bound[i] = 0;
            }
            w_reset_cpool(chunk_new(s, 0), pool);
        }
    }
    for (;;) {
        unsigned list[4], n = 0;
        for (unsigned cb = 0; cb < NCB && n < 4; cb++)
            if (pending[cb]) list[n++] = cb;
        if (!n) break;
        snap(&s->submit, &s->nsubmit, s);
        w_submit(chunk_new(s, 0), n, list);
        for (unsigned i = 0; i < n; i++) pending[list[i]] = false;
    }
}

static void expect_install(struct script *s)
{
    M.expect_submit = s->submit;
    M.expect_cpool_reset = s->cpool_reset;
    M.expect_destroy = s->destroy;
}

struct feed {
    struct fixture *f;
    struct script *s;
    atomic_bool done, stop;
};

static void *monitor_thread(void *p)
{
    struct feed *fd = p;
    struct fixture *f = fd->f;
    struct script *s = fd->s;
    uint32_t last = vkr_ring_load_head(f->ring);
    while (!atomic_load(&fd->stop)) {
        const uint32_t h = vkr_ring_load_head(f->ring);
        /* The head only moves forward... */
        assert((int32_t)(h - last) >= 0);
        last = h;
        /* ...and never past a stream that has not finished. */
        for (unsigned i = 0; i < s->nstream; i++) {
            const uint32_t end = atomic_load(&s->streams[i].end_off);
            if (!end) continue;
            if ((int32_t)(h - end) >= 0)
                assert(atomic_load_explicit(&M.cb_ends[s->streams[i].cb], memory_order_acquire) >=
                       s->streams[i].ordinal);
        }
        sched_yield();
    }
    return NULL;
}

struct mix_result {
    uint64_t cb_hash[NCB];
    unsigned cb_n[NCB];
    unsigned submit_n;
    uint64_t submit_hash[256];
    unsigned offthread, ring_calls, objects, updates, allocs, dpool_resets;
    uint32_t final_head;
    uint64_t elapsed_ns;
};

static uint64_t hash_events(const uint64_t *e, unsigned n)
{
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < n; i++) h = (h ^ e[i]) * 1099511628211ull;
    return h;
}

static bool mix_fuzz; /* run_mix replays a gen_fuzz script instead of a gen_mix one */

static struct mix_result run_mix(unsigned workers, uint64_t seed, unsigned frames, bool verify,
                                 uint32_t start_head)
{
    struct fixture *f = fx_create(workers, start_head);
    struct script s = {0};
    if (mix_fuzz)
        gen_fuzz(&s, &f->arena, seed, frames);
    else
        gen_mix(&s, &f->arena, seed, frames);
    expect_install(&s);
    fx_start(f);

    struct feed fd = { .f = f, .s = &s };
    pthread_t mon;
    assert(!pthread_create(&mon, NULL, monitor_thread, &fd));
    const uint64_t begin = now_ns();
    for (unsigned i = 0; i < s.nchunk; i++) {
        const uint32_t before = f->tail;
        assert(guest_write(f, s.chunk[i].p, s.chunk[i].n));
        if (s.kind[i]) atomic_store(&s.streams[s.kind[i] - 1].end_off, f->tail);
        (void)before;
    }
    assert(guest_wait_drained(f, 20000));
    const uint64_t end = now_ns();
    atomic_store(&fd.stop, true);
    assert(!pthread_join(mon, NULL));
    assert(!vkr_context_get_fatal(&f->c));

    struct mix_result r = { .elapsed_ns = end - begin, .final_head = vkr_ring_load_head(f->ring) };
    assert(r.final_head == f->tail);
    for (unsigned cb = 0; cb < NCB; cb++) {
        r.cb_n[cb] = atomic_load(&M.cb_n[cb]);
        r.cb_hash[cb] = hash_events(M.cb_ev[cb], r.cb_n[cb]);
        if (verify) {
            assert(r.cb_n[cb] == s.expect_n[cb]);
            assert(!memcmp(M.cb_ev[cb], s.expect_ev[cb] ? s.expect_ev[cb] : (uint64_t[1]){0},
                           s.expect_n[cb] * sizeof(uint64_t)));
        }
    }
    r.submit_n = M.submit_hash_n;
    memcpy(r.submit_hash, M.submit_hash, sizeof(uint64_t) * (M.submit_hash_n < 256 ? M.submit_hash_n : 256));
    r.offthread = atomic_load(&M.offthread_calls);
    r.ring_calls = atomic_load(&M.ring_calls);
    r.objects = (unsigned)(f->c.object_table.count + f->c.set_table.count);
    r.updates = atomic_load(&M.updates);
    r.allocs = atomic_load(&M.allocs);
    r.dpool_resets = atomic_load(&M.dpool_resets);
    fx_stop_ring(f);
    if (workers) {
        /* The scheduler ran and was torn down with the ring. */
        assert(!atomic_load(&f->c.stream_claimed));
    }
    script_free(&s);
    fx_destroy(f);
    return r;
}

static void test_replay_equivalence(void)
{
    static const uint32_t starts[] = { 0, UINT32_MAX - 4093 };
    for (unsigned si = 0; si < 2; si++) {
        for (uint64_t seed = 1; seed <= 6; seed++) {
            const unsigned frames = 60 + (unsigned)seed * 20;
            const struct mix_result serial = run_mix(0, seed, frames, true, starts[si]);
            assert(!serial.offthread);
            for (unsigned workers = 2; workers <= 4; workers++) {
                const struct mix_result par = run_mix(workers, seed, frames, true, starts[si]);
                assert(par.final_head == serial.final_head);
                assert(!memcmp(par.cb_hash, serial.cb_hash, sizeof(par.cb_hash)));
                assert(!memcmp(par.cb_n, serial.cb_n, sizeof(par.cb_n)));
                assert(par.submit_n == serial.submit_n &&
                       !memcmp(par.submit_hash, serial.submit_hash, sizeof(uint64_t) * par.submit_n));
                assert(par.objects == serial.objects && par.updates == serial.updates &&
                       par.allocs == serial.allocs && par.dpool_resets == serial.dpool_resets);
                /* Recording really ran off the ring thread. */
                assert(par.offthread > 0);
            }
        }
    }
}

/* The random walks of gen_fuzz, serial against 2 to 4 workers: the same native calls per buffer in the same order with the
 * same sets, the same submits (each of which saw every call of its buffers: check_snapshot), the same object table, and a
 * head that ends where the guest's tail does. `seeds` walks of `ops` operations each. */
static void fuzz_equivalence(unsigned seeds, unsigned ops, unsigned first_workers, unsigned last_workers)
{
    static const uint32_t starts[] = { 0, UINT32_MAX - 4093 };
    mix_fuzz = true;
    for (uint64_t seed = 1; seed <= seeds; seed++) {
        const uint32_t start = starts[seed & 1];
        const struct mix_result serial = run_mix(0, 7000 + seed, ops, true, start);
        assert(!serial.offthread);
        for (unsigned workers = first_workers; workers <= last_workers; workers++) {
            const struct mix_result par = run_mix(workers, 7000 + seed, ops, true, start);
            assert(par.final_head == serial.final_head);
            assert(!memcmp(par.cb_hash, serial.cb_hash, sizeof(par.cb_hash)));
            assert(!memcmp(par.cb_n, serial.cb_n, sizeof(par.cb_n)));
            assert(par.submit_n == serial.submit_n &&
                   !memcmp(par.submit_hash, serial.submit_hash, sizeof(uint64_t) * par.submit_n));
            assert(par.objects == serial.objects && par.updates == serial.updates &&
                   par.allocs == serial.allocs && par.dpool_resets == serial.dpool_resets);
        }
    }
    mix_fuzz = false;
}

static void test_fuzz_equivalence(void) { fuzz_equivalence(12, 250, 2, 4); } /* the suite runs under MALLOC_PERTURB_, where each fixture's 40 MiB arena is filled on allocation: venus-streams --fuzz is the long run */

/* ------------------------------------------------------------- hostile */

static bool fatal_status(struct fixture *f)
{
    return atomic_load(f->ring->control.status) & VK_RING_STATUS_FATAL_BIT_MESA;
}

static void test_hostile(void)
{
    /* Streams recording into one pool, then a stream that names a buffer of
     * another pool in the same stream: a protocol violation, fatal, and the
     * foreign buffer is never recorded into. */
    {
        struct fixture *f = fx_create(3, 0);
        expect_install(&(struct script){0});
        struct wire a = {0}, tail = {0};
        w_pipe(&a, 0, 1);
        w_draw(&a, 4 /* pool 1 */, 5);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        fx_start(f);
        assert(guest_write(f, tail.p, tail.n));
        WAIT_UNTIL(vkr_context_get_fatal(&f->c) && fatal_status(f), 5000);
        assert(atomic_load(&M.cb_n[4]) == 0);
        free(a.p);
        free(tail.p);
        fx_destroy(f);
    }
    /* A recording stream that goes on to destroy the pool it records into. */
    {
        struct fixture *f = fx_create(3, 0);
        expect_install(&(struct script){0});
        struct wire a = {0}, tail = {0};
        w_draw(&a, 0, 1);
        w_destroy_cpool(&a, 0);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        fx_start(f);
        assert(guest_write(f, tail.p, tail.n));
        WAIT_UNTIL(vkr_context_get_fatal(&f->c) && fatal_status(f), 5000);
        assert(!atomic_load(&M.destroys));
        free(a.p);
        free(tail.p);
        fx_destroy(f);
    }
    /* A reply requested inside a worker stream: refused. As the first command
     * it is not eligible, so it replays inline and answers. */
    {
        struct fixture *f = fx_create(3, 0);
        expect_install(&(struct script){0});
        struct wire a = {0}, tail = {0};
        w_draw(&a, 0, 1);
        w_end(&a, 0, VK_COMMAND_GENERATE_REPLY_BIT_EXT);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        fx_start(f);
        assert(guest_write(f, tail.p, tail.n));
        WAIT_UNTIL(vkr_context_get_fatal(&f->c) && fatal_status(f), 5000);
        free(a.p);
        free(tail.p);
        fx_destroy(f);
    }
    {
        struct fixture *f = fx_create(3, 0);
        expect_install(&(struct script){0});
        struct wire a = {0}, tail = {0}, probe = {0};
        w_update(&probe);
        w_end(&a, 0, VK_COMMAND_GENERATE_REPLY_BIT_EXT);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        WAIT_UNTIL(atomic_load(&M.ring_tid_set), 5000);
        assert(guest_write(f, tail.p, tail.n));
        assert(guest_wait_drained(f, 5000));
        assert(!vkr_context_get_fatal(&f->c) && atomic_load(&M.cb_ends[0]) == 1);
        assert(!atomic_load(&M.offthread_calls)); /* inline on the ring thread */
        uint32_t reply[2];
        memcpy(reply, f->mem + CTRL_BYTES + RING_BYTES, sizeof(reply));
        assert(reply[0] == VK_COMMAND_TYPE_vkEndCommandBuffer_EXT && !reply[1]);
        free(a.p);
        free(tail.p);
        free(probe.p);
        fx_destroy(f);
    }
    /* Unclassifiable first commands replay inline: unknown buffer id (fatal as
     * in the serial path), a non-recording first command, a reply position,
     * more streams than a job holds, and an oversized stream. */
    {
        struct fixture *f = fx_create(3, 0);
        expect_install(&(struct script){0});
        struct wire probe = {0}, w = {0};
        w_update(&probe);
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        WAIT_UNTIL(atomic_load(&M.ring_tid_set), 5000);

        struct wire a = {0};
        w_draw(&a, 0, 1);
        w_end(&a, 0, 0);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        /* reply position: inline, the native calls stay on the ring thread */
        w_exec(&w, 1, &off, &size, true);
        assert(guest_write(f, w.p, w.n));
        assert(guest_wait_drained(f, 5000));
        assert(atomic_load(&M.cb_n[0]) == 2 && !atomic_load(&M.offthread_calls));
        /* nine streams: inline */
        w.n = 0;
        size_t offs[9], sizes[9];
        for (unsigned i = 0; i < 9; i++) { offs[i] = off; sizes[i] = size; }
        w_exec(&w, 9, offs, sizes, false);
        assert(guest_write(f, w.p, w.n));
        assert(guest_wait_drained(f, 5000));
        assert(atomic_load(&M.cb_n[0]) == 2 + 9 * 2 && !atomic_load(&M.offthread_calls));
        /* a stream past the job limit: inline */
        struct wire big = {0};
        for (unsigned i = 0; i < (VENUS_STREAMS_MAX_JOB_BYTES / 32) + 8; i++) w_draw(&big, 1, i);
        assert(big.n > VENUS_STREAMS_MAX_JOB_BYTES);
        size_t boff = arena_put(&f->arena, &big), bsize = big.n;
        w.n = 0;
        w_exec(&w, 1, &boff, &bsize, false);
        assert(guest_write(f, w.p, w.n));
        assert(guest_wait_drained(f, 20000));
        assert(atomic_load(&M.cb_n[1]) == big.n / 32 && !atomic_load(&M.offthread_calls));
        /* unknown buffer id: fatal, like the serial path */
        struct wire bad = {0};
        head(&bad, VK_COMMAND_TYPE_vkCmdDraw_EXT, 0);
        put64(&bad, 99999); put32(&bad, 1); put32(&bad, 1); put32(&bad, 7); put32(&bad, 9);
        size_t doff = arena_put(&f->arena, &bad), dsize = bad.n;
        w.n = 0;
        w_exec(&w, 1, &doff, &dsize, false);
        assert(guest_write(f, w.p, w.n));
        WAIT_UNTIL(vkr_context_get_fatal(&f->c) && fatal_status(f), 5000);
        free(a.p); free(big.p); free(bad.p); free(w.p); free(probe.p);
        fx_destroy(f);
    }
    /* The guest rewrites its stream storage once the call is queued: the worker
     * replays the snapshot taken at queue time. */
    {
        struct fixture *f = fx_create(2, 0);
        expect_install(&(struct script){0});
        struct wire a = {0}, tail = {0};
        for (unsigned i = 0; i < 8; i++) w_draw(&a, 0, 100 + i);
        w_end(&a, 0, 0);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        M.hold_cb = 0;
        fx_start(f);
        assert(guest_write(f, tail.p, tail.n));
        pthread_mutex_lock(&M.mutex);
        while (!M.hold_entered) pthread_cond_wait(&M.cond, &M.mutex);
        pthread_mutex_unlock(&M.mutex);
        memset(f->arena.mem + off, 0xa5, size); /* storage reuse and garbage */
        assert(vkr_ring_load_head(f->ring) == 0); /* held back behind the stream */
        pthread_mutex_lock(&M.mutex);
        M.hold_released = true;
        pthread_cond_broadcast(&M.cond);
        pthread_mutex_unlock(&M.mutex);
        assert(guest_wait_drained(f, 5000));
        assert(!vkr_context_get_fatal(&f->c) && atomic_load(&M.cb_n[0]) == 9);
        for (unsigned i = 0; i < 8; i++) assert(M.cb_ev[0][i] == ev(EV_DRAW, 100 + i));
        free(a.p); free(tail.p);
        fx_destroy(f);
    }
}

/* ---------------------------------------------------- touch, join, reset */

static void release_hold(void)
{
    pthread_mutex_lock(&M.mutex);
    M.hold_released = true;
    pthread_cond_broadcast(&M.cond);
    pthread_mutex_unlock(&M.mutex);
}

static void wait_held(void)
{
    pthread_mutex_lock(&M.mutex);
    while (!M.hold_entered) pthread_cond_wait(&M.cond, &M.mutex);
    pthread_mutex_unlock(&M.mutex);
}

static void test_ring_rules(void)
{
    /* touch: a ring command on a buffer whose stream is in flight waits. */
    {
        struct fixture *f = fx_create(3, 0);
        struct script s = {0};
        snap(&s.submit, &s.nsubmit, &s);
        M.expect_submit = s.submit;
        struct wire a = {0}, tail = {0}, probe = {0};
        w_update(&probe);
        w_draw(&a, 1, 5);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        w_end(&tail, 1, 0); /* direct, on the buffer the stream is recording */
        M.hold_cb = 1;
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        assert(guest_write(f, tail.p, tail.n));
        wait_held();
        sleep_ms(50);
        /* The end has not run: the ring thread is waiting for the stream. */
        assert(!atomic_load(&M.cb_ends[1]) && atomic_load(&M.cb_n[1]) == 0);
        release_hold();
        assert(guest_wait_drained(f, 5000));
        assert(atomic_load(&M.cb_n[1]) == 2 && M.cb_ev[1][0] == ev(EV_DRAW, 5) &&
               M.cb_ev[1][1] == ev(EV_END, 0));
        free(a.p); free(tail.p); free(probe.p); free(s.submit);
        fx_destroy(f);
    }
    /* A different pool is not touched: its direct command runs at once. */
    {
        struct fixture *f = fx_create(3, 0);
        struct wire a = {0}, tail = {0}, probe = {0};
        w_update(&probe);
        w_draw(&a, 1, 5);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        w_end(&tail, 4, 0);
        M.hold_cb = 1;
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        assert(guest_write(f, tail.p, tail.n));
        wait_held();
        WAIT_UNTIL(atomic_load(&M.cb_ends[4]) == 1, 5000);
        assert(!atomic_load(&M.cb_n[1]));
        release_hold();
        assert(guest_wait_drained(f, 5000));
        free(a.p); free(tail.p); free(probe.p);
        fx_destroy(f);
    }
    /* join: a pool reset and a destroy wait for every stream; a queue submit waits for the streams of the pools of the buffers
     * it names and for nothing else (which 0: an empty list, 4: a buffer of another pool run at once; 3: the buffer the stream
     * records waits). */
    for (unsigned which = 0; which < 5; which++) {
        const bool submit = which == 0 || which >= 3, ahead = which == 0 || which == 4;
        struct fixture *f = fx_create(3, 0);
        struct script s = {0};
        s.expect_n[1] = which >= 3 ? 2 : 1; /* the draw, and the end of a buffer that is submitted */
        for (unsigned cb = 0; cb < NCB; cb++) if (cb != 1) s.expect_n[cb] = which == 4 && cb == 4 ? 2 : 0;
        if (submit) snap(&s.submit, &s.nsubmit, &s);
        if (which == 1) { snap(&s.cpool_reset, &s.ncpool_reset, &s); }
        if (which == 2) { snap(&s.destroy, &s.ndestroy, &s); }
        expect_install(&s);
        struct wire a = {0}, tail = {0}, probe = {0};
        w_update(&probe);
        if (which == 4) { w_draw(&probe, 4, 7); w_end(&probe, 4, 0); } /* a recorded buffer of the other pool */
        w_draw(&a, 1, 5);
        if (which >= 3) w_end(&a, 1, 0);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        w_update(&tail); /* work that overlaps the stream */
        if (which == 0) {
            w_submit(&tail, 0, NULL);
        } else if (which == 1) {
            w_reset_cpool(&tail, 0 /* cb 1 is in pool 0 */);
        } else if (which == 2) {
            w_destroy_cpool(&tail, 0);
        } else {
            const unsigned named = which == 3 ? 1 : 4;
            w_submit(&tail, 1, &named);
        }
        M.hold_cb = 1;
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        assert(guest_write(f, tail.p, tail.n));
        wait_held();
        WAIT_UNTIL(atomic_load(&M.updates) == 2, 5000); /* ring ran ahead of the stream */
        if (ahead) WAIT_UNTIL(atomic_load(&M.submits) == 1, 5000);
        sleep_ms(30);
        assert(atomic_load(&M.submits) == (ahead ? 1u : 0u) && !atomic_load(&M.cpool_resets) && !atomic_load(&M.destroys));
        assert(!atomic_load(&M.cb_n[1])); /* the stream is still held in the middle of its first call */
        release_hold();
        assert(guest_wait_drained(f, 5000));
        assert(!vkr_context_get_fatal(&f->c));
        assert(atomic_load(&M.submits) == (submit ? 1u : 0u) && atomic_load(&M.cpool_resets) == (which == 1) &&
               atomic_load(&M.destroys) == (which == 2));
        free(a.p); free(tail.p); free(probe.p); free(s.submit); free(s.cpool_reset); free(s.destroy);
        if (which == 2) {
            /* The pool and its buffers are gone from the table. */
            assert(!vkr_context_get_object(&f->c, ID_POOL));
            for (unsigned i = 0; i < CBPP; i++) assert(!vkr_context_get_object(&f->c, ID_CB + i));
            /* the fixture frees the remaining objects; the pool's are gone */
            for (unsigned i = 0; i < CBPP; i++) f->cbs[i] = NULL;
            f->pools[0] = NULL;
        }
        fx_destroy(f);
    }
    /* A descriptor pool reset needs no join, except for a pool that frees its
     * sets one by one (native handles whose memory a worker's bind may read). */
    for (unsigned freeing = 0; freeing < 2; freeing++) {
        struct fixture *f = fx_create(3, 0);
        struct script s = {0};
        expect_install(&s);
        f->dpools[0]->flags = freeing ? VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT : 0;
        struct wire a = {0}, tail = {0};
        w_draw(&a, 1, 5);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        w_reset_dpool(&tail, 0);
        M.hold_cb = 1;
        fx_start(f);
        assert(guest_write(f, tail.p, tail.n));
        wait_held();
        if (freeing) {
            sleep_ms(50);
            assert(!atomic_load(&M.dpool_resets)); /* waited for the stream */
        } else {
            WAIT_UNTIL(atomic_load(&M.dpool_resets) == 1, 5000); /* ran ahead of it */
            assert(atomic_load(&M.cb_n[1]) == 0);
        }
        release_hold();
        assert(guest_wait_drained(f, 5000));
        assert(atomic_load(&M.dpool_resets) == 1 && atomic_load(&M.cb_n[1]) == 1);
        free(a.p); free(tail.p);
        fx_destroy(f);
    }
}

/* A descriptor pool reset between queueing a stream and its replay does not
 * stop the ring; the stream's bind of a removed set is dropped, a bind of a set
 * that never existed is the same fatal as in the serial path. */
static void test_descriptor_reset_race(void)
{
    {
        struct fixture *f = fx_create(3, 0);
        struct script s = {0};
        expect_install(&s);
        struct wire probe = {0}, tail = {0};
        w_update(&probe);
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        uint64_t ids[2] = { ID_SET + 1, ID_SET + 2 };
        w_alloc(&tail, 0, 2, ids);
        assert(guest_write(f, tail.p, tail.n));
        assert(guest_wait_drained(f, 5000));
        assert(vkr_context_get_object(&f->c, ID_SET + 1));

        struct wire a = {0};
        w_pipe(&a, 2, 0);
        w_bind(&a, 2, 0, 2, ids);
        w_draw(&a, 2, 9);
        w_end(&a, 2, 0);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        /* Hold the stream at its first native call (the pipeline bind), reset
         * the pool on the ring, release: the stream then looks up sets that
         * the reset removed after the stream was queued. */
        M.hold_cb = 2;
        tail.n = 0;
        w_exec(&tail, 1, &off, &size, false);
        w_reset_dpool(&tail, 0);
        assert(guest_write(f, tail.p, tail.n));
        wait_held();
        WAIT_UNTIL(atomic_load(&M.dpool_resets) == 1, 5000);
        assert(!vkr_context_get_object(&f->c, ID_SET + 1));
        release_hold();
        assert(guest_wait_drained(f, 5000));
        assert(!vkr_context_get_fatal(&f->c));
        /* pipe, draw, end ran; the bind was dropped, nothing bound a dead set */
        assert(atomic_load(&M.cb_n[2]) == 3 && !atomic_load(&M.bind_calls));
        assert(M.cb_ev[2][0] == ev(EV_PIPE, 3000) && M.cb_ev[2][1] == ev(EV_DRAW, 9) &&
               M.cb_ev[2][2] == ev(EV_END, 0));
        free(a.p); free(tail.p); free(probe.p);
        fx_destroy(f);
    }
    /* A genuinely bogus id (no reset anywhere) is fatal. */
    {
        struct fixture *f = fx_create(3, 0);
        struct script s = {0};
        expect_install(&s);
        struct wire a = {0}, tail = {0};
        uint64_t ids[1] = { ID_SET + 77 };
        w_pipe(&a, 2, 0);
        w_bind(&a, 2, 0, 1, ids);
        w_end(&a, 2, 0);
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        fx_start(f);
        assert(guest_write(f, tail.p, tail.n));
        WAIT_UNTIL(vkr_context_get_fatal(&f->c) && fatal_status(f), 5000);
        assert(!atomic_load(&M.bind_calls));
        free(a.p); free(tail.p);
        fx_destroy(f);
    }
}

/* ------------------------------------------------------ stop and fatal */

static void *ring_stopper(void *p)
{
    struct fixture *f = p;
    assert(vkr_ring_stop(f->ring));
    return NULL;
}

static void test_stop_and_fatal(void)
{
    /* Stop while a stream runs and others are queued behind it, with a queue
     * submit of that buffer behind them: the ring thread waits for the running
     * stream, queued ones never run, the submit must not run on the half-recorded
     * buffer, and the head never claims them. */
    {
        struct fixture *f = fx_create(2, 0);
        struct script s = {0};
        s.expect_n[0] = 4;
        snap(&s.submit, &s.nsubmit, &s);
        expect_install(&s);
        struct wire tail = {0}, probe = {0};
        w_update(&probe);
        struct wire a = {0}, b = {0};
        w_draw(&a, 0, 1); w_end(&a, 0, 0);
        w_draw(&b, 0, 2); w_end(&b, 0, 0);
        size_t offa = arena_put(&f->arena, &a), sizea = a.n;
        size_t offb = arena_put(&f->arena, &b), sizeb = b.n;
        w_exec(&tail, 1, &offa, &sizea, false);
        w_exec(&tail, 1, &offb, &sizeb, false); /* same owner: queued behind */
        unsigned submitted = 0;
        w_submit(&tail, 1, &submitted);
        M.hold_cb = 0;
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        assert(guest_write(f, tail.p, tail.n));
        wait_held();
        pthread_t th;
        assert(!pthread_create(&th, NULL, ring_stopper, f));
        WAIT_UNTIL(!f->ring->started, 5000);
        sleep_ms(30);
        /* the ring thread cannot exit yet: its running stream is blocked */
        assert(vkr_ring_load_head(f->ring) < f->tail);
        release_hold();
        assert(!pthread_join(th, NULL));
        /* The running stream ended at its next command (its draw ran, its end did
         * not), the queued one never started. */
        assert(atomic_load(&M.cb_n[0]) == 1 && M.cb_ev[0][0] == ev(EV_DRAW, 1));
        assert(vkr_ring_load_head(f->ring) <= f->tail);
        assert(!atomic_load(&M.submits));
        assert(!atomic_load(&f->c.stream_claimed));
        free(a.p); free(b.p); free(tail.p); free(probe.p); free(s.submit);
        fx_destroy(f);
    }
    /* Fatal in a worker while the ring thread sits in a join. */
    {
        struct fixture *f = fx_create(2, 0);
        struct script s = {0};
        snap(&s.cpool_reset, &s.ncpool_reset, &s);
        expect_install(&s);
        struct wire a = {0}, tail = {0}, probe = {0};
        w_update(&probe);
        w_draw(&a, 0, 1);
        w_destroy_cpool(&a, 1); /* not recording: the worker refuses */
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        w_reset_cpool(&tail, 0); /* the ring thread joins here */
        M.hold_cb = 0;
        fx_start(f);
        assert(guest_write(f, probe.p, probe.n));
        assert(guest_write(f, tail.p, tail.n));
        wait_held();
        sleep_ms(30);
        assert(!atomic_load(&M.cpool_resets));
        release_hold();
        WAIT_UNTIL(fatal_status(f), 5000);
        assert(vkr_context_get_fatal(&f->c) && !atomic_load(&M.cpool_resets) && !atomic_load(&M.destroys));
        free(a.p); free(tail.p); free(probe.p); free(s.cpool_reset);
        fx_destroy(f);
    }
    /* Fatal while the ring is idle: the ring thread still notices. */
    {
        struct fixture *f = fx_create(2, 0);
        struct script s = {0};
        expect_install(&s);
        struct wire a = {0}, tail = {0};
        w_draw(&a, 0, 1);
        head(&a, VK_COMMAND_TYPE_vkCmdDraw_EXT, 0); /* truncated command */
        size_t off = arena_put(&f->arena, &a), size = a.n;
        w_exec(&tail, 1, &off, &size, false);
        fx_start(f);
        assert(guest_write(f, tail.p, tail.n));
        WAIT_UNTIL(fatal_status(f), 5000);
        free(a.p); free(tail.p);
        fx_destroy(f);
    }
    /* Destroying a context's ring with streams in flight, many times. */
    for (unsigned round = 0; round < 8; round++) {
        struct fixture *f = fx_create(3, 0);
        struct script s = {0};
        gen_mix(&s, &f->arena, 100 + round, 20);
        expect_install(&s);
        fx_start(f);
        for (unsigned i = 0; i < s.nchunk && i < 40 + round * 13; i++)
            if (!guest_write(f, s.chunk[i].p, s.chunk[i].n)) break;
        fx_stop_ring(f);
        script_free(&s);
        fx_destroy(f);
    }
}

/* ---------------------------------------------------------------- bench */

static const double target_update_ns = 945, target_alloc_ns = 1433, target_reset_ns = 4400,
                    target_submit_ns = 88000, target_stream_ns = 255000;

struct bench_counts { unsigned streams, updates, allocs, resets, submits, per_stream, pool_run, submit_at; };

/* One ring command class on a ring that replays serially, to learn the cost the
 * decoder and handlers add before native work is padded to the target.
 * kind 0 updates, 1 allocations, 2 groups of eight allocations and a reset
 * (the result is per group). */
static double measure_class(unsigned kind)
{
    struct fixture *f = fx_create(0, 0);
    struct script s = {0};
    const unsigned n = 20000;
    uint64_t id = ID_SET;
    for (unsigned i = 0; i < n; i++) {
        struct wire *w = chunk_new(&s, 0);
        uint64_t ids[1];
        switch (kind) {
        case 0:
            w_update(w);
            break;
        case 1:
            ids[0] = ++id;
            w_alloc(w, 0, 1, ids);
            break;
        default:
            for (unsigned j = 0; j < 8; j++) {
                ids[0] = ++id;
                w_alloc(w, 0, 1, ids);
            }
            w_reset_dpool(w, 0);
            break;
        }
    }
    expect_install(&s);
    fx_start(f);
    const uint64_t begin = now_ns();
    for (unsigned i = 0; i < s.nchunk; i++) assert(guest_write(f, s.chunk[i].p, s.chunk[i].n));
    assert(guest_wait_drained(f, 30000));
    const double per = (double)(now_ns() - begin) / s.nchunk;
    script_free(&s);
    fx_destroy(f);
    return per;
}

static double measure_cmd(void)
{
    struct fixture *f = fx_create(0, 0);
    struct script s = {0};
    struct wire body = {0};
    enum { N = 340 };
    w_pipe(&body, 0, 0);
    for (unsigned i = 0; i < N; i++) w_draw(&body, 0, i);
    w_end(&body, 0, 0);
    size_t off = arena_put(&f->arena, &body), size = body.n;
    struct wire exec = {0};
    w_exec(&exec, 1, &off, &size, false);
    expect_install(&s);
    fx_start(f);
    enum { REPEAT = 200 };
    const uint64_t begin = now_ns();
    for (unsigned i = 0; i < REPEAT; i++) assert(guest_write(f, exec.p, exec.n));
    assert(guest_wait_drained(f, 30000));
    const double per = (double)(now_ns() - begin) / REPEAT / (N + 2);
    free(body.p); free(exec.p);
    fx_destroy(f);
    return per;
}

/* The measured window: 694 streams of ~350 commands, 101.9k updates, 54k
 * allocations, 5.6k pool resets, 243 submits, spread over the streams. */
static uint64_t run_bench(unsigned workers, double over[4], const struct bench_counts *c, uint64_t seed)
{
    struct fixture *f = fx_create(workers, 0);
    struct script s = {0};
    rng_state = seed;
    M.draw_ns = M.update_ns = M.alloc_ns = M.reset_ns = M.submit_ns = 0;
    M.update_ns = target_update_ns > over[0] ? (uint64_t)(target_update_ns - over[0]) : 0;
    M.alloc_ns = target_alloc_ns > over[1] ? (uint64_t)(target_alloc_ns - over[1]) : 0;
    M.reset_ns = target_reset_ns > over[2] ? (uint64_t)(target_reset_ns - over[2]) : 0;
    M.draw_ns = target_stream_ns / (c->per_stream + 2) > over[3]
                    ? (uint64_t)(target_stream_ns / (c->per_stream + 2) - over[3]) : 0;
    M.submit_ns = (uint64_t)target_submit_ns;
    const unsigned units = c->streams;
    unsigned used_updates = 0, used_allocs = 0, used_resets = 0, used_submits = 0, set_id = 1;
    for (unsigned i = 0; i < units; i++) {
        /* every stream: a recording into one of the pools, then the ring work
         * that follows it in the guest's order */
        const unsigned run = c->pool_run ? c->pool_run : 1;
        const unsigned pool = (i / run) % NPOOL;
        const unsigned cb = pool * CBPP + (i % run) % CBPP;
        struct wire body = {0};
        w_pipe(&body, cb, 0);
        for (unsigned d = 0; d < c->per_stream; d++) w_draw(&body, cb, d);
        w_end(&body, cb, 0);
        size_t off = arena_put(&f->arena, &body), size = body.n;
        w_exec(chunk_new(&s, 0), 1, &off, &size, false);
        free(body.p);
        const unsigned want_updates = (unsigned)((uint64_t)c->updates * (i + 1) / units);
        const unsigned want_allocs = (unsigned)((uint64_t)c->allocs * (i + 1) / units);
        const unsigned want_resets = (unsigned)((uint64_t)c->resets * (i + 1) / units);
        const unsigned want_submits = (unsigned)((uint64_t)c->submits * (i + 1) / units);
        const bool random_submit = c->submit_at == 0;
        /* submit_at 1: directly behind the stream it submits, the order a guest
         * produces (descriptor traffic is emitted while recording, the stream
         * enters the ring at vkEndCommandBuffer, the submit follows) */
        while (c->submit_at == 1 && used_submits < want_submits) {
            w_submit(chunk_new(&s, 0), 0, NULL);
            used_submits++;
        }
        while (used_updates < want_updates || used_allocs < want_allocs ||
               used_resets < want_resets || (random_submit && used_submits < want_submits)) {
            /* shuffled, like a frame's descriptor traffic */
            const unsigned r = rnd() % 4;
            if (r == 0 && used_updates < want_updates) { w_update(chunk_new(&s, 0)); used_updates++; }
            else if (r == 1 && used_allocs < want_allocs) {
                uint64_t id = ID_SET + set_id++;
                w_alloc(chunk_new(&s, 0), set_id & 1, 1, &id);
                used_allocs++;
            } else if (r == 2 && used_resets < want_resets) { w_reset_dpool(chunk_new(&s, 0), rnd() & 1); used_resets++; }
            else if (r == 3 && random_submit && used_submits < want_submits) { w_submit(chunk_new(&s, 0), 0, NULL); used_submits++; }
        }
        /* submit_at 2: after the descriptor work that followed its stream */
        while (c->submit_at == 2 && used_submits < want_submits) {
            w_submit(chunk_new(&s, 0), 0, NULL);
            used_submits++;
        }
    }
    s.submit = NULL;
    M.expect_submit = NULL;
    fx_start(f);
    const uint64_t begin = now_ns();
    for (unsigned i = 0; i < s.nchunk; i++) assert(guest_write(f, s.chunk[i].p, s.chunk[i].n));
    assert(guest_wait_drained(f, 120000));
    const uint64_t elapsed = now_ns() - begin;
    assert(!vkr_context_get_fatal(&f->c));
    assert(atomic_load(&M.updates) == c->updates && atomic_load(&M.allocs) == c->allocs);
    if (workers) assert(atomic_load(&M.offthread_calls) > 0);
    fx_stop_ring(f);
    if (workers) {
        const struct venus_stream_stats *st = &f->c.stream_stats;
        printf("  workers=%u elapsed=%.1f ms jobs=%" PRIu64 " max_inflight=%u join_waits=%" PRIu64
               " ordered_waits=%" PRIu64 " wait_ms=%.2f busy_ms=%.1f\n",
               workers, elapsed / 1e6, st->jobs, st->max_inflight, st->join_waits,
               st->ordered_waits, st->wait_ns / 1e6, st->busy_ns / 1e6);
    }
    script_free(&s);
    fx_destroy(f);
    return elapsed;
}

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void bench(void)
{
    double over[4] = { measure_class(0), measure_class(1), 0, measure_cmd() };
    over[2] = measure_class(2) - 8 * over[1];
    if (over[2] < 0) over[2] = 0;
    printf("decoder+handler cost before native work: update %.0f ns, alloc %.0f ns, reset %.0f ns, "
           "stream command %.0f ns\n", over[0], over[1], over[2], over[3]);
    /* The audited window scaled to the number of streams in it. Streams of one
     * pool run in order, so the share of pools matters: `pool_run` consecutive
     * streams record into the same pool (a frame's buffers from one pool: 3),
     * or each stream has its own pool (1). The ring joins every stream before a
     * submit, so where the submit sits behind its stream matters too. */
    struct bench_counts c = { .streams = 694, .updates = 101900, .allocs = 54000,
                              .resets = 5600, .submits = 243, .per_stream = 350 };
    uint64_t serial[3], best[3];
    for (unsigned i = 0; i < 3; i++) serial[i] = run_bench(0, over, &c, 1 + i);
    qsort(serial, 3, sizeof(*serial), cmp_u64);
    printf("serial: %.1f ms (median of 3; measured window 438.6 ms = 177.4 streams + 261.2 ring)\n",
           serial[1] / 1e6);
    static const struct { unsigned submit_at, pool_run; const char *what; } shapes[] = {
        { 1, 3, "submit directly behind its stream, 3 streams per pool" },
        { 1, 1, "submit directly behind its stream, 1 stream per pool" },
        { 0, 3, "submit at a random point of the following ring work" },
        { 2, 3, "submit after the ring work that follows its stream" },
    };
    for (unsigned k = 0; k < sizeof(shapes) / sizeof(shapes[0]); k++) {
        c.submit_at = shapes[k].submit_at;
        c.pool_run = shapes[k].pool_run;
        printf("%s:\n", shapes[k].what);
        for (unsigned w = 2; w <= 4; w++) {
            for (unsigned i = 0; i < 3; i++) best[i] = run_bench(w, over, &c, 1 + i);
            qsort(best, 3, sizeof(*best), cmp_u64);
            printf("  workers=%u: %.1f ms median, speedup %.2fx (bound 1.68x)\n", w, best[1] / 1e6,
                   (double)serial[1] / best[1]);
        }
    }
}


/* One pa-stage frame of SotTR as the pf134 session measured it (ring batch 37 ms): 70 command buffers of 280 recorded
 * commands (19.6k nested commands), 6.8k descriptor updates, 4.3k allocations, 306 descriptor pool resets and 7 queue
 * submits, none naming a buffer (the bench's submits do not; the real frame's big one names its buffers and waits for their
 * streams), with the per-call costs of the console that run_bench pads the fake natives to. A submit sits directly behind the
 * stream that reaches its share (submit_at 1) or after the descriptor work that follows it (2); streams of 1 or 3 per pool. */
static void bench_frame(void)
{
    double over[4] = { measure_class(0), measure_class(1), 0, measure_cmd() };
    over[2] = measure_class(2) - 8 * over[1];
    if (over[2] < 0) over[2] = 0;
    struct bench_counts c = { .streams = 70, .updates = 6800, .allocs = 4300, .resets = 306, .submits = 7,
                              .per_stream = 280 };
    uint64_t serial[5];
    for (unsigned i = 0; i < 5; i++) serial[i] = run_bench(0, over, &c, 1 + i);
    qsort(serial, 5, sizeof(*serial), cmp_u64);
    printf("frame serial: %.1f ms (median of 5)\n", serial[2] / 1e6);
    for (unsigned shape = 0; shape < 4; shape++) {
        c.submit_at = 1 + (shape & 1);
        c.pool_run = shape < 2 ? 3 : 1;
        printf("frame, submit_at %u, %u streams per pool:\n", c.submit_at, c.pool_run);
        for (unsigned w = 2; w <= 6; w++) {
            uint64_t t[5];
            for (unsigned i = 0; i < 5; i++) t[i] = run_bench(w, over, &c, 1 + i);
            qsort(t, 5, sizeof(*t), cmp_u64);
            printf("FRAME workers=%u: %.1f ms median, speedup %.2fx\n", w, t[2] / 1e6, (double)serial[2] / t[2]);
        }
    }
}

/* ------------------------------------------------------------ command cost */

/* What the ring thread spends per nested command before and after the native call, with native calls that do
 * nothing: the cost Venus adds to a recorded command. `venus-streams --cmdcost` replays one kind of command (340 of them in
 * a stream, repeated) for each kind and prints ns per command; the native call is a non-inlined function that bumps a
 * counter, the cost of any call through the device table. */
static unsigned nop_calls;
static VKAPI_ATTR void VKAPI_CALL nop_draw(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e)
{ (void)c; (void)a; (void)b; (void)d; (void)e; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_draw_indexed(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t g)
{ (void)c; (void)a; (void)b; (void)d; (void)e; (void)g; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_pipe(VkCommandBuffer c, VkPipelineBindPoint p, VkPipeline pl)
{ (void)c; (void)p; (void)pl; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_viewport(VkCommandBuffer c, uint32_t f, uint32_t n, const VkViewport *v)
{ (void)c; (void)f; (void)n; (void)v; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_scissor(VkCommandBuffer c, uint32_t f, uint32_t n, const VkRect2D *v)
{ (void)c; (void)f; (void)n; (void)v; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_vertex(VkCommandBuffer c, uint32_t f, uint32_t n, const VkBuffer *b, const VkDeviceSize *o)
{ (void)c; (void)f; (void)n; (void)b; (void)o; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_index(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkIndexType t)
{ (void)c; (void)b; (void)o; (void)t; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_push(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags f, uint32_t o, uint32_t n, const void *v)
{ (void)c; (void)l; (void)f; (void)o; (void)n; (void)v; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR void VKAPI_CALL nop_bind(VkCommandBuffer c, VkPipelineBindPoint p, VkPipelineLayout l, uint32_t f, uint32_t n,
                                          const VkDescriptorSet *s, uint32_t d, const uint32_t *o)
{ (void)c; (void)p; (void)l; (void)f; (void)n; (void)s; (void)d; (void)o; nop_calls++; __asm__ volatile("" ::: "memory"); }
static VKAPI_ATTR VkResult VKAPI_CALL nop_end(VkCommandBuffer c) { (void)c; nop_calls++; return VK_SUCCESS; }

enum { ID_BUF = 800 };
static const char *const cmd_kinds[] = { "draw", "draw-indexed", "bind-pipeline", "bind-sets x1", "bind-sets x4",
                                          "set-viewport", "set-scissor", "bind-vertex x1", "bind-index", "push-constants 16B" };

static void w_viewport(struct wire *w, unsigned cb)
{
    head(w, VK_COMMAND_TYPE_vkCmdSetViewport_EXT, 0);
    put64(w, ID_CB + cb); put32(w, 0); put32(w, 1); put64(w, 1);
    for (unsigned i = 0; i < 6; i++) put32(w, 0x3f800000);
}
static void w_vertex(struct wire *w, unsigned cb)
{
    head(w, VK_COMMAND_TYPE_vkCmdBindVertexBuffers_EXT, 0);
    put64(w, ID_CB + cb); put32(w, 0); put32(w, 1); put64(w, 1); put64(w, ID_BUF); put64(w, 1); put64(w, 0);
}
static void w_index(struct wire *w, unsigned cb)
{
    head(w, VK_COMMAND_TYPE_vkCmdBindIndexBuffer_EXT, 0);
    put64(w, ID_CB + cb); put64(w, ID_BUF); put64(w, 0); put32(w, VK_INDEX_TYPE_UINT16);
}
static void w_draw_indexed(struct wire *w, unsigned cb, uint32_t n)
{
    head(w, VK_COMMAND_TYPE_vkCmdDrawIndexed_EXT, 0);
    put64(w, ID_CB + cb); put32(w, n); put32(w, 1); put32(w, 0); put32(w, 0); put32(w, 0);
}
static void w_push(struct wire *w, unsigned cb)
{
    head(w, VK_COMMAND_TYPE_vkCmdPushConstants_EXT, 0);
    put64(w, ID_CB + cb); put64(w, ID_LAYOUT); put32(w, 1); put32(w, 0); put32(w, 16); put64(w, 16);
    for (unsigned i = 0; i < 4; i++) put32(w, i);
}

static double cmdcost_run(unsigned kind, unsigned nested_fast)
{
    struct fixture *f = fx_create(0, 0);
    f->dev->proc_table.CmdDraw = nop_draw;
    f->dev->proc_table.CmdDrawIndexed = nop_draw_indexed;
    f->dev->proc_table.CmdBindPipeline = nop_pipe;
    f->dev->proc_table.CmdSetViewport = nop_viewport;
    f->dev->proc_table.CmdSetScissor = nop_scissor;
    f->dev->proc_table.CmdBindVertexBuffers = nop_vertex;
    f->dev->proc_table.CmdBindIndexBuffer = nop_index;
    f->dev->proc_table.CmdPushConstants = nop_push;
    f->dev->proc_table.CmdBindDescriptorSets = nop_bind;
    f->dev->proc_table.EndCommandBuffer = nop_end;
    struct vkr_object *buf = calloc(1, sizeof(*buf));
    assert(buf);
    obj(buf, VK_OBJECT_TYPE_BUFFER, ID_BUF, ID_BUF + 1);
    vkr_context_add_object(&f->c, buf);
    f->c.nested_fast = nested_fast;
    fx_start(f);
    /* four sets for the bind commands */
    struct wire a = {0};
    const uint64_t ids[4] = { ID_SET + 1, ID_SET + 2, ID_SET + 3, ID_SET + 4 };
    w_alloc(&a, 0, 4, ids);
    assert(guest_write(f, a.p, a.n));
    assert(guest_wait_drained(f, 10000));
    free(a.p);

    struct script s = {0};
    struct wire body = {0};
    enum { N = 340, REPEAT = 400 };
    w_pipe(&body, 0, 0);
    for (unsigned i = 0; i < N; i++) {
        switch (kind) {
        case 0: w_draw(&body, 0, i); break;
        case 1: w_draw_indexed(&body, 0, i); break;
        case 2: w_pipe(&body, 0, i & 3); break;
        case 3: w_bind(&body, 0, 0, 1, ids); break;
        case 4: w_bind(&body, 0, 0, 4, ids); break;
        case 5: w_viewport(&body, 0); break;
        case 6: w_scissor(&body, 0, 0, 100); break;
        case 7: w_vertex(&body, 0); break;
        case 8: w_index(&body, 0); break;
        default: w_push(&body, 0); break;
        }
    }
    w_end(&body, 0, 0);
    const size_t off = arena_put(&f->arena, &body), size = body.n;
    struct wire exec = {0};
    w_exec(&exec, 1, &off, &size, false);
    expect_install(&s);
    const uint64_t begin = now_ns();
    for (unsigned i = 0; i < REPEAT; i++) assert(guest_write(f, exec.p, exec.n));
    assert(guest_wait_drained(f, 60000));
    const double per = (double)(now_ns() - begin) / REPEAT / (N + 2);
    assert(!vkr_context_get_fatal(&f->c));
    free(body.p); free(exec.p);
    fx_destroy(f);
    return per;
}

static void cmdcost(void)
{
    printf("%-20s %12s %12s %12s\n", "nested command", "generic ns", "runs ns", "+prefetch ns");
    for (unsigned k = 0; k < sizeof(cmd_kinds) / sizeof(cmd_kinds[0]); k++) {
        double best[3] = { 1e9, 1e9, 1e9 };
        for (unsigned v = 0; v < 3; v++)
            for (unsigned i = 0; i < 5; i++) {
                const double x = cmdcost_run(k, v);
                if (x < best[v]) best[v] = x;
            }
        printf("%-20s %12.1f %12.1f %12.1f\n", cmd_kinds[k], best[0], best[1], best[2]);
    }
}

/* The second table: the same kind of commands with objects that are in no cache. A frame names thousands of pipelines, buffers and sets,
 * each written when the guest created it and untouched since, so the console's driver (and the lookup that finds it) reads cold memory
 * for every one. Here 300 thousand pipelines and 300 thousand buffers (a Venus object each, and a 256-byte stand-in for the driver's
 * own object at a random address) and streams of [bind pipeline, bind index buffer, draw indexed] naming a fresh random 170 of each; the
 * stand-in natives read the lines the driver would (4 of a pipeline, 2 of a buffer). ns per command, generic / runs / runs + prefetch. */
enum { COLD_N = 300000, COLD_TRIPLES = 170, COLD_STREAMS = 120, ID_COLD = 1000000 };
static volatile uint64_t cold_sink;
static VKAPI_ATTR void VKAPI_CALL cold_pipe(VkCommandBuffer c, VkPipelineBindPoint p, VkPipeline pl)
{
    (void)c; (void)p;
    const volatile uint64_t *o = (const volatile uint64_t *)(uintptr_t)pl;
    cold_sink += o[0] + o[8] + o[16] + o[24];
}
static VKAPI_ATTR void VKAPI_CALL cold_index(VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkIndexType t)
{
    (void)c; (void)off; (void)t;
    const volatile uint64_t *o = (const volatile uint64_t *)(uintptr_t)b;
    cold_sink += o[0] + o[8];
}

static double cmdcold_run(unsigned mode, uint64_t (*native)[32], const uint32_t *perm)
{
    struct fixture *f = fx_create(0, 0);
    f->dev->proc_table.CmdDrawIndexed = nop_draw_indexed;
    f->dev->proc_table.CmdBindPipeline = cold_pipe;
    f->dev->proc_table.CmdBindIndexBuffer = cold_index;
    f->dev->proc_table.EndCommandBuffer = nop_end;
    for (uint32_t i = 0; i < 2 * COLD_N; i++) {
        struct vkr_object *o = calloc(1, sizeof(*o));
        assert(o);
        obj(o, i < COLD_N ? VK_OBJECT_TYPE_PIPELINE : VK_OBJECT_TYPE_BUFFER, ID_COLD + i, (uintptr_t)&native[perm[i]]);
        vkr_context_add_object(&f->c, o);
    }
    f->c.nested_fast = mode;
    fx_start(f);
    struct script s = {0};
    rng_state = 12345;
    uint64_t total = 0;
    struct wire *execs = calloc(COLD_STREAMS, sizeof(*execs));
    assert(execs);
    for (unsigned r = 0; r < COLD_STREAMS; r++) {
        struct wire body = {0};
        for (unsigned i = 0; i < COLD_TRIPLES; i++) {
            head(&body, VK_COMMAND_TYPE_vkCmdBindPipeline_EXT, 0);
            put64(&body, ID_CB); put32(&body, VK_PIPELINE_BIND_POINT_GRAPHICS); put64(&body, ID_COLD + rnd() % COLD_N);
            head(&body, VK_COMMAND_TYPE_vkCmdBindIndexBuffer_EXT, 0);
            put64(&body, ID_CB); put64(&body, ID_COLD + COLD_N + rnd() % COLD_N); put64(&body, 0); put32(&body, VK_INDEX_TYPE_UINT16);
            w_draw_indexed(&body, 0, i);
        }
        w_end(&body, 0, 0);
        const size_t off = arena_put(&f->arena, &body), size = body.n;
        w_exec(&execs[r], 1, &off, &size, false);
        total += 3 * COLD_TRIPLES + 1;
        free(body.p);
    }
    expect_install(&s);
    const uint64_t begin = now_ns();
    for (unsigned r = 0; r < COLD_STREAMS; r++) assert(guest_write(f, execs[r].p, execs[r].n));
    assert(guest_wait_drained(f, 60000));
    const double per = (double)(now_ns() - begin) / (double)total;
    assert(!vkr_context_get_fatal(&f->c));
    for (unsigned r = 0; r < COLD_STREAMS; r++) free(execs[r].p);
    free(execs);
    fx_destroy(f);
    return per;
}

static void cmdcold(void)
{
    uint64_t (*native)[32] = aligned_alloc(64, (size_t)2 * COLD_N * sizeof(*native));
    uint32_t *perm = malloc((size_t)2 * COLD_N * sizeof(*perm));
    assert(native && perm);
    memset(native, 1, (size_t)2 * COLD_N * sizeof(*native));
    for (uint32_t i = 0; i < 2 * COLD_N; i++) perm[i] = i;
    rng_state = 99;
    for (uint32_t i = 2 * COLD_N - 1; i > 0; i--) {
        const uint32_t j = rnd() % (i + 1), t = perm[i];
        perm[i] = perm[j];
        perm[j] = t;
    }
    printf("%-34s %12s %12s %12s\n", "cold objects, per nested command", "generic ns", "runs ns", "+prefetch ns");
    double best[3] = { 1e9, 1e9, 1e9 };
    for (unsigned v = 0; v < 3; v++)
        for (unsigned i = 0; i < 4; i++) {
            const double x = cmdcold_run(v, native, perm);
            if (x < best[v]) best[v] = x;
        }
    printf("%-34s %12.1f %12.1f %12.1f\n", "pipeline + index buffer + draw", best[0], best[1], best[2]);
    free(native);
    free(perm);
}

/* ----------------------------------------------------- nested fast path parity */

/* The fast path (vkr_transport.c) must decode what the generated decoder decodes and make the same native calls in the same
 * order, whatever the stream holds: valid commands of every supported kind, unsupported commands between them, counts past what
 * it takes, and streams that have been corrupted or cut. Every native call logs a hash of its arguments; the same stream is
 * replayed with the fast path on and off and the logs, the fatal flag and the ring head must be equal. */
static uint64_t calllog[1 << 18];
static unsigned calln;
static uint64_t hmix(uint64_t h, uint64_t v) { return (h ^ v) * UINT64_C(0x100000001b3) + (h >> 29); }
static void log_call(uint64_t kind, VkCommandBuffer cb, uint64_t h)
{
    if (calln + 1 < sizeof(calllog) / sizeof(calllog[0])) {
        calllog[calln++] = (kind << 48) ^ (uint64_t)(uintptr_t)cb;
        calllog[calln++] = h;
    }
}
#define LOGH(k, cb, ...) do { \
        uint64_t h_ = 1469598103934665603ull; \
        const uint64_t v_[] = { __VA_ARGS__, 0 }; \
        for (unsigned i_ = 0; i_ < sizeof(v_) / sizeof(v_[0]); i_++) \
            h_ = hmix(h_, v_[i_]); \
        log_call(k, cb, h_); \
    } while (0)

static VKAPI_ATTR void VKAPI_CALL log_draw(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) { LOGH(1, c, a, b, d, e); }
static VKAPI_ATTR void VKAPI_CALL log_draw_indexed(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t g)
{ LOGH(2, c, a, b, d, (uint32_t)e, g); }
static VKAPI_ATTR void VKAPI_CALL log_pipe(VkCommandBuffer c, VkPipelineBindPoint p, VkPipeline pl) { LOGH(3, c, p, (uintptr_t)pl); }
static VKAPI_ATTR void VKAPI_CALL log_viewport(VkCommandBuffer c, uint32_t f, uint32_t n, const VkViewport *v)
{
    uint64_t h = hmix(f, n);
    if (!v) h = hmix(h, 0xdead);
    for (uint32_t i = 0; v && i < n; i++) {
        uint32_t w[6];
        memcpy(w, &v[i], sizeof(w));
        for (unsigned j = 0; j < 6; j++) h = hmix(h, w[j]);
    }
    LOGH(4, c, h);
}
static VKAPI_ATTR void VKAPI_CALL log_scissor(VkCommandBuffer c, uint32_t f, uint32_t n, const VkRect2D *v)
{
    uint64_t h = hmix(f, n);
    if (!v) h = hmix(h, 0xdead);
    for (uint32_t i = 0; v && i < n; i++) {
        uint32_t w[4];
        memcpy(w, &v[i], sizeof(w));
        for (unsigned j = 0; j < 4; j++) h = hmix(h, w[j]);
    }
    LOGH(5, c, h);
}
static VKAPI_ATTR void VKAPI_CALL log_vertex(VkCommandBuffer c, uint32_t f, uint32_t n, const VkBuffer *b, const VkDeviceSize *o)
{
    uint64_t h = hmix(f, n);
    if (!b || !o) h = hmix(h, 0xdead);
    for (uint32_t i = 0; b && o && i < n; i++) h = hmix(hmix(h, (uintptr_t)b[i]), o[i]);
    LOGH(6, c, h);
}
static VKAPI_ATTR void VKAPI_CALL log_index(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkIndexType t) { LOGH(7, c, (uintptr_t)b, o, t); }
static VKAPI_ATTR void VKAPI_CALL log_push(VkCommandBuffer c, VkPipelineLayout l, VkShaderStageFlags f, uint32_t o, uint32_t n, const void *v)
{
    uint64_t h = hmix(hmix(hmix((uintptr_t)l, f), o), n);
    if (!v) h = hmix(h, 0xdead);
    for (uint32_t i = 0; v && i < n; i++) h = hmix(h, ((const uint8_t *)v)[i]);
    LOGH(8, c, h);
}
static VKAPI_ATTR void VKAPI_CALL log_bind(VkCommandBuffer c, VkPipelineBindPoint p, VkPipelineLayout l, uint32_t f, uint32_t n,
                                          const VkDescriptorSet *s, uint32_t d, const uint32_t *o)
{
    uint64_t h = hmix(hmix(hmix(p, (uintptr_t)l), f), n);
    if (!s) h = hmix(h, 0xdead);
    for (uint32_t i = 0; s && i < n; i++) h = hmix(h, (uintptr_t)s[i]);
    h = hmix(h, d);
    if (!o) h = hmix(h, 0xbeef);
    for (uint32_t i = 0; o && i < d; i++) h = hmix(h, o[i]);
    LOGH(9, c, h);
}
static VKAPI_ATTR void VKAPI_CALL log_line(VkCommandBuffer c, float w) { uint32_t b; memcpy(&b, &w, 4); LOGH(10, c, b); }
static VKAPI_ATTR VkResult VKAPI_CALL log_end(VkCommandBuffer c) { LOGH(11, c, 0); return VK_SUCCESS; }

static void nop_native(void) {}

static void w_line(struct wire *w, unsigned cb, float width)
{
    uint32_t b;
    memcpy(&b, &width, 4);
    head(w, VK_COMMAND_TYPE_vkCmdSetLineWidth_EXT, 0);
    put64(w, ID_CB + cb); put32(w, b);
}
static void w_viewport_n(struct wire *w, unsigned cb, unsigned n, uint32_t seed)
{
    head(w, VK_COMMAND_TYPE_vkCmdSetViewport_EXT, 0);
    put64(w, ID_CB + cb); put32(w, seed & 3); put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n * 6; i++) put32(w, seed * 2654435761u + i);
}
static void w_scissor_n(struct wire *w, unsigned cb, unsigned n, uint32_t seed)
{
    head(w, VK_COMMAND_TYPE_vkCmdSetScissor_EXT, 0);
    put64(w, ID_CB + cb); put32(w, seed & 3); put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n * 4; i++) put32(w, seed * 40503u + i);
}
static void w_vertex_n(struct wire *w, unsigned cb, unsigned n, uint32_t seed)
{
    head(w, VK_COMMAND_TYPE_vkCmdBindVertexBuffers_EXT, 0);
    put64(w, ID_CB + cb); put32(w, seed & 3); put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n; i++) put64(w, ID_BUF + (seed + i) % 3);
    put64(w, n);
    for (unsigned i = 0; i < n; i++) put64(w, (uint64_t)seed << 8 | i);
}
static void w_index2(struct wire *w, unsigned cb, uint32_t seed)
{
    head(w, VK_COMMAND_TYPE_vkCmdBindIndexBuffer_EXT, 0);
    put64(w, ID_CB + cb); put64(w, ID_BUF + seed % 3); put64(w, (uint64_t)seed * 2); put32(w, seed & 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
}
static void w_push_n(struct wire *w, unsigned cb, unsigned size, uint32_t seed)
{
    head(w, VK_COMMAND_TYPE_vkCmdPushConstants_EXT, 0);
    put64(w, ID_CB + cb); put64(w, ID_LAYOUT); put32(w, 1 + (seed & 0x7f)); put32(w, seed & 0xfc); put32(w, size); put64(w, size);
    for (unsigned i = 0; i < ((size + 3) & ~3u) / 4; i++) put32(w, seed + i * 0x01010101u);
}
static void w_bind_n(struct wire *w, unsigned cb, unsigned n, unsigned dyn, uint32_t seed)
{
    head(w, VK_COMMAND_TYPE_vkCmdBindDescriptorSets_EXT, 0);
    put64(w, ID_CB + cb); put32(w, seed & 1); put64(w, ID_LAYOUT); put32(w, seed & 3); put32(w, n); put64(w, n);
    for (unsigned i = 0; i < n; i++) put64(w, ID_SET + 1 + (seed + i) % 8);
    put32(w, dyn); put64(w, dyn);
    for (unsigned i = 0; i < dyn; i++) put32(w, seed * 7 + i);
}

static void nested_script(struct wire *body, uint64_t seed, unsigned commands, int forced)
{
    rng_state = seed * 0x9e3779b97f4a7c15ull + 1;
    for (unsigned i = 0; i < commands; i++) {
        const unsigned cb = rnd() % 3, k = forced >= 0 ? (unsigned)forced : rnd() % 14;
        const uint32_t s = rnd();
        /* counts reach one past what the fast path takes */
        switch (k) {
        case 0: w_draw(body, cb, s); break;
        case 1: w_draw_indexed(body, cb, s); break;
        case 2: w_pipe(body, cb, s & 3); break;
        case 3: w_viewport_n(body, cb, 1 + rnd() % 9, s); break;
        case 4: w_scissor_n(body, cb, 1 + rnd() % 9, s); break;
        case 5: w_vertex_n(body, cb, 1 + rnd() % 9, s); break;
        case 6: w_index2(body, cb, s); break;
        case 7: w_push_n(body, cb, 1 + rnd() % 140, s); break;
        case 8: case 9: { const unsigned dyn = rnd() % 10 == 0 ? 9 : rnd() % 3 == 0 ? rnd() % 9 : 0;
                          w_bind_n(body, cb, 1 + rnd() % 9, dyn, s); break; }
        case 10: w_line(body, cb, (float)(s & 15)); break;
        case 11: w_end(body, cb, 0); break;
        default: w_draw(body, cb, s); break;
        }
    }
}

struct nested_result {
    unsigned calln;
    uint64_t *log;
    bool fatal;
    uint32_t head;
};

static struct nested_result nested_run_w(unsigned workers, unsigned fast, const uint8_t *bytes, size_t size)
{
    struct fixture *f = fx_create(workers, 0);
    /* a corrupted command can name any type: every native the fixture and the log below leave out does nothing */
    void (**natives)(void) = (void (**)(void))&f->dev->proc_table;
    for (size_t i = 0; i < sizeof(f->dev->proc_table) / sizeof(*natives); i++)
        if (!natives[i])
            natives[i] = nop_native;
    f->dev->proc_table.CmdDraw = log_draw;
    f->dev->proc_table.CmdDrawIndexed = log_draw_indexed;
    f->dev->proc_table.CmdBindPipeline = log_pipe;
    f->dev->proc_table.CmdSetViewport = log_viewport;
    f->dev->proc_table.CmdSetScissor = log_scissor;
    f->dev->proc_table.CmdBindVertexBuffers = log_vertex;
    f->dev->proc_table.CmdBindIndexBuffer = log_index;
    f->dev->proc_table.CmdPushConstants = log_push;
    f->dev->proc_table.CmdBindDescriptorSets = log_bind;
    f->dev->proc_table.CmdSetLineWidth = log_line;
    f->dev->proc_table.EndCommandBuffer = log_end;
    for (unsigned i = 0; i < 3; i++) {
        struct vkr_object *buf = calloc(1, sizeof(*buf));
        assert(buf);
        obj(buf, VK_OBJECT_TYPE_BUFFER, ID_BUF + i, ID_BUF + 100 + i);
        vkr_context_add_object(&f->c, buf);
    }
    f->c.nested_fast = fast;
    fx_start(f);
    /* sets 1..8 */
    struct wire a = {0};
    for (unsigned i = 0; i < 8; i++) {
        const uint64_t id = ID_SET + 1 + i;
        w_alloc(&a, 0, 1, &id);
    }
    assert(guest_write(f, a.p, a.n));
    assert(guest_wait_drained(f, 10000));
    free(a.p);
    calln = 0;
    assert(size <= ARENA_BYTES);
    memcpy(f->arena.mem, bytes, size);
    f->arena.used = size;
    const size_t off = 0, sz = size;
    struct wire exec = {0};
    w_exec(&exec, 1, &off, &sz, false);
    assert(guest_write(f, exec.p, exec.n));
    if (workers) {
        /* an empty vkQueueBindSparse joins every stream: the ring reaches the end of its own only once the workers are done with theirs */
        struct wire idle = {0};
        w_join_barrier(&idle);
        assert(guest_write(f, idle.p, idle.n));
        free(idle.p);
    }
    const uint64_t until = now_ns() + UINT64_C(10) * 1000000000;
    while (vkr_ring_load_head(f->ring) != f->tail && !vkr_context_get_fatal(&f->c) && now_ns() < until) sched_yield();
    assert(now_ns() < until);
    const bool fatal = vkr_context_get_fatal(&f->c);
    const uint32_t ring_head = vkr_ring_load_head(f->ring);
    if (workers)
        fx_stop_ring(f); /* joins the workers: the log is complete after it */
    struct nested_result r = { .calln = calln, .fatal = fatal, .head = ring_head };
    r.log = malloc((calln ? calln : 1) * sizeof(uint64_t));
    assert(r.log);
    memcpy(r.log, calllog, calln * sizeof(uint64_t));
    free(exec.p);
    fx_destroy(f);
    return r;
}

static struct nested_result nested_run(unsigned fast, const uint8_t *bytes, size_t size)
{
    return nested_run_w(0, fast, bytes, size);
}

/* The same on stream workers (vkr_streams.c). A worker replays a stream through its own decoder, so what the run path decodes there must give the
 * native calls, in order, and the fatal flag of the generic worker, whatever the bytes (a stream is one pool's: one in flight, one order). A clean
 * stream must also give those of the serial ring replay. A buffer of another pool is the worker's to refuse: the run path must leave it to the
 * generic path, which reports it. */
static void test_nested_fast_workers(void)
{
    unsigned compared = 0, calls = 0, fatal_cases = 0;
    for (unsigned seed = 1; seed <= 120; seed++) {
        struct wire body = {0};
        if (seed % 6 == 0) {
            w_draw(&body, 0, seed); w_draw(&body, 1, seed + 1); w_draw(&body, 3, seed + 2); w_draw(&body, 0, seed + 3);
        } else {
            nested_script(&body, 5000 + seed, 20 + seed % 60, -1);
        }
        for (unsigned variant = 0; variant < 4; variant++) {
            uint8_t *bytes = malloc(body.n);
            assert(bytes);
            memcpy(bytes, body.p, body.n);
            size_t size = body.n;
            rng_state = (uint64_t)seed * 1000 + variant + 3;
            if (variant == 1) size = rnd() % body.n + 1;
            for (unsigned i = 1; variant >= 2 && i <= variant; i++) bytes[rnd() % body.n] ^= (uint8_t)(1u << (rnd() % 8));
            struct nested_result on = nested_run_w(2, 2, bytes, size);
            struct nested_result off = nested_run_w(2, 0, bytes, size);
            if (on.calln != off.calln || memcmp(on.log, off.log, on.calln * sizeof(uint64_t)) || on.fatal != off.fatal) {
                fprintf(stderr, "nested run path on a worker differs: seed %u variant %u: calls %u/%u fatal %d/%d\n", seed, variant,
                        on.calln / 2, off.calln / 2, on.fatal, off.fatal);
                abort();
            }
            if (!variant && seed % 6) {
                struct nested_result ring = nested_run(0, bytes, size);
                if (ring.fatal || on.fatal || ring.calln != on.calln || memcmp(ring.log, on.log, ring.calln * sizeof(uint64_t))) {
                    fprintf(stderr, "worker replay differs from the ring's: seed %u: calls %u/%u fatal %d/%d\n", seed, on.calln / 2,
                            ring.calln / 2, on.fatal, ring.fatal);
                    abort();
                }
                free(ring.log);
            }
            compared++;
            calls += on.calln / 2;
            fatal_cases += on.fatal;
            free(on.log);
            free(off.log);
            free(bytes);
        }
        free(body.p);
    }
    printf("venus-streams: nested run path on workers equals the generic worker on %u streams (%u native calls, %u refused)\n", compared,
           calls, fatal_cases);
    fflush(stdout);
    assert(calls > 3000 && fatal_cases > 20 && fatal_cases < compared);
}

static void test_nested_fast_parity(void)
{
    unsigned compared = 0, fatal_cases = 0, calls = 0;
    /* each kind of command alone replays whole: one native call each, no fatal, on both paths */
    for (int kind = 0; kind < 12; kind++) {
        struct wire body = {0};
        nested_script(&body, 99 + kind, 6, kind);
        struct nested_result on = nested_run(2, body.p, body.n);
        struct nested_result off = nested_run(0, body.p, body.n);
        if (on.fatal || off.fatal || on.calln != 12 || off.calln != 12 || memcmp(on.log, off.log, 12 * sizeof(uint64_t))) {
            fprintf(stderr, "nested kind %d: fatal %d/%d calls %u/%u\n", kind, on.fatal, off.fatal, on.calln / 2, off.calln / 2);
            abort();
        }
        free(on.log);
        free(off.log);
        free(body.p);
    }
    for (unsigned seed = 1; seed <= 300; seed++) {
        struct wire body = {0};
        nested_script(&body, seed, 20 + seed % 80, -1);
        /* 0: as recorded; 1: cut short at a random byte; 2..4: that many random bytes changed (a stream that lies) */
        for (unsigned variant = 0; variant < 5; variant++) {
            uint8_t *bytes = malloc(body.n);
            assert(bytes);
            memcpy(bytes, body.p, body.n);
            size_t size = body.n;
            rng_state = (uint64_t)seed * 1000 + variant + 7;
            if (variant == 1) size = rnd() % body.n + 1;
            for (unsigned i = 1; variant >= 2 && i <= variant; i++) bytes[rnd() % body.n] ^= (uint8_t)(1u << (rnd() % 8));
            struct nested_result on = nested_run(2, bytes, size);
            struct nested_result off = nested_run(0, bytes, size);
            /* the run without the prefetch is the same decoder: it must agree too */
            struct nested_result mid = nested_run(1, bytes, size);
            if (mid.calln != off.calln || memcmp(mid.log, off.log, mid.calln * sizeof(uint64_t)) || mid.fatal != off.fatal ||
                mid.head != off.head) {
                fprintf(stderr, "nested fast path (no prefetch) differs: seed %u variant %u\n", seed, variant);
                abort();
            }
            free(mid.log);
            if (on.calln != off.calln || memcmp(on.log, off.log, on.calln * sizeof(uint64_t)) || on.fatal != off.fatal ||
                on.head != off.head) {
                fprintf(stderr, "nested fast path differs: seed %u variant %u: calls %u/%u fatal %d/%d head %u/%u\n", seed,
                        variant, on.calln / 2, off.calln / 2, on.fatal, off.fatal, on.head, off.head);
                abort();
            }
            compared++;
            fatal_cases += on.fatal;
            calls += on.calln / 2;
            free(on.log);
            free(off.log);
            free(bytes);
        }
        free(body.p);
    }
    /* the corpus must hold what it is meant to: many native calls, and streams the decoders refuse */
    printf("venus-streams: nested fast path equals the generic dispatcher on %u streams (%u native calls, %u refused)\n", compared,
           calls, fatal_cases);
    fflush(stdout);
    assert(calls > 20000 && fatal_cases > 100 && fatal_cases < compared);
}

/* A handle the decoder refuses (the wrong kind of object, one that does not exist, or null where the generic path takes it) must
 * leave the fast path's native calls, fatal flag and ring head exactly where the generic dispatcher leaves them. */
static void test_nested_fast_ids(void)
{
    static const struct { int kind; size_t at; uint64_t wrong; const char *what; } fields[] = {
        { 0, 8, ID_BUF, "draw cb" },        { 1, 8, ID_BUF, "draw-indexed cb" }, { 2, 8, ID_BUF, "bind-pipeline cb" },
        { 2, 20, ID_BUF, "pipeline" },      { 3, 8, ID_BUF, "viewport cb" },     { 4, 8, ID_POOL, "scissor cb" },
        { 5, 8, ID_PIPE, "vertex cb" },     { 5, 32, ID_PIPE, "vertex buffer" }, { 6, 8, ID_DEV, "index cb" },
        { 6, 16, ID_PIPE, "index buffer" }, { 7, 8, ID_BUF, "push cb" },         { 7, 16, ID_BUF, "push layout" },
        { 8, 8, ID_BUF, "bind cb" },        { 8, 20, ID_BUF, "bind layout" },    { 8, 44, ID_BUF, "bind set" },
    };
    unsigned refused = 0, compared = 0;
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        const uint64_t bad[] = { fields[i].wrong, 0, UINT64_C(77777), ID_SET + 1 };
        for (unsigned b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
            if (!bad[b] && fields[i].at == 8)
                continue; /* a null command buffer is no valid stream: the generic handler dereferences it */
            struct wire body = {0};
            nested_script(&body, 5, 1, 0);
            const size_t at = body.n;
            nested_script(&body, 6, 1, fields[i].kind);
            nested_script(&body, 7, 1, 0);
            memcpy(body.p + at + fields[i].at, &bad[b], sizeof(bad[b]));
            struct nested_result on = nested_run(2, body.p, body.n);
            struct nested_result off = nested_run(0, body.p, body.n);
            if (on.calln != off.calln || memcmp(on.log, off.log, on.calln * sizeof(uint64_t)) || on.fatal != off.fatal ||
                on.head != off.head) {
                fprintf(stderr, "nested fast path differs on %s = %llu: calls %u/%u fatal %d/%d head %u/%u\n", fields[i].what,
                        (unsigned long long)bad[b], on.calln / 2, off.calln / 2, on.fatal, off.fatal, on.head, off.head);
                abort();
            }
            compared++;
            refused += on.fatal;
            free(on.log);
            free(off.log);
            free(body.p);
        }
    }
    printf("venus-streams: nested fast path leaves %u bad handles to the generic path (%u of them refused)\n", compared, refused);
    fflush(stdout);
    assert(refused > 20);
}

/* venus_place.h on the real threads: with ring=auto workers=auto the main ring thread takes the highest SMT pair of the CPUs it has, and each stream worker (made by
 * the ring thread before it narrowed itself, so it still has them all) a pair of its own below it; a native call made by a replayed stream runs on that worker. A ring thread
 * that narrowed itself first would leave its workers on its pair (the set they inherit): the two masks differ only if the order is right. Needs 8 usable CPUs. */
static uint64_t place_worker_seen;
static VKAPI_ATTR void VKAPI_CALL place_draw(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e)
{
    (void)c; (void)a; (void)b; (void)d; (void)e;
    size_t size;
    uint64_t mask;
    if (venus_place_get(&mask, &size)) place_worker_seen = mask;
}

static void test_place_workers(void)
{
    uint64_t cur;
    size_t size;
    assert(venus_place_get(&cur, &size));
    struct venus_place_config c = {0};
    c.automatic[VENUS_PLACE_RING] = c.automatic[VENUS_PLACE_WORKER] = true;
    static struct venus_topo topo;
    unsigned mismatches;
    if (venus_place_probe(cur & ~(uint64_t)VENUS_PLACE_SYSTEM_CPUS & ~(uint64_t)VENUS_PLACE_GATED_CPUS, &topo, &mismatches))
        c.topo = &topo; /* the threads decide with the topology of this machine, so the expected masks must too */
    const struct venus_place_decision ring = venus_place_decide(&c, VENUS_PLACE_RING, cur);
    const struct venus_place_decision worker = venus_place_decide(&c, VENUS_PLACE_WORKER, cur);
    if (ring.verdict != PLACE_REQUEST || worker.verdict != PLACE_REQUEST) {
        puts("venus-streams: placement of the ring and workers skipped (fewer than 3 clean CPU pairs here)");
        return;
    }
    assert(!(ring.request & worker.request));
    venus_place_configure(&c);
    struct fixture *f = fx_create(2, 0);
    f->dev->proc_table.CmdDraw = place_draw;
    fx_start(f);
    struct wire body = {0}, exec = {0}, join = {0};
    w_draw(&body, 0, 1);
    const size_t off = arena_put(&f->arena, &body), sz = body.n;
    w_exec(&exec, 1, &off, &sz, false);
    w_join_barrier(&join);
    place_worker_seen = 0;
    assert(guest_write(f, exec.p, exec.n));
    assert(guest_write(f, join.p, join.n));
    assert(guest_wait_drained(f, 10000));
    cpu_set_t set;
    CPU_ZERO(&set);
    assert(!pthread_getaffinity_np(f->ring->thread, sizeof(set), &set));
    uint64_t ring_now = 0;
    for (unsigned i = 0; i < 64; i++)
        if (CPU_ISSET(i, &set)) ring_now |= UINT64_C(1) << i;
    venus_place_configure(&(struct venus_place_config){0}); /* the other tests run unplaced */
    fx_stop_ring(f);
    fx_destroy(f);
    free(body.p); free(exec.p); free(join.p);
    assert(ring_now == ring.request);
    assert(place_worker_seen == worker.request);
    printf("venus-streams: the ring thread took %llx and a stream worker %llx, apart\n", (unsigned long long)ring_now,
           (unsigned long long)place_worker_seen);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--parity")) {
        test_nested_fast_parity();
        test_nested_fast_ids();
        test_nested_fast_workers();
        test_place_workers();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--cmdcost")) {
        cmdcost();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--cmdcold")) {
        cmdcold();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--fuzz")) {
        const unsigned seeds = argc > 2 ? (unsigned)atoi(argv[2]) : 500;
        const unsigned ops = argc > 3 ? (unsigned)atoi(argv[3]) : 400;
        fuzz_equivalence(seeds, ops, 2, 8);
        printf("venus-streams: %u random walks of %u operations, serial against 2 to 8 workers, agree\n", seeds, ops);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--frame")) {
        bench_frame();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--bench")) {
        bench();
        return 0;
    }
    test_owner_rules();
    test_head_hold_back();
    test_answer();
    test_touch_join_ordered();
    test_stop();
    test_capacity();
    puts("venus-streams: scheduler ownership, head hold-back, touch, join, ordered, stop and capacity passed");
    test_replay_equivalence();
    puts("venus-streams: serial and parallel replay of recorded mixes agree on every command and object");
    test_fuzz_equivalence();
    puts("venus-streams: random walks over updates, allocations, recordings, resets and submits agree serial against parallel");
    test_hostile();
    test_ring_rules();
    test_descriptor_reset_race();
    puts("venus-streams: hostile guests, touch/join rules and the reset race passed");
    test_stop_and_fatal();
    puts("venus-streams: stop and fatal passed");
    test_nested_fast_parity();
    test_nested_fast_ids();
    test_nested_fast_workers();
    test_place_workers();
    return 0;
}
