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
    puts("FAIR_LOCK PASS");
    return 0;
}
