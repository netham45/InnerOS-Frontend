/* Host test of vtest/gpud_fair_lock.h: mutual exclusion, arrival-order hand-over, try-lock never overtaking a waiter, timed waiters leaving the queue cleanly, and (bench) what the hand-over
 * saves against the ticket lock with a broadcast that it replaced.
 * cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -Igpu-server/vtest -o build/fair-lock gpu-server/tests/fair-lock.c && build/fair-lock [bench] */
#include "gpud_fair_lock.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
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

static void wait_queued(unsigned n)        /* until n threads sit in the queue behind the holder */
{
    while (gpud_fair_queued(&lock) != n)
        usleep(200);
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
    assert(!lock.held && !lock.head && !lock.tail && lock.waiting == 0);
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

/* The lock this one replaced (a ticket lock whose unlock broadcasts), for the benchmark only. */
struct old_lock { pthread_mutex_t m; pthread_cond_t c; uint64_t next, serving; bool held; };
static void old_lock_acquire(struct old_lock *l)
{
    pthread_mutex_lock(&l->m);
    const uint64_t ticket = l->next++;
    while (l->held || l->serving != ticket) pthread_cond_wait(&l->c, &l->m);
    l->held = true;
    pthread_mutex_unlock(&l->m);
}
static void old_lock_release(struct old_lock *l)
{
    pthread_mutex_lock(&l->m);
    l->held = false;
    l->serving++;
    pthread_cond_broadcast(&l->c);
    pthread_mutex_unlock(&l->m);
}

static struct old_lock oldl = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, false };
static struct gpud_fair_lock newl = GPUD_FAIR_LOCK_INIT;
static volatile unsigned long shared_work;
static int bench_old;
#define BENCH_ITERS 20000
static void *bench_thread(void *arg)
{
    (void)arg;
    for (int i = 0; i < BENCH_ITERS; i++) {
        if (bench_old) old_lock_acquire(&oldl); else gpud_fair_lock(&newl);
        for (volatile int k = 0; k < 200; k++) shared_work++;      /* a short section: about a microsecond */
        if (bench_old) old_lock_release(&oldl); else gpud_fair_unlock(&newl);
    }
    return NULL;
}

static void bench(const char *name, int old, int threads)
{
    bench_old = old;
    struct rusage r0, r1;
    getrusage(RUSAGE_SELF, &r0);
    const int64_t t0 = mono_ms();
    pthread_t t[16];
    for (int i = 0; i < threads; i++) pthread_create(&t[i], NULL, bench_thread, NULL);
    for (int i = 0; i < threads; i++) pthread_join(t[i], NULL);
    const int64_t ms = mono_ms() - t0;
    getrusage(RUSAGE_SELF, &r1);
    printf("bench %-22s %2d threads x %d sections: %5lld ms, %7ld voluntary + %7ld involuntary context switches\n", name, threads, BENCH_ITERS, (long long)ms,
           r1.ru_nvcsw - r0.ru_nvcsw, r1.ru_nivcsw - r0.ru_nivcsw);
}

int main(int argc, char **argv)
{
    /* 1. waiters that queue one after another are served in that order, whatever the scheduler would pick */
    gpud_fair_lock(&lock);
    pthread_t t[8];
    for (int i = 0; i < 8; i++) {
        pthread_create(&t[i], NULL, waiter, (void *)(intptr_t)i);
        wait_queued((unsigned)i + 1);       /* wait until thread i is queued */
    }
    /* 2. a try-lock fails while the lock is held and the queue is not empty */
    assert(gpud_fair_trylock(&lock) == EBUSY);
    gpud_fair_unlock(&lock);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    for (int i = 0; i < 8; i++) assert(order[i] == i);
    expect_idle();
    puts("arrival order: 8 queued waiters served 0..7; try-lock refuses while the lock is held and others queue");

    /* 3. mutual exclusion under contention */
    pthread_t w[6];
    for (int i = 0; i < 6; i++) pthread_create(&w[i], NULL, incr, NULL);
    for (int i = 0; i < 6; i++) pthread_join(w[i], NULL);
    assert(counter == 6u * 2000u);
    assert(gpud_fair_trylock(&lock) == 0);
    gpud_fair_unlock(&lock);
    expect_idle();
    puts("mutual exclusion: 6 threads x 2000 increments exact");

    /* 4. a timed waiter that gives up leaves the queue intact: the waiters before and after it are served in order */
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
    assert(gpud_fair_queued(&lock) == 1);      /* it left the queue: only the first waiter is in it */
    pthread_create(&c, NULL, waiter, (void *)(intptr_t)3);
    wait_queued(2);
    assert(gpud_fair_trylock(&lock) == EBUSY);
    gpud_fair_unlock(&lock);
    pthread_join(a, NULL);
    pthread_join(c, NULL);
    assert(norder == 2 && order[0] == 1 && order[1] == 3);
    expect_idle();
    puts("timed lock: gave up after its time (30 ms) and left the queue, the waiters before and after it served in order");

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

    /* 6. any number of timed waiters can give up: the queue is a list, not a table */
    norder = 0;
    gpud_fair_lock(&lock);
    pthread_t gt[40];
    struct timed_arg g[40];
    for (int i = 0; i < 40; i++) {
        g[i] = (struct timed_arg){ .ms = 5, .id = 100 + i };
        pthread_create(&gt[i], NULL, timed_waiter, &g[i]);
    }
    for (int i = 0; i < 40; i++) {
        pthread_join(gt[i], NULL);
        assert(g[i].rc == ETIMEDOUT);
    }
    assert(gpud_fair_queued(&lock) == 0);
    struct timed_arg tf = { .ms = 5000, .id = 9 };
    pthread_t f;
    pthread_create(&f, NULL, timed_waiter, &tf);
    wait_queued(1);
    gpud_fair_unlock(&lock);
    pthread_join(f, NULL);
    assert(tf.rc == 0 && norder == 1 && order[0] == 9);
    expect_idle();
    puts("timed lock: 40 waiters gave up one after another, the queue is empty and the next waiter is served");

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

    /* 8. the holder's identity and the queue length are what the watchdog reads */
    gpud_fair_lock(&lock);
    pthread_t me, who;
    uint64_t since;
    unsigned waiting;
    me = pthread_self();
    pthread_t q1;
    pthread_create(&q1, NULL, waiter, (void *)(intptr_t)7);
    wait_queued(1);
    assert(gpud_fair_owner(&lock, &who, &since, &waiting) && pthread_equal(who, me) && waiting == 1);
    gpud_fair_unlock(&lock);
    pthread_join(q1, NULL);
    assert(!gpud_fair_owner(&lock, &who, &since, &waiting));
    puts("owner: holder and queue length as the watchdog reads them");

    if (argc > 1 && !strcmp(argv[1], "bench")) {
        for (int n = 2; n <= 12; n += 5) {
            bench("ticket + broadcast", 1, n);
            bench("hand-over (this)", 0, n);
        }
    }
    puts("FAIR_LOCK PASS");
    return 0;
}
