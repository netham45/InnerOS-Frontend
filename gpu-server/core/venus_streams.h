#ifndef PS5WL_VENUS_STREAMS_H
#define PS5WL_VENUS_STREAMS_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "venus_place.h"

/* Stream-level parallel replay of vkExecuteCommandStreamsMESA.
 *
 * One producer (the ring thread) hands whole command streams, about 255 us
 * each, to N workers; the lanes' per-command synchronisation (every ~4
 * commands) is what made them lose. Ordering rests on four rules, all enforced
 * here and driven by the renderer glue:
 *
 *  - ownership: a job names one owner (its command pool). Jobs of one owner
 *    run in submit order, never concurrently. Jobs of different owners may run
 *    in any order and concurrently.
 *  - touch: before the producer uses an owned object it waits for every
 *    in-flight job of that owner (venus_streams_touch).
 *  - join: before a command that can destroy or invalidate anything a job
 *    reads (queue submit, destroy, free, reset) the producer waits for all
 *    jobs (venus_streams_join_all).
 *  - ordered: a worker about to run a command that touches state shared
 *    between owners waits for every older job to finish
 *    (venus_streams_ordered), so such commands keep their submit order.
 *
 * The ring head the guest reads stops at the oldest unfinished job's start,
 * except for an answer (venus_streams_answer). Heads are published from the
 * producer and from the worker that retires the oldest job, always in order.
 */
struct venus_streams;

enum {
    VENUS_STREAMS_MAX_WORKERS = 8,
    /* Streams a Venus context replays at once when the profile does not name a fifth value (venus_profile_start): the bench's
     * speedup is the same for 2, 3 and 4, and the console keeps cores for the game's own threads. */
    VENUS_STREAMS_DEFAULT_WORKERS = 3,
    VENUS_STREAMS_JOBS = 64,
    /* Snapshot bytes allowed in flight. A job larger than this runs inline. */
    VENUS_STREAMS_MAX_BYTES = 16u << 20,
    VENUS_STREAMS_MAX_JOB_BYTES = 1u << 20,
    /* A job slot keeps its payload buffer for the next job up to this size; a larger one is freed once its job ran. */
    VENUS_STREAMS_KEEP_BYTES = 64u << 10,
};

/* Runs on a worker: a thread shared with the other contexts' schedulers (venus_workers.h). `worker` is one of the `workers` places of this scheduler, held by one
 * job at a time, not a thread. `payload` is what the producer wrote after reserve. The
 * callback must poll venus_streams_cancelled between commands. */
typedef void (*venus_streams_run)(void *payload, void *user, unsigned worker, uint64_t seq);
/* Publishes a ring head. Called with the scheduler lock held, in order. */
typedef void (*venus_streams_head)(void *ring, uint32_t head);

struct venus_streams *venus_streams_create(unsigned workers, const atomic_bool *running,
                                           venus_streams_run run, void *user, void *ring,
                                           venus_streams_head publish, uint32_t head0);
/* Implies venus_streams_stop. */
void venus_streams_destroy(struct venus_streams *q);

/* Producer only. Returns a payload buffer of at least `bytes`, valid until the
 * next reserve if not submitted. Blocks while the queue or its byte budget is
 * full. NULL when stopping or when bytes exceeds VENUS_STREAMS_MAX_JOB_BYTES. */
void *venus_streams_reserve(struct venus_streams *q, size_t bytes);
/* Producer only. Queues the reserved job. `head_before` is the ring head
 * before the command that carries the job. Returns the job's sequence number,
 * or 0 when stopping (the job is dropped). */
uint64_t venus_streams_submit(struct venus_streams *q, const void *owner, uint32_t head_before);

/* True when no job is queued or running. Lock-free. */
bool venus_streams_idle(const struct venus_streams *q);
/* Waits for the owner's in-flight jobs. False if stopped first. */
bool venus_streams_touch(struct venus_streams *q, const void *owner);
/* Waits for every job submitted so far. False when the scheduler is stopping
 * or the ring was stopped, even if nothing is in flight: jobs may then have
 * been dropped or cut short, and the guarded command must not run. Any thread. */
bool venus_streams_join_all(struct venus_streams *q);
/* Producer: every command before `head` has finished or is queued. */
void venus_streams_publish(struct venus_streams *q, uint32_t head);
/* Producer: as venus_streams_publish, and the last command before `head` wrote a reply, for which a thread of the guest waits. The head passes the
 * unfinished jobs: what the guest may reuse after that, the storage of their streams, was copied when they were queued, and a command that depends on a
 * job waits for it here (touch, join) whatever the head says. */
void venus_streams_answer(struct venus_streams *q, uint32_t head);
/* Worker: waits until every job older than `seq` has finished. False when
 * stopped, in which case the caller abandons its job. */
bool venus_streams_ordered(struct venus_streams *q, uint64_t seq);
bool venus_streams_cancelled(const struct venus_streams *q);
/* Producer: abandon queued jobs, wait for running ones. */
void venus_streams_stop(struct venus_streams *q);

struct venus_stream_stats {
    uint64_t jobs, aborted, bytes, touches, touch_waits, join_waits, ordered_waits;
    uint64_t wait_ns, busy_ns, publishes;
    unsigned max_inflight, workers;
    /* Counted by the renderer glue. */
    uint64_t inline_streams, inline_reply, inline_oversize, inline_ineligible,
        inline_secondary, joins_destroy, joins_submit, soft_set_misses;
    /* Where the workers' jobs ended since the scheduler started (venus_place.h), and how long ago that was. */
    struct venus_place_tally workers_place;
    uint64_t up_ns;
};
struct venus_stream_stats venus_streams_collect(const struct venus_streams *q);

/* Number of stream workers requested for a context: 0 (default) disables. */
unsigned venus_stream_workers(uint32_t context);
/* How the ring replays the hot commands of a stream (vkr_transport.c): 2 (default) decodes them in runs and prefetches the native objects
 * the run hands to the driver, 1 decodes them in runs only, 0 sends every command through the generic dispatcher. Sixth value of
 * PS5WL_VENUS_PROFILE or /data/inneros/venus-profile: 1 = 0, 2 = 1, anything else = 2. */
unsigned venus_nested_fast(uint32_t context);
void venus_stream_report(uint32_t context, uint64_t ring, const struct venus_stream_stats *stats);

#endif
