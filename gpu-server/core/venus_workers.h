#ifndef PS5WL_VENUS_WORKERS_H
#define PS5WL_VENUS_WORKERS_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

/* Worker threads shared by every Venus context.
 *
 * A context's main ring hands work to other threads: command streams (venus_streams.c) and pipeline compiles (vkr_pipeline_jobs.c), up to three at a time of
 * each.  Threads of its own for that were six stacks per context, and a game session has a dozen contexts of which one or two work at a time.  Here a context
 * has a source, not threads: a pool's threads visit the sources that called venus_workers_wake.
 *
 * A pool has as many threads as work at the same time, plus one that waits: the thread that takes the last waiting one's place starts another first, up to the
 * sum of the sources' limits.  So no source ever waits because the threads are held by another one's work (a stream that waits for a compile, a compile that waits
 * for the guest's memory), exactly as with threads of its own.  A thread beyond the one that waits ends after VENUS_WORKERS_LINGER_S without work; with the last
 * source gone all of them end. */
enum { VENUS_WORKERS_LINGER_S = 10 };

struct venus_workers;
struct venus_source {
    /* Does what there is to do and returns; runs on up to `limit` threads at once (a visit beyond that finds nothing free and returns).  A wake during a visit is
     * another visit, so work that appears after serve last looked is never missed. */
    void (*serve)(struct venus_source *source);
    /* the pool's, under its lock */
    struct venus_source *next;
    unsigned limit, visits_due, visitors, owner;
    bool closing;
};

struct venus_workers {
    pthread_mutex_t lock;
    pthread_cond_t work, left;
    void (*thread_start)(void);           /* on every new thread, before its first visit; may be NULL */
    struct venus_source *ready, **ready_tail;
    unsigned threads, idle, limit;
};
#define VENUS_WORKERS_INIT(start_) \
    { .lock = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .left = PTHREAD_COND_INITIALIZER, .thread_start = (start_) }

/* Adds a source (zeroed but for `serve`) that wants up to `limit` threads.  False when the pool has no thread and none can be started.  New threads inherit the CPU
 * set of the first caller or of a worker: call it before the calling thread narrows its own. */
bool venus_workers_add(struct venus_workers *w, struct venus_source *source, unsigned limit);
/* One more visit.  Any thread, also from serve; the source's own lock may be held. */
void venus_workers_wake(struct venus_workers *w, struct venus_source *source);
/* No visit runs or comes any more once this returns.  Not from serve. */
void venus_workers_remove(struct venus_workers *w, struct venus_source *source);

#endif
