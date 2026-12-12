#ifndef PS5WL_VENUS_ASYNC_H
#define PS5WL_VENUS_ASYNC_H

#include <stdatomic.h>
#include <stdbool.h>

/* A small process-wide pool for native calls that must not hold a Venus ring
 * (pipeline compiles). A producer submits a job, publishes objects that carry
 * an atomic "pending" flag, and every consumer of such an object calls
 * venus_async_wait_flag() before using its native handle. A group counts the
 * jobs of one context so teardown and destruction of objects a job reads can
 * wait for them.
 *
 * The worker broadcasts after every job returns: a job must clear its flags
 * before it returns and must not touch a flagged object afterwards.
 */
struct venus_async_group {
    atomic_uint pending; /* submitted and not yet returned */
    unsigned running;    /* executing now; guarded by the pool lock */
};

typedef void (*venus_async_fn)(void *job);

static inline void venus_async_group_init(struct venus_async_group *group)
{
    atomic_init(&group->pending, 0);
    group->running = 0;
}

/* False when the queue is full or no worker can run: the caller does the work
 * itself, in order, as it always did. A true return means run(job) will be
 * called exactly once on a worker thread. */
bool venus_async_submit(struct venus_async_group *group, venus_async_fn run, void *job);

/* Block until *pending is false. Returns at once for a flag that is not set. */
void venus_async_wait_flag(const atomic_bool *pending);

/* Block until every job submitted to the group has returned. */
void venus_async_wait_idle(struct venus_async_group *group);

#endif
