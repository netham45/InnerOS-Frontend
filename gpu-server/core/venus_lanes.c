#include "venus_lanes.h"
#include "venus_metrics.h"

#include <assert.h>
#include <pthread.h>
#include <stdlib.h>

/* One arena per selected ring, not per Vulkan object or command. */
enum { LANES = 2, RECORDS = 256, ARENA_BYTES = 32 * 1024 };
struct job {
    venus_lane_call run;
    venus_lane_commit commit;
    unsigned offset, next, lane, ticket, dependency[LANES];
};
struct head {
    uint32_t seqno;
    unsigned jobs;
    uint64_t sample_ns;
};
struct lane {
    const void *pool;
    enum venus_lane_family family;
    unsigned first, last, count, done;
    bool exclusive;
    pthread_t thread;
    struct venus_lanes *owner;
};
struct venus_lanes {
    pthread_mutex_t lock;
    pthread_cond_t start, progress;
    bool parallel, stopping, changing_ids;
    unsigned nthreads;
    const atomic_bool *running;
    uint64_t generation;
    struct lane lane[LANES];
    struct job job[RECORDS + 1];
    struct head head[RECORDS];
    unsigned nr, heads, used;
    unsigned head_sequence;
    unsigned latest_mutation[LANES];
    _Alignas(max_align_t) unsigned char arena[ARENA_BYTES];
    struct venus_lane_stats stats;
};

static bool running(const struct venus_lanes *q)
{
    return !q->running || atomic_load_explicit(q->running, memory_order_acquire);
}

static void *worker(void *arg)
{
    struct lane *lane = arg;
    struct venus_lanes *q = lane->owner;
    uint64_t generation = 0;
    pthread_mutex_lock(&q->lock);
    while (!q->stopping) {
        if (generation == q->generation) {
            pthread_cond_wait(&q->start, &q->lock);
            continue;
        }
        generation = q->generation;
        unsigned i = lane->first;
        while (i) {
            const struct job *job = &q->job[i];
            for (unsigned other = 0; other < LANES; other++) {
                if (other == job->lane) continue;
                while (q->lane[other].done < job->dependency[other])
                    pthread_cond_wait(&q->progress, &q->lock);
            }
            pthread_mutex_unlock(&q->lock);
            if (running(q)) job->run(q->arena + job->offset);
            pthread_mutex_lock(&q->lock);
            lane->done = job->ticket;
            pthread_cond_broadcast(&q->progress);
            i = job->next;
        }
    }
    pthread_mutex_unlock(&q->lock);
    return NULL;
}

struct venus_lanes *venus_lanes_create(bool parallel, const atomic_bool *running_flag)
{
    struct venus_lanes *q = calloc(1, sizeof(*q));
    if (!q) return NULL;
    if (pthread_mutex_init(&q->lock, NULL)) goto fail;
    if (pthread_cond_init(&q->start, NULL)) goto fail_lock;
    if (pthread_cond_init(&q->progress, NULL)) goto fail_start;
    q->parallel = parallel;
    q->running = running_flag;
    return q;
fail_start:
    pthread_cond_destroy(&q->start);
fail_lock:
    pthread_mutex_destroy(&q->lock);
fail:
    free(q);
    return NULL;
}

static void stop_workers(struct venus_lanes *q)
{
    pthread_mutex_lock(&q->lock);
    q->stopping = true;
    pthread_cond_broadcast(&q->start);
    pthread_mutex_unlock(&q->lock);
    for (unsigned i = 0; i < q->nthreads; i++) pthread_join(q->lane[i].thread, NULL);
    q->nthreads = 0;
}

void venus_lanes_destroy(struct venus_lanes *q)
{
    if (!q) return;
    assert(!q->nr && !q->heads);
    if (q->nthreads) stop_workers(q);
    pthread_cond_destroy(&q->progress);
    pthread_cond_destroy(&q->start);
    pthread_mutex_destroy(&q->lock);
    free(q);
}

static bool start_workers(struct venus_lanes *q)
{
    if (!q->parallel) return false;
    if (q->nthreads == LANES) return true;
    for (unsigned i = 0; i < LANES; i++) {
        q->lane[i].owner = q;
        if (pthread_create(&q->lane[i].thread, NULL, worker, &q->lane[i])) {
            stop_workers(q);
            q->parallel = false;
            return false;
        }
        q->nthreads++;
    }
    return true;
}

bool venus_lanes_pending(const struct venus_lanes *q) { return q->nr != 0; }
bool venus_lanes_changing_ids(const struct venus_lanes *q) { return q->changing_ids; }

void *venus_lanes_record(struct venus_lanes *q, enum venus_lane_family family,
                        const void *pool, bool exclusive, size_t size,
                        venus_lane_call run, venus_lane_commit commit)
{
    const unsigned align = _Alignof(max_align_t);
    const unsigned offset = (q->used + align - 1) & ~(align - 1);
    if (!pool || q->nr == RECORDS || q->heads == RECORDS || size > ARENA_BYTES - offset)
        return NULL;

    unsigned i = 0;
    while (i < LANES && (!q->lane[i].pool || q->lane[i].pool != pool ||
                         q->lane[i].family != family)) i++;
    if (i == LANES) {
        i = 0;
        while (i < LANES && q->lane[i].pool) i++;
        if (i == LANES) return NULL;
    }
    struct lane *lane = &q->lane[i];
    if (lane->count && (lane->exclusive || exclusive)) return NULL;
    const unsigned job = ++q->nr;
    if (lane->count) q->job[lane->last].next = job;
    else lane->first = job;
    lane->last = job;
    lane->pool = pool;
    lane->family = family;
    lane->exclusive = exclusive;
    q->changing_ids |= exclusive;
    q->job[job] = (struct job){ .run = run, .commit = commit, .offset = offset,
                               .lane = i, .ticket = ++lane->count };
    if (family == VENUS_LANE_COMMAND)
        for (unsigned other = 0; other < LANES; other++)
            if (q->lane[other].pool && q->lane[other].family == VENUS_LANE_DESCRIPTOR)
                q->job[job].dependency[other] = q->latest_mutation[other];
    q->used = offset + size;
    return q->arena + offset;
}

void venus_lanes_mark_changing_ids(struct venus_lanes *q)
{
    assert(q->nr && q->lane[q->job[q->nr].lane].family == VENUS_LANE_DESCRIPTOR);
    q->changing_ids = true;
}

void venus_lanes_order_descriptor_mutation(struct venus_lanes *q, void *record)
{
    assert(q->nr && record == q->arena + q->job[q->nr].offset);
    struct job *job = &q->job[q->nr];
    assert(q->lane[job->lane].family == VENUS_LANE_DESCRIPTOR);
    for (unsigned other = 0; other < LANES; other++)
        if (q->lane[other].pool && q->lane[other].family == VENUS_LANE_COMMAND)
            job->dependency[other] = q->lane[other].count;
    q->latest_mutation[job->lane] = job->ticket;
}

bool venus_lanes_seal(struct venus_lanes *q, uint32_t head)
{
    assert(q->nr);
    if (q->heads == RECORDS) return false;
    const uint64_t sample_ns = (++q->head_sequence & 63) == 0 ? venus_mono_ns() : 0;
    q->head[q->heads++] = (struct head){ head, q->nr, sample_ns };
    return true;
}

static void publish_head(struct venus_lanes *q, const struct head *h, void *ring,
                         venus_lane_head publish)
{
    if (h->sample_ns) {
        const uint64_t now = venus_mono_ns();
        const uint64_t ns = now > h->sample_ns ? now - h->sample_ns : 0;
        const uint64_t us = (ns + 999) / 1000;
        unsigned bucket = us > 1 ? 64 - __builtin_clzll(us - 1) : 0;
        if (bucket >= VENUS_HEAD_LAG_BINS) bucket = VENUS_HEAD_LAG_BINS - 1;
        q->stats.head_lag[bucket]++;
        if (q->stats.head_max_ns < ns) q->stats.head_max_ns = ns;
    }
    publish(ring, h->seqno);
}

bool venus_lanes_drain(struct venus_lanes *q, void *ring, venus_lane_head publish)
{
    if (!q->nr) return true;
    const bool wide = q->lane[1].count != 0;
    const bool parallel = wide && running(q) && start_workers(q);
    q->stats.waves++;
    q->stats.wide += wide;
    q->stats.jobs += q->nr;
    if (wide) q->stats.wide_jobs += q->nr;
    if (q->stats.max_jobs < q->nr) q->stats.max_jobs = q->nr;
    if (parallel) {
        pthread_mutex_lock(&q->lock);
        q->generation++;
        pthread_cond_broadcast(&q->start);
        pthread_mutex_unlock(&q->lock);
    }

    bool commit_ok = true;
    unsigned head = 0;
    for (unsigned i = 1; i <= q->nr; i++) {
        const struct job *job = &q->job[i];
        void *record = q->arena + job->offset;
        if (parallel) {
            struct lane *lane = &q->lane[job->lane];
            pthread_mutex_lock(&q->lock);
            while (lane->done < job->ticket) pthread_cond_wait(&q->progress, &q->lock);
            pthread_mutex_unlock(&q->lock);
        } else if (commit_ok && running(q)) {
            job->run(record);
        }
        const bool publish_job = commit_ok && running(q);
        if (job->commit) {
            const bool ok = job->commit(record, publish_job);
            if (publish_job) commit_ok = ok;
        }
        if (commit_ok && publish_job) {
            while (head < q->heads && q->head[head].jobs == i)
                publish_head(q, &q->head[head++], ring, publish);
        }
    }

    /* Synchronize with the workers' last read of each job's next link. */
    if (parallel) pthread_mutex_lock(&q->lock);
    for (unsigned i = 0; i < LANES; i++) {
        q->lane[i].pool = NULL;
        q->lane[i].first = q->lane[i].last = q->lane[i].count = 0;
        q->lane[i].done = 0;
    }
    if (parallel) pthread_mutex_unlock(&q->lock);
    q->nr = q->heads = q->used = 0;
    for (unsigned i = 0; i < LANES; i++) q->latest_mutation[i] = 0;
    q->changing_ids = false;
    return commit_ok;
}

struct venus_lane_stats venus_lanes_collect(struct venus_lanes *q)
{
    const struct venus_lane_stats stats = q->stats;
    q->stats = (struct venus_lane_stats){0};
    return stats;
}
