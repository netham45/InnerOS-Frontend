#include "venus_streams.h"
#include "venus_place.h"
#include "venus_workers.h"

#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { OWNERS = VENUS_STREAMS_JOBS, BUFFER_ALIGN = 4096 };

struct sjob {
    void *buf;
    size_t cap, bytes;
    uint64_t seq;
    uint32_t start;
    unsigned owner;
    bool claimed, done;
};

struct sowner {
    const void *key;
    unsigned inflight;
    bool active;
};

/* One of the jobs the queue may run at the same time; the thread that runs it changes. */
struct lane {
    bool busy;
    struct venus_place_tally tally; /* written by the thread that has the lane; the collector reads snapshots */
};

struct venus_streams {
    pthread_mutex_t lock;
    pthread_cond_t done;
    struct venus_source source;
    atomic_bool stopping;
    bool joined;
    const atomic_bool *running;
    venus_streams_run run;
    void *user;
    void *ring;
    venus_streams_head publish;
    unsigned nworkers;
    struct lane lane[VENUS_STREAMS_MAX_WORKERS];
    /* [head_seq, tail_seq) are submitted and not yet retired. Sequence
     * numbers start at 1; head_seq is the oldest unfinished job. */
    uint64_t head_seq, tail_seq;
    atomic_uint inflight; /* submitted jobs not yet finished */
    size_t bytes_inflight;
    struct sjob job[VENUS_STREAMS_JOBS];
    struct sowner owner[OWNERS];
    atomic_uint ring_head; /* written by the ring thread, without the lock */
    uint32_t published;
    unsigned done_waiters; /* threads asleep on done */
    uint64_t started_ns;
    struct venus_stream_stats stats;
};

/* Off the ring threads' CPUs, on pairs of their own (venus_place.h); a no-op unless PS5WL_VENUS_PLACE or the venus-place file asks. */
static void worker_place(void)
{
    static atomic_uint workers;
    venus_place_apply(VENUS_PLACE_WORKER, atomic_fetch_add_explicit(&workers, 1, memory_order_relaxed));
}

/* The threads of every ring's streams. */
static struct venus_workers pool = VENUS_WORKERS_INIT(worker_place);

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static bool seq_ge(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

/* tests/venus-streams-publish.c delays threads here, on either side of the head handshake and of the wake-ups. */
#ifdef VENUS_STREAMS_TEST_JITTER
void venus_streams_test_jitter(void);
#define JITTER() venus_streams_test_jitter()
#else
#define JITTER() ((void)0)
#endif

/* The caller holds the lock. */
static void wait_done(struct venus_streams *q)
{
    q->done_waiters++;
    pthread_cond_wait(&q->done, &q->lock);
    q->done_waiters--;
}

static struct sjob *slot(struct venus_streams *q, uint64_t seq)
{
    return &q->job[seq % VENUS_STREAMS_JOBS];
}

bool venus_streams_cancelled(const struct venus_streams *q)
{
    return atomic_load_explicit(&q->stopping, memory_order_acquire) ||
           (q->running && !atomic_load_explicit(q->running, memory_order_acquire));
}

/* The caller holds the lock. Never backwards. */
static void show_locked(struct venus_streams *q, uint32_t head)
{
    if (head != q->published && seq_ge(head, q->published)) {
        q->published = head;
        q->stats.publishes++;
        if (q->publish) q->publish(q->ring, head);
    }
}

/* Never beyond what the producer declared, never beyond the oldest unfinished
 * job's start. The caller holds the lock. */
static void publish_locked(struct venus_streams *q)
{
    uint32_t limit = atomic_load(&q->ring_head);
    JITTER();
    if (q->head_seq < q->tail_seq) {
        const uint32_t start = slot(q, q->head_seq)->start;
        if (!seq_ge(start, limit)) limit = start;
    }
    show_locked(q, limit);
}

/* Lowest-numbered job whose owner is idle and which has no earlier job of the
 * same owner still waiting: per-owner FIFO, work conserving across owners.
 * Because the lowest eligible job is always taken first, the oldest unfinished
 * job is running or runnable whenever a worker is free, so a worker blocked
 * in venus_streams_ordered can never starve the job it waits for. */
static struct sjob *claim_locked(struct venus_streams *q)
{
    bool blocked[OWNERS] = {false};
    for (uint64_t s = q->head_seq; s < q->tail_seq; s++) {
        struct sjob *j = slot(q, s);
        if (j->claimed || blocked[j->owner]) continue;
        struct sowner *o = &q->owner[j->owner];
        if (o->active) {
            blocked[j->owner] = true;
            continue;
        }
        j->claimed = true;
        o->active = true;
        return j;
    }
    return NULL;
}

static void finish_locked(struct venus_streams *q, struct sjob *j)
{
    struct sowner *o = &q->owner[j->owner];
    j->done = true;
    o->active = false;
    o->inflight--;
    /* Sequentially consistent, before publish_locked reads ring_head: venus_streams_publish relies on it. */
    atomic_fetch_sub(&q->inflight, 1);
    JITTER();
    while (q->head_seq < q->tail_seq && slot(q, q->head_seq)->done) {
        q->bytes_inflight -= slot(q, q->head_seq)->bytes;
        q->head_seq++;
    }
    publish_locked(q);
    /* Wake only those who can use it: every wake-up of a sleeper is a trip to this lock, which the ring thread takes to submit. */
    if (q->done_waiters)
        pthread_cond_broadcast(&q->done);
    /* This worker takes the next job itself.  A second one is only newly runnable if it waited behind this owner. */
    if (o->inflight)
        venus_workers_wake(&pool, &q->source);
}

/* A thread of the pool, while the queue has a job it can run and a lane is free.  With every lane busy it leaves: the threads that have them look for the next job
 * themselves. */
static void serve(struct venus_source *source)
{
    struct venus_streams *q = (struct venus_streams *)((char *)source - offsetof(struct venus_streams, source));
    static _Thread_local unsigned last_cpu; /* venus_place_tally.last_plus1 of this thread, whichever lane it had */
    pthread_mutex_lock(&q->lock);
    unsigned index = 0;
    while (index < q->nworkers && q->lane[index].busy) index++;
    struct sjob *j = index < q->nworkers ? claim_locked(q) : NULL;
    if (!j) {
        pthread_mutex_unlock(&q->lock);
        return;
    }
    struct lane *lane = &q->lane[index];
    lane->busy = true;
    lane->tally.last_plus1 = last_cpu;
    do {
        const bool run = !venus_streams_cancelled(q);
        const uint64_t seq = j->seq;
        pthread_mutex_unlock(&q->lock);
        uint64_t begin = 0;
        if (run) {
            begin = now_ns();
            q->run(j->buf, q->user, index, seq);
        }
        const uint64_t busy = run ? now_ns() - begin : 0;
        if (run) venus_place_tally_note(&lane->tally, venus_place_aux()); /* where the job ended */
        /* A slot keeps a buffer up to VENUS_STREAMS_KEEP_BYTES for its next job; a larger one goes back now (64 slots each kept the largest they
         * ever got).  The slot is still in [head_seq, tail_seq): the producer does not touch it until finish_locked. */
        if (j->cap > VENUS_STREAMS_KEEP_BYTES) {
            free(j->buf);
            j->buf = NULL;
            j->cap = 0;
        }
        pthread_mutex_lock(&q->lock);
        q->stats.busy_ns += busy;
        if (!run) q->stats.aborted++;
        finish_locked(q, j);
    } while ((j = claim_locked(q)));
    last_cpu = lane->tally.last_plus1;
    lane->busy = false;
    pthread_mutex_unlock(&q->lock);
}

struct venus_streams *venus_streams_create(unsigned workers, const atomic_bool *running,
                                           venus_streams_run run, void *user, void *ring,
                                           venus_streams_head publish, uint32_t head0)
{
    if (!workers || workers > VENUS_STREAMS_MAX_WORKERS || !run) return NULL;
    struct venus_streams *q = calloc(1, sizeof(*q));
    if (!q) return NULL;
    if (pthread_mutex_init(&q->lock, NULL)) goto fail;
    if (pthread_cond_init(&q->done, NULL)) goto fail_lock;
    atomic_init(&q->stopping, false);
    atomic_init(&q->inflight, 0);
    q->running = running;
    q->run = run;
    q->user = user;
    q->ring = ring;
    q->publish = publish;
    q->nworkers = workers;
    q->head_seq = q->tail_seq = 1;
    atomic_init(&q->ring_head, head0);
    q->published = head0;
    q->stats.workers = workers;
    q->started_ns = now_ns();
    q->source.serve = serve;
    if (!venus_workers_add(&pool, &q->source, workers)) goto fail_done;
    return q;
fail_done:
    pthread_cond_destroy(&q->done);
fail_lock:
    pthread_mutex_destroy(&q->lock);
fail:
    free(q);
    return NULL;
}

void venus_streams_stop(struct venus_streams *q)
{
    if (!q || q->joined) return;
    pthread_mutex_lock(&q->lock);
    atomic_store_explicit(&q->stopping, true, memory_order_release);
    pthread_cond_broadcast(&q->done);
    /* The queued jobs are dropped here; those behind a running job of the same owner by the thread that runs it. */
    for (struct sjob *j; (j = claim_locked(q));) {
        q->stats.aborted++;
        finish_locked(q, j);
    }
    pthread_mutex_unlock(&q->lock);
    venus_workers_remove(&pool, &q->source);
    q->joined = true;
}

void venus_streams_destroy(struct venus_streams *q)
{
    if (!q) return;
    venus_streams_stop(q);
    assert(q->head_seq == q->tail_seq);
    pthread_cond_destroy(&q->done);
    pthread_mutex_destroy(&q->lock);
    for (unsigned i = 0; i < VENUS_STREAMS_JOBS; i++) free(q->job[i].buf);
    free(q);
}

void *venus_streams_reserve(struct venus_streams *q, size_t bytes)
{
    if (!bytes || bytes > VENUS_STREAMS_MAX_JOB_BYTES) return NULL;
    pthread_mutex_lock(&q->lock);
    bool waited = false;
    uint64_t begin = 0;
    while (!atomic_load_explicit(&q->stopping, memory_order_acquire) &&
           (q->tail_seq - q->head_seq >= VENUS_STREAMS_JOBS ||
            (q->head_seq != q->tail_seq && q->bytes_inflight + bytes > VENUS_STREAMS_MAX_BYTES))) {
        if (!waited) begin = now_ns();
        waited = true;
        wait_done(q);
    }
    if (waited) q->stats.wait_ns += now_ns() - begin;
    if (atomic_load_explicit(&q->stopping, memory_order_acquire)) {
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }
    struct sjob *j = slot(q, q->tail_seq);
    pthread_mutex_unlock(&q->lock);
    /* The slot is outside [head_seq, tail_seq): no worker can read it. */
    if (j->cap < bytes) {
        const size_t cap = (bytes + BUFFER_ALIGN - 1) & ~(size_t)(BUFFER_ALIGN - 1);
        void *buf = realloc(j->buf, cap);
        if (!buf) return NULL;
        j->buf = buf;
        j->cap = cap;
    }
    j->bytes = bytes;
    return j->buf;
}

uint64_t venus_streams_submit(struct venus_streams *q, const void *owner, uint32_t head_before)
{
    pthread_mutex_lock(&q->lock);
    if (atomic_load_explicit(&q->stopping, memory_order_acquire)) {
        pthread_mutex_unlock(&q->lock);
        return 0;
    }
    unsigned idx = OWNERS, spare = OWNERS;
    for (unsigned i = 0; i < OWNERS; i++) {
        if (q->owner[i].inflight) {
            if (q->owner[i].key == owner) {
                idx = i;
                break;
            }
        } else if (spare == OWNERS) {
            spare = i;
        }
    }
    if (idx == OWNERS) {
        /* At most one owner per job and fewer than OWNERS jobs are in
         * flight, so an idle entry always exists. */
        assert(spare != OWNERS);
        idx = spare;
        q->owner[idx] = (struct sowner){ .key = owner };
    }
    struct sjob *j = slot(q, q->tail_seq);
    j->seq = q->tail_seq;
    j->start = head_before;
    j->owner = idx;
    j->claimed = j->done = false;
    q->owner[idx].inflight++;
    q->bytes_inflight += j->bytes;
    q->stats.jobs++;
    q->stats.bytes += j->bytes;
    const unsigned now = atomic_fetch_add_explicit(&q->inflight, 1, memory_order_release) + 1;
    if (now > q->stats.max_inflight) q->stats.max_inflight = now;
    q->tail_seq++;
    const uint64_t seq = j->seq;
    pthread_mutex_unlock(&q->lock);
    venus_workers_wake(&pool, &q->source);
    return seq;
}

bool venus_streams_idle(const struct venus_streams *q)
{
    return !atomic_load_explicit(&q->inflight, memory_order_acquire);
}

static bool owner_busy_locked(struct venus_streams *q, const void *owner)
{
    for (unsigned i = 0; i < OWNERS; i++)
        if (q->owner[i].inflight && q->owner[i].key == owner) return true;
    return false;
}

bool venus_streams_touch(struct venus_streams *q, const void *owner)
{
    if (venus_streams_idle(q)) return true;
    pthread_mutex_lock(&q->lock);
    q->stats.touches++;
    bool waited = false;
    uint64_t begin = 0;
    while (owner_busy_locked(q, owner) && !atomic_load_explicit(&q->stopping, memory_order_acquire)) {
        if (!waited) {
            begin = now_ns();
            q->stats.touch_waits++;
        }
        waited = true;
        wait_done(q);
    }
    if (waited) q->stats.wait_ns += now_ns() - begin;
    const bool ok = !owner_busy_locked(q, owner);
    pthread_mutex_unlock(&q->lock);
    return ok;
}

bool venus_streams_join_all(struct venus_streams *q)
{
    if (venus_streams_idle(q)) return !venus_streams_cancelled(q);
    pthread_mutex_lock(&q->lock);
    const uint64_t target = q->tail_seq;
    bool waited = false;
    uint64_t begin = 0;
    while (q->head_seq < target && !atomic_load_explicit(&q->stopping, memory_order_acquire)) {
        if (!waited) {
            begin = now_ns();
            q->stats.join_waits++;
        }
        waited = true;
        wait_done(q);
    }
    if (waited) q->stats.wait_ns += now_ns() - begin;
    /* Jobs dropped or cut short by a stop count as finished for the scheduler,
     * but the commands the join guards must not run on their half-done state. */
    const bool ok = q->head_seq >= target && !venus_streams_cancelled(q);
    pthread_mutex_unlock(&q->lock);
    return ok;
}

void venus_streams_publish(struct venus_streams *q, uint32_t head)
{
    if (!seq_ge(head, atomic_load_explicit(&q->ring_head, memory_order_relaxed)))
        return;
    atomic_store(&q->ring_head, head);
    JITTER();
    /* With a job in flight the head cannot pass that job's start, which is behind this one: there is nothing to publish, and the worker
     * that finishes the job reads ring_head after it lowers inflight (both sequentially consistent), so it sees this value. */
    if (atomic_load(&q->inflight))
        return;
    JITTER();
    pthread_mutex_lock(&q->lock);
    publish_locked(q);
    pthread_mutex_unlock(&q->lock);
}

void venus_streams_answer(struct venus_streams *q, uint32_t head)
{
    pthread_mutex_lock(&q->lock);
    atomic_store(&q->ring_head, head);
    show_locked(q, head);
    pthread_mutex_unlock(&q->lock);
}

bool venus_streams_ordered(struct venus_streams *q, uint64_t seq)
{
    pthread_mutex_lock(&q->lock);
    bool waited = false;
    uint64_t begin = 0;
    while (q->head_seq < seq && !venus_streams_cancelled(q)) {
        if (!waited) {
            begin = now_ns();
            q->stats.ordered_waits++;
        }
        waited = true;
        wait_done(q);
    }
    if (waited) q->stats.wait_ns += now_ns() - begin;
    const bool ok = q->head_seq >= seq;
    pthread_mutex_unlock(&q->lock);
    return ok;
}

struct venus_stream_stats venus_streams_collect(const struct venus_streams *q)
{
    struct venus_streams *m = (struct venus_streams *)q;
    pthread_mutex_lock(&m->lock);
    struct venus_stream_stats stats = q->stats;
    pthread_mutex_unlock(&m->lock);
    /* The workers' placement since the scheduler started: a snapshot of each lane's tally (their writers are the workers, no lock is held). */
    memset(&stats.workers_place, 0, sizeof(stats.workers_place));
    for (unsigned i = 0; i < q->nworkers; i++) {
        struct venus_place_tally t;
        venus_place_tally_snapshot(&q->lane[i].tally, &t);
        venus_place_tally_add(&stats.workers_place, &t);
    }
    stats.up_ns = now_ns() - q->started_ns;
    return stats;
}
