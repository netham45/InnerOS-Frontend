/* Stress of the stream scheduler's head publication (venus_streams.c), where the ring thread stores ring_head without the lock and a worker finishing the last
 * job publishes it, and of its wake-ups.  One ring thread submits jobs, publishes heads and waits as the ring does (touch, join, full queue); the workers run jobs
 * of random length; both sides are delayed at random around the handshake (VENUS_STREAMS_TEST_JITTER).  Checked:
 *  - the published head never goes back and never passes the start of an unfinished job;
 *  - no publication is lost: once no job is in flight, the published head is the last one given, without another call;
 *  - no wake-up is lost: every wait ends (a watchdog aborts a run that stops making progress).
 * Built with venus_streams.c and -DVENUS_STREAMS_TEST_JITTER.  usage: venus-streams-publish [seed] [rounds] */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "venus_streams.h"

enum { OWNERS = 3, JOB_BYTES = 64 };

static atomic_uint published;         /* what the guest reads */
static atomic_uint_fast64_t progress;
/* Jobs not yet run to the end, by sequence number: the head may not pass the start of any of them. */
static atomic_uint open_start[VENUS_STREAMS_JOBS];
static atomic_bool open_job[VENUS_STREAMS_JOBS];

static _Thread_local unsigned rng = 0;
static unsigned seed = 1;
static unsigned roll(unsigned n)
{
    if (!rng)
        rng = seed * 2654435761u + (unsigned)(uintptr_t)pthread_self() + 1;
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng % n;
}

static void spin(unsigned n)
{
    for (volatile unsigned i = 0; i < n; i++)
        ;
}

void venus_streams_test_jitter(void)
{
    const unsigned r = roll(1000);
    if (r < 600)
        return;
    if (r < 950)
        spin(roll(400));
    else if (r < 998)
        sched_yield();
    else
        usleep(roll(50));
}

static void publish(void *ring, uint32_t head)
{
    (void)ring;
    assert((int32_t)(head - atomic_load(&published)) >= 0);
    for (unsigned i = 0; i < VENUS_STREAMS_JOBS; i++)
        if (atomic_load(&open_job[i]))
            assert((int32_t)(atomic_load(&open_start[i]) - head) >= 0);
    atomic_store(&published, head);
}

static void run(void *payload, void *user, unsigned index, uint64_t seq)
{
    (void)payload;
    (void)user;
    (void)index;
    venus_streams_test_jitter();
    spin(roll(200));
    atomic_store(&open_job[seq % VENUS_STREAMS_JOBS], false);
}

static void *watchdog(void *arg)
{
    (void)arg;
    uint64_t seen = 0;
    for (;;) {
        sleep(20);
        const uint64_t now = atomic_load(&progress);
        if (now == seen) {
            fprintf(stderr, "venus-streams-publish: no progress for 20 s (seed %u): a wake-up was lost\n", seed);
            abort();
        }
        seen = now;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    seed = argc > 1 ? (unsigned)atoi(argv[1]) : 1;
    const unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 20000;
    static int owner[OWNERS];
    pthread_t dog;
    assert(!pthread_create(&dog, NULL, watchdog, NULL));

    uint32_t head = 100;
    atomic_store(&published, head);
    const unsigned workers = 1 + seed % 4;
    struct venus_streams *q = venus_streams_create(workers, NULL, run, NULL, NULL, publish, head);
    assert(q);
    unsigned long long jobs = 0, checks = 0;
    for (unsigned round = 0; round < rounds; round++) {
        /* A burst: now and then longer than the queue, so that the ring also sleeps for room. */
        const unsigned burst = roll(200) == 0 ? VENUS_STREAMS_JOBS + 8 : 1 + roll(4);
        for (unsigned b = 0; b < burst; b++) {
            void *buf = venus_streams_reserve(q, JOB_BYTES);
            assert(buf);
            const uint64_t seq = jobs + 1;
            atomic_store(&open_start[seq % VENUS_STREAMS_JOBS], head);
            atomic_store(&open_job[seq % VENUS_STREAMS_JOBS], true);
            assert(venus_streams_submit(q, &owner[roll(OWNERS)], head) == seq);
            jobs++;
            head += 1 + roll(8);
            /* Publications that land while the job runs, ends or has ended. */
            for (unsigned p = 0, n = 1 + roll(3); p < n; p++) {
                if (roll(2))
                    spin(roll(300));
                venus_streams_publish(q, head);
                head += roll(2);
            }
        }
        venus_streams_publish(q, head);
        if (roll(8) == 0)
            assert(venus_streams_touch(q, &owner[roll(OWNERS)]));
        if (roll(16) == 0)
            assert(venus_streams_join_all(q));
        if (roll(2) == 0) {
            /* The ring goes idle: whoever ends the last job must show the last head.  Nothing here calls the scheduler again. */
            while (!venus_streams_idle(q))
                sched_yield();
            struct timespec start, now;
            clock_gettime(CLOCK_MONOTONIC, &start);
            while (atomic_load(&published) != head) {
                sched_yield();
                clock_gettime(CLOCK_MONOTONIC, &now);
                if (now.tv_sec - start.tv_sec > 2) {
                    fprintf(stderr, "venus-streams-publish: head %u lost, the guest still reads %u (seed %u, round %u)\n", head,
                            atomic_load(&published), seed, round);
                    return 1;
                }
            }
            checks++;
        }
        atomic_fetch_add(&progress, 1);
    }
    assert(venus_streams_join_all(q));
    venus_streams_stop(q);
    venus_streams_destroy(q);
    printf("venus-streams-publish: seed %u, %u workers, %llu jobs, %llu idle checks: passed\n", seed, workers, jobs, checks);
    return 0;
}
