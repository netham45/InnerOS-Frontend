/* A FIFO (ticket) mutex.  virgl_lock serialises every vrend call of every connection; a plain pthread mutex lets whichever waiter the
 * scheduler picks take it next, so a connection that drains a long stream of commands can starve another's single command (the
 * anchor's CREATE_GLOBAL waited 34 s behind a teardown).  Here waiters take it in arrival order.  A try-lock succeeds only when the lock
 * is free and nobody is queued, so a poller cannot overtake a waiter; a timed lock joins the queue like any waiter and gives its place up
 * when the time is out (a ticket nobody will use is skipped at unlock).  Host test: tests/fair-lock.c. */
#ifndef PS5WL_GPUD_FAIR_LOCK_H
#define PS5WL_GPUD_FAIR_LOCK_H
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define GPUD_FAIR_GONE 8        /* a timed lock that finds the table full waits as an untimed one does */

struct gpud_fair_lock {
    pthread_mutex_t m;
    pthread_cond_t c;
    uint64_t next, serving;     /* tickets handed out / the ticket allowed to take the lock */
    bool held;
    pthread_t owner;            /* the holder and since when (CLOCK_MONOTONIC ms), for the watchdog: gpud_fair_owner() */
    uint64_t owner_since_ms;
    uint64_t gone[GPUD_FAIR_GONE];  /* tickets of timed waiters that gave up and are still ahead of `serving`: skipped, never served */
    unsigned ngone;
};
#define GPUD_FAIR_LOCK_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, false, 0, 0, {0}, 0 }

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
        *waiting = (unsigned)(l->next - l->serving - 1 - l->ngone);
    }
    pthread_mutex_unlock(&l->m);
    return held;
}

/* ETIMEDOUT when the lock was not ours within timeout_ms of joining the queue (the place in it is given up), 0 when taken.  The deadline is read off CLOCK_MONOTONIC after
 * every wake, so a wall-clock step cannot stretch it: the condition variable's own timeout is only the wake-up. */
static inline int gpud_fair_timedlock(struct gpud_fair_lock *l, unsigned timeout_ms)
{
    struct timespec mono;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    const int64_t deadline_ns = (int64_t)mono.tv_sec * 1000000000ll + mono.tv_nsec + (int64_t)timeout_ms * 1000000ll;
    pthread_mutex_lock(&l->m);
    const uint64_t ticket = l->next++;
    while (l->held || l->serving != ticket) {
        if (l->ngone == GPUD_FAIR_GONE) {
            pthread_cond_wait(&l->c, &l->m);
            continue;
        }
        clock_gettime(CLOCK_MONOTONIC, &mono);
        const int64_t left_ns = deadline_ns - ((int64_t)mono.tv_sec * 1000000000ll + mono.tv_nsec);
        if (left_ns <= 0) {
            l->gone[l->ngone++] = ticket;
            pthread_mutex_unlock(&l->m);
            return ETIMEDOUT;
        }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        const int64_t ns = (int64_t)until.tv_nsec + left_ns;
        until.tv_sec += (time_t)(ns / 1000000000ll);
        until.tv_nsec = (long)(ns % 1000000000ll);
        pthread_cond_timedwait(&l->c, &l->m, &until);
    }
    l->held = true;
    l->owner = pthread_self();
    l->owner_since_ms = gpud_fair_now_ms();
    pthread_mutex_unlock(&l->m);
    return 0;
}

static inline void gpud_fair_unlock(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    l->held = false;
    l->serving++;
    for (unsigned i = 0; i < l->ngone;) {      /* a place given up is not served: the next live ticket is */
        if (l->gone[i] != l->serving) { i++; continue; }
        l->gone[i] = l->gone[--l->ngone];
        l->serving++;
        i = 0;
    }
    pthread_cond_broadcast(&l->c);
    pthread_mutex_unlock(&l->m);
}
#endif
