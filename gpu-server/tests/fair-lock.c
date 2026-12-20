/* Host test of vtest/gpud_fair_lock.h: mutual exclusion, arrival-order hand-over, try-lock never overtaking a waiter.
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -Igpu-server/vtest -o build/fair-lock gpu-server/tests/fair-lock.c && build/fair-lock */
#include "gpud_fair_lock.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static struct gpud_fair_lock lock = GPUD_FAIR_LOCK_INIT;
static int order[16], norder;

static void *waiter(void *arg)
{
    int id = (int)(intptr_t)arg;
    gpud_fair_lock(&lock);
    order[norder++] = id;
    gpud_fair_unlock(&lock);
    return NULL;
}

static unsigned long counter;
static void *incr(void *arg)
{
    (void)arg;
    for (int i = 0; i < 2000; i++) {
        gpud_fair_lock(&lock);
        counter++;
        gpud_fair_unlock(&lock);
    }
    return NULL;
}

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void wait_queued(uint64_t n)        /* until n tickets sit behind the holder, those given up included */
{
    for (;;) {
        pthread_mutex_lock(&lock.m);
        const uint64_t q = lock.next - lock.serving - 1;
        pthread_mutex_unlock(&lock.m);
        if (q == n) return;
        usleep(200);
    }
}

struct timed_arg { unsigned ms; int id, rc; volatile int done; };
static void *timed_waiter(void *p)
{
    struct timed_arg *a = p;
    a->rc = gpud_fair_timedlock(&lock, a->ms);
    if (!a->rc) {
        order[norder++] = a->id;
        gpud_fair_unlock(&lock);
    }
    a->done = 1;
    return NULL;
}

static void expect_idle(void)
{
    pthread_mutex_lock(&lock.m);
    assert(!lock.held && lock.next == lock.serving && lock.ngone == 0);
    pthread_mutex_unlock(&lock.m);
}

static unsigned long stress_count, stress_timeouts;
static void *stress(void *arg)
{
    const int mode = (int)(intptr_t)arg;   /* 0: untimed; 1: timedlock(0): a try-lock that joins the queue; 2: timedlock(1 ms) */
    unsigned long got = 0, lost = 0;
    for (int i = 0; i < 3000; i++) {
        if (mode == 0) gpud_fair_lock(&lock);
        else if (gpud_fair_timedlock(&lock, mode == 1 ? 0 : 1)) { lost++; continue; }
        stress_count++;
        got++;
        if ((i & 63) == 0) usleep(50);
        gpud_fair_unlock(&lock);
    }
    pthread_mutex_lock(&lock.m);
    stress_timeouts += lost;
    pthread_mutex_unlock(&lock.m);
    return (void *)(uintptr_t)got;
}

int main(void)
{
    /* 1. waiters that queue one after another are served in that order, whatever the scheduler would pick */
    gpud_fair_lock(&lock);
    pthread_t t[8];
    for (int i = 0; i < 8; i++) {
        pthread_create(&t[i], NULL, waiter, (void *)(intptr_t)i);
        for (;;) {                         /* wait until thread i has taken its ticket (queued) */
            pthread_mutex_lock(&lock.m);
            uint64_t queued = lock.next - lock.serving - 1;
            pthread_mutex_unlock(&lock.m);
            if (queued == (uint64_t)i + 1) break;
            usleep(200);
        }
    }
    /* 2. a try-lock fails while the lock is held and the queue is not empty */
    assert(gpud_fair_trylock(&lock) == EBUSY);
    gpud_fair_unlock(&lock);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    for (int i = 0; i < 8; i++) assert(order[i] == i);
    puts("arrival order: 8 queued waiters served 0..7; try-lock refuses while the lock is held and others queue");

    /* 3. mutual exclusion under contention */
    pthread_t w[6];
    for (int i = 0; i < 6; i++) pthread_create(&w[i], NULL, incr, NULL);
    for (int i = 0; i < 6; i++) pthread_join(w[i], NULL);
    assert(counter == 6u * 2000u);
    assert(gpud_fair_trylock(&lock) == 0);
    gpud_fair_unlock(&lock);
    puts("mutual exclusion: 6 threads x 2000 increments exact");

    /* 4. a timed waiter that gives up leaves the queue intact: the waiters before and after it are served in order, nobody waits for its ticket */
    norder = 0;
    gpud_fair_lock(&lock);
    pthread_t a, b, c;
    pthread_create(&a, NULL, waiter, (void *)(intptr_t)1);
    wait_queued(1);
    struct timed_arg tb = { .ms = 30, .id = 2 };
    const int64_t t0 = mono_ms();
    pthread_create(&b, NULL, timed_waiter, &tb);
    wait_queued(2);
    pthread_join(b, NULL);
    const int64_t waited = mono_ms() - t0;
    assert(tb.rc == ETIMEDOUT && waited >= 25 && waited < 2000);
    pthread_create(&c, NULL, waiter, (void *)(intptr_t)3);
    wait_queued(3);
    pthread_mutex_lock(&lock.m);
    assert(lock.ngone == 1);
    pthread_mutex_unlock(&lock.m);
    assert(gpud_fair_trylock(&lock) == EBUSY);
    gpud_fair_unlock(&lock);
    pthread_join(a, NULL);
    pthread_join(c, NULL);
    assert(norder == 2 && order[0] == 1 && order[1] == 3);
    expect_idle();
    puts("timed lock: gave up after its time (30 ms), the waiters before and after it served in order, its ticket skipped");

    /* 5. a timed waiter the holder lets go of in time gets the lock */
    norder = 0;
    gpud_fair_lock(&lock);
    struct timed_arg ta = { .ms = 5000, .id = 5 };
    pthread_t d;
    pthread_create(&d, NULL, timed_waiter, &ta);
    wait_queued(1);
    usleep(20000);
    gpud_fair_unlock(&lock);
    pthread_join(d, NULL);
    assert(ta.rc == 0 && norder == 1 && order[0] == 5);
    expect_idle();
    puts("timed lock: taken when the holder lets go inside the time");

    /* 6. with GPUD_FAIR_GONE places given up still ahead of the holder, the next timed lock waits as an untimed one (the table is full) and is served in turn */
    norder = 0;
    gpud_fair_lock(&lock);
    for (int i = 0; i < GPUD_FAIR_GONE; i++) {
        struct timed_arg g = { .ms = 5, .id = 100 + i };
        pthread_t gt;
        pthread_create(&gt, NULL, timed_waiter, &g);
        pthread_join(gt, NULL);
        assert(g.rc == ETIMEDOUT);
    }
    pthread_mutex_lock(&lock.m);
    assert(lock.ngone == GPUD_FAIR_GONE);
    pthread_mutex_unlock(&lock.m);
    struct timed_arg tf = { .ms = 5, .id = 9 };
    pthread_t f;
    pthread_create(&f, NULL, timed_waiter, &tf);
    wait_queued(GPUD_FAIR_GONE + 1);
    usleep(100000);
    assert(!tf.done);                      /* well past its 5 ms: it does not give up with the table full */
    gpud_fair_unlock(&lock);
    pthread_join(f, NULL);
    assert(tf.rc == 0 && norder == 1 && order[0] == 9);
    expect_idle();
    puts("timed lock: with the table of given-up places full the waiter is served in turn instead of giving up");

    /* 7. mutual exclusion and a clean queue with untimed, zero-time and 1 ms timed lockers mixed */
    pthread_t s[6];
    for (int i = 0; i < 6; i++) pthread_create(&s[i], NULL, stress, (void *)(intptr_t)(i % 3));
    unsigned long got_sum = 0;
    for (int i = 0; i < 6; i++) {
        void *got;
        pthread_join(s[i], &got);
        got_sum += (unsigned long)(uintptr_t)got;
    }
    assert(stress_count == got_sum && got_sum + stress_timeouts == 6ul * 3000ul);
    expect_idle();
    printf("timed lock stress: %lu entries, %lu timed lockers gave up, exclusion exact, queue empty afterwards\n", got_sum, stress_timeouts);
    puts("FAIR_LOCK PASS");
    return 0;
}
