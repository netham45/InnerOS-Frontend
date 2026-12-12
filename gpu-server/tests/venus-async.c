#define _DEFAULT_SOURCE
#include "venus_async.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

struct gate_job {
    atomic_bool *gate;       /* the job runs until this is cleared */
    atomic_bool *flag;       /* cleared as the job's last access to its object */
    atomic_int *running;
    atomic_int *order;       /* next start sequence number */
    atomic_int start_seq;
};

static void gated(void *data)
{
    struct gate_job *job = data;
    atomic_store(&job->start_seq, atomic_fetch_add(job->order, 1));
    atomic_fetch_add(job->running, 1);
    while (atomic_load(job->gate))
        usleep(500);
    atomic_fetch_sub(job->running, 1);
    if (job->flag)
        atomic_store(job->flag, false);
}

static atomic_bool waiter_done;
static void *flag_waiter(void *arg)
{
    venus_async_wait_flag(arg);
    atomic_store(&waiter_done, true);
    return NULL;
}

static void wait_until(atomic_int *value, int want)
{
    for (int i = 0; i < 4000 && atomic_load(value) != want; i++)
        usleep(500);
    CHECK(atomic_load(value) == want);
}

int main(void)
{
    struct venus_async_group a, b;
    venus_async_group_init(&a);
    venus_async_group_init(&b);

    /* A consumer of a pending object waits for the job that clears the flag. */
    atomic_bool gate = true, pending = true;
    atomic_int running = 0, order = 0;
    struct gate_job first = { &gate, &pending, &running, &order, -1 };
    CHECK(venus_async_submit(&a, gated, &first));
    wait_until(&running, 1);
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, flag_waiter, &pending));
    usleep(50000);
    CHECK(!atomic_load(&waiter_done));
    atomic_store(&gate, false);
    CHECK(!pthread_join(t, NULL));
    CHECK(atomic_load(&waiter_done));

    /* A flag that is not set never blocks; an idle group returns at once. */
    atomic_bool clear = false;
    venus_async_wait_flag(&clear);
    venus_async_wait_idle(&a);
    CHECK(!atomic_load(&a.pending) && !a.running);

    /* Saturate the workers with group a, then queue the backlog. */
    atomic_bool hold[4] = { true, true, true, true };
    struct gate_job blockers[4];
    atomic_store(&running, 0);
    for (int i = 0; i < 4; i++) {
        blockers[i] = (struct gate_job){ &hold[i], NULL, &running, &order, -1 };
        CHECK(venus_async_submit(&a, gated, &blockers[i]));
    }
    wait_until(&running, 4);

    /* One more from a, one from b: when a worker frees up, b goes first even though it
     * queued later, because a already has the most jobs running. */
    atomic_bool release_rest = true;
    struct gate_job queued_a = { &release_rest, NULL, &running, &order, -1 };
    struct gate_job queued_b = { &release_rest, NULL, &running, &order, -1 };
    CHECK(venus_async_submit(&a, gated, &queued_a));
    CHECK(venus_async_submit(&b, gated, &queued_b));

    /* The backlog is bounded: the caller does the work itself once it is full. */
    struct gate_job filler[64];
    int accepted = 0;
    for (int i = 0; i < 64; i++) {
        filler[i] = (struct gate_job){ &release_rest, NULL, &running, &order, -1 };
        if (!venus_async_submit(&a, gated, &filler[i]))
            break;
        accepted++;
    }
    CHECK(accepted == 62); /* 64 slots, two already used */
    struct gate_job overflow = { &release_rest, NULL, &running, &order, -1 };
    CHECK(!venus_async_submit(&a, gated, &overflow));

    /* Free exactly one worker: the job it takes next is b's, not a's. */
    const int before = atomic_load(&order);
    atomic_store(&hold[0], false);
    for (int i = 0; i < 4000 && atomic_load(&queued_b.start_seq) < 0; i++)
        usleep(500);
    CHECK(atomic_load(&queued_b.start_seq) >= 0);
    CHECK(atomic_load(&queued_a.start_seq) < 0);
    for (int i = 1; i < 4; i++)
        atomic_store(&hold[i], false);
    atomic_store(&release_rest, false);
    venus_async_wait_idle(&a);
    venus_async_wait_idle(&b);
    CHECK(atomic_load(&order) == before + 2 + accepted);
    CHECK(atomic_load(&queued_b.start_seq) < atomic_load(&queued_a.start_seq));
    CHECK(!atomic_load(&a.pending) && !atomic_load(&b.pending) && !a.running && !b.running);
    puts("ok");
    return 0;
}
