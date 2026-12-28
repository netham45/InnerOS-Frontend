/* Nothing allocates with a fair lock's mutex held.  On the console thread-local storage is emulated: a thread's first use of it calls malloc, and our malloc asks who
 * holds the renderer's lock when memory is short.  Not every compiler has that storage, so here a thread's first use of its waiter, which sets up its condition
 * variable, stands for the allocation: it has to find the mutex free. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
static void allocates(void);
#define pthread_cond_init(c, a) (allocates(), pthread_cond_init(c, a))
#include "gpud_fair_lock.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)

static struct gpud_fair_lock lock = GPUD_FAIR_LOCK_INIT;
static atomic_uint seen, held;

static void allocates(void)
{
    atomic_fetch_add(&seen, 1);
    if (gpud_fair_mine(&lock) || pthread_mutex_trylock(&lock.m)) atomic_fetch_add(&held, 1);
    else pthread_mutex_unlock(&lock.m);
}

static void *enter(void *timed)
{
    if (timed) CHECK(gpud_fair_timedlock(&lock, 5000) == 0);
    else gpud_fair_lock(&lock);
    CHECK(gpud_fair_mine(&lock));
    gpud_fair_unlock(&lock);
    CHECK(!gpud_fair_mine(&lock));
    return NULL;
}

int main(void)
{
    alarm(20);
    for (int timed = 0; timed < 2; timed++) {
        atomic_store(&seen, 0);
        gpud_fair_lock(&lock);
        CHECK(gpud_fair_mine(&lock));
        pthread_t thread;
        CHECK(!pthread_create(&thread, NULL, enter, timed ? &lock : NULL));
        while (!gpud_fair_queued(&lock)) usleep(1000);
        gpud_fair_unlock(&lock);
        CHECK(!gpud_fair_mine(&lock));        /* handed over: not this thread's any more */
        pthread_join(thread, NULL);
        CHECK(atomic_load(&seen) && !atomic_load(&held));
    }
    puts("fair-lock-alloc ok");
    return 0;
}
