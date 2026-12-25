/* The worker threads every Venus context shares (core/venus_workers.c), under the stream scheduler (core/venus_streams.c): 12 contexts with three streams at a time
 * each, as in a game session.  Checked:
 *  - contexts that work one after the other take a few threads, not three each;
 *  - no context waits for another one's work: with every stream of 11 contexts blocked, the 12th still runs three at once;
 *  - a scheduler that stops drops its queue, waits for its own running jobs only, and the last one ends the threads;
 *  - schedulers that come, work and go on 12 threads at once lose no job and no wake-up. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "venus_streams.h"

enum { CONTEXTS = 12, LANES = 3 };

static atomic_int live, peak;
void ps5wl_thread_event(int started, void *func)
{
    (void)func;
    const int now = atomic_fetch_add(&live, started ? 1 : -1) + (started ? 1 : -1);
    int seen = atomic_load(&peak);
    while (now > seen && !atomic_compare_exchange_weak(&peak, &seen, now)) {
    }
}

struct context {
    struct venus_streams *q;
    int owner[LANES];
    atomic_int running, done;
    atomic_bool hold;
};

static void run(void *payload, void *user, unsigned lane, uint64_t seq)
{
    (void)payload; (void)seq;
    struct context *c = user;
    assert(lane < LANES);
    assert(atomic_fetch_add(&c->running, 1) < LANES);
    while (atomic_load(&c->hold)) usleep(200);
    atomic_fetch_sub(&c->running, 1);
    atomic_fetch_add(&c->done, 1);
}

static void open_context(struct context *c)
{
    *c = (struct context){0};
    c->q = venus_streams_create(LANES, NULL, run, c, NULL, NULL, 0);
    assert(c->q);
}

static void submit(struct context *c, unsigned owner)
{
    assert(venus_streams_reserve(c->q, 64));
    assert(venus_streams_submit(c->q, &c->owner[owner], 0));
}

#define SOON(cond) do { for (int i_ = 0; !(cond); i_++) { assert(i_ < 10000 && #cond); usleep(1000); } } while (0)

static void *churn(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg + 1;
    for (int round = 0; round < 200; round++) {
        struct context c;
        open_context(&c);
        const int jobs = rand_r(&seed) % 40;
        for (int i = 0; i < jobs; i++) submit(&c, rand_r(&seed) % LANES);
        if (rand_r(&seed) % 4) {
            assert(venus_streams_join_all(c.q));
            assert(atomic_load(&c.done) == jobs);
        }
        venus_streams_destroy(c.q);
        assert(!atomic_load(&c.running));
    }
    return NULL;
}

int main(void)
{
    static struct context c[CONTEXTS];
    alarm(120);
    for (int i = 0; i < CONTEXTS; i++) open_context(&c[i]);

    for (int round = 0; round < 50; round++)
        for (int i = 0; i < CONTEXTS; i++) {
            for (unsigned o = 0; o < LANES; o++) submit(&c[i], o);
            assert(venus_streams_join_all(c[i].q));
            usleep(1000);                                     /* the join ends before the threads are idle again */
        }
    const int in_turn = atomic_load(&peak);
    printf("venus-workers: %d contexts that work in turn: %d threads\n", CONTEXTS, in_turn);
    assert(in_turn <= 2 * CONTEXTS);   /* about 7; a thread preempted at the end of a visit makes another start */

    for (int i = 0; i < CONTEXTS; i++) {
        atomic_store(&c[i].hold, true);
        for (unsigned o = 0; o < LANES; o++) submit(&c[i], o);
        submit(&c[i], 0);                                     /* behind the first of its owner */
        SOON(atomic_load(&c[i].running) == LANES);
    }
    printf("venus-workers: %d streams of %d contexts blocked at once: %d threads\n", CONTEXTS * LANES, CONTEXTS, atomic_load(&peak));
    assert(atomic_load(&peak) == CONTEXTS * LANES);

    atomic_store(&c[0].hold, false);                          /* it ends while the others stay blocked */
    assert(venus_streams_join_all(c[0].q));
    venus_streams_destroy(c[0].q);
    for (int i = 1; i < CONTEXTS; i++) {
        const int before = atomic_load(&c[i].done);
        atomic_store(&c[i].hold, false);
        venus_streams_destroy(c[i].q);
        const int ran = atomic_load(&c[i].done) - before;
        assert(ran >= LANES && ran <= LANES + 1);
    }
    SOON(!atomic_load(&live));

    pthread_t t[CONTEXTS];
    for (uintptr_t i = 0; i < CONTEXTS; i++) assert(!pthread_create(&t[i], NULL, churn, (void *)i));
    for (int i = 0; i < CONTEXTS; i++) assert(!pthread_join(t[i], NULL));
    SOON(!atomic_load(&live));
    puts("venus-workers: shared threads, isolation, stop and churn passed");
    return 0;
}
