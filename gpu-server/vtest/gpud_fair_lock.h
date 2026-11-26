/* A FIFO (ticket) mutex.  virgl_lock serialises every vrend call of every connection; a plain pthread mutex lets whichever waiter the
 * scheduler picks take it next, so a connection that drains a long stream of commands can starve another's single command (the
 * anchor's CREATE_GLOBAL waited 34 s behind a teardown).  Here waiters take it in arrival order.  A try-lock succeeds only when the lock
 * is free and nobody is queued, so a poller cannot overtake a waiter.  Host test: tests/fair-lock.c. */
#ifndef PS5WL_GPUD_FAIR_LOCK_H
#define PS5WL_GPUD_FAIR_LOCK_H
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct gpud_fair_lock {
    pthread_mutex_t m;
    pthread_cond_t c;
    uint64_t next, serving;     /* tickets handed out / the ticket allowed to take the lock */
    bool held;
    pthread_t owner;            /* the holder and since when (CLOCK_MONOTONIC ms), for the watchdog: gpud_fair_owner() */
    uint64_t owner_since_ms;
};
#define GPUD_FAIR_LOCK_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, false, 0, 0 }

static inline uint64_t gpud_fair_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static inline void gpud_fair_lock(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    const uint64_t ticket = l->next++;
    while (l->held || l->serving != ticket)
        pthread_cond_wait(&l->c, &l->m);
    l->held = true;
    l->owner = pthread_self();
    l->owner_since_ms = gpud_fair_now_ms();
    pthread_mutex_unlock(&l->m);
}

/* 0 when taken, EBUSY when held or when anyone is queued. */
static inline int gpud_fair_trylock(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    int rc = EBUSY;
    if (!l->held && l->next == l->serving) {
        l->next++;
        l->held = true;
        l->owner = pthread_self();
        l->owner_since_ms = gpud_fair_now_ms();
        rc = 0;
    }
    pthread_mutex_unlock(&l->m);
    return rc;
}

/* The holder, since when, and how many threads wait behind it.  False when the lock is free. */
static inline bool gpud_fair_owner(struct gpud_fair_lock *l, pthread_t *owner, uint64_t *since_ms, unsigned *waiting)
{
    pthread_mutex_lock(&l->m);
    const bool held = l->held;
    if (held) {
        *owner = l->owner;
        *since_ms = l->owner_since_ms;
        *waiting = (unsigned)(l->next - l->serving - 1);
    }
    pthread_mutex_unlock(&l->m);
    return held;
}

static inline void gpud_fair_unlock(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    l->held = false;
    l->serving++;
    pthread_cond_broadcast(&l->c);
    pthread_mutex_unlock(&l->m);
}
#endif
