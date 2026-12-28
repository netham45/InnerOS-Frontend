/* A FIFO hand-over mutex.  virgl_lock serialises the short sections of gpud's renderer registry (the stream's preamble and epilogue, a resource's publication, the context table, the
 * retire bookkeeping); a plain pthread mutex lets whichever waiter the scheduler picks take it next, so a connection that drains a long stream of commands can starve another's single
 * command (the anchor's CREATE_GLOBAL waited 34 s behind a teardown).  Here waiters take it in arrival order, and the holder hands the lock over to the first of them: ownership passes with
 * `held` still set (nobody can overtake the queue), and only that waiter is woken, on a condition variable of its own (the ticket version woke every waiter at each unlock to let them look at
 * their ticket: 111 M acquisitions of one session's log, with 3 or 4 threads queued at the busiest moments).  A try-lock succeeds only when the lock is free, which with a hand-over means
 * nobody is queued, so a poller cannot overtake a waiter; a timed lock joins the queue like any waiter and leaves it when its time is out.  Host test: tests/fair-lock.c. */
#ifndef PS5WL_GPUD_FAIR_LOCK_H
#define PS5WL_GPUD_FAIR_LOCK_H
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* One per thread, reused for every wait (the condition variable is made once). */
struct gpud_fair_waiter {
    struct gpud_fair_waiter *next, *prev;
    pthread_cond_t c;
    bool granted;       /* the holder handed the lock over to this waiter */
    bool ready;         /* the condition variable exists */
};

struct gpud_fair_lock {
    pthread_mutex_t m;          /* guards everything below; never held across a critical section, nor around an allocation (malloc asks gpud_fair_mine) */
    bool held;
    struct gpud_fair_waiter *head, *tail;   /* the queue, oldest first */
    unsigned waiting;
    _Atomic(pthread_t) owner;   /* the holder, 0 between two of them, and since when (CLOCK_MONOTONIC ms): gpud_fair_owner(), gpud_fair_mine() */
    uint64_t owner_since_ms;
};
#define GPUD_FAIR_LOCK_INIT { PTHREAD_MUTEX_INITIALIZER, false, NULL, NULL, 0, 0, 0 }

static inline uint64_t gpud_fair_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static inline struct gpud_fair_waiter *gpud_fair_my_waiter(void)
{
    static _Thread_local struct gpud_fair_waiter w;
    if (!w.ready) {
        pthread_cond_init(&w.c, NULL);
        w.ready = true;
    }
    return &w;
}

static inline void gpud_fair_take_locked(struct gpud_fair_lock *l)
{
    l->held = true;
    atomic_store_explicit(&l->owner, pthread_self(), memory_order_relaxed);
    l->owner_since_ms = gpud_fair_now_ms();
}

static inline void gpud_fair_enqueue_locked(struct gpud_fair_lock *l, struct gpud_fair_waiter *w)
{
    w->granted = false;
    w->next = NULL;
    w->prev = l->tail;
    if (l->tail) l->tail->next = w;
    else l->head = w;
    l->tail = w;
    l->waiting++;
}

static inline void gpud_fair_dequeue_locked(struct gpud_fair_lock *l, struct gpud_fair_waiter *w)
{
    if (w->prev) w->prev->next = w->next;
    else l->head = w->next;
    if (w->next) w->next->prev = w->prev;
    else l->tail = w->prev;
    w->next = w->prev = NULL;
    l->waiting--;
}

static inline void gpud_fair_lock(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    if (l->held) {
        pthread_mutex_unlock(&l->m);
        struct gpud_fair_waiter *w = gpud_fair_my_waiter();     /* a thread's first allocates: its thread-local storage */
        pthread_mutex_lock(&l->m);
        if (l->held) {
            gpud_fair_enqueue_locked(l, w);
            while (!w->granted)
                pthread_cond_wait(&w->c, &l->m);
        }
    }
    gpud_fair_take_locked(l);       /* `held` was left set by a hand-over */
    pthread_mutex_unlock(&l->m);
}

/* 0 when taken, EBUSY when held (which includes: when anyone is queued). */
static inline int gpud_fair_trylock(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    int rc = EBUSY;
    if (!l->held) {
        gpud_fair_take_locked(l);
        rc = 0;
    }
    pthread_mutex_unlock(&l->m);
    return rc;
}

/* The holder, since when, and how many threads wait behind it.  False when the lock is free. */
static inline bool gpud_fair_owner(struct gpud_fair_lock *l, pthread_t *owner, uint64_t *since_ms, unsigned *waiting)
{
    pthread_mutex_lock(&l->m);
    const pthread_t holder = atomic_load_explicit(&l->owner, memory_order_relaxed);
    const bool held = l->held && holder;
    if (held) {
        *owner = holder;
        *since_ms = l->owner_since_ms;
        *waiting = l->waiting;
    }
    pthread_mutex_unlock(&l->m);
    return held;
}

/* Whether this thread holds the lock.  Takes no lock: only a thread itself writes its own name there. */
static inline bool gpud_fair_mine(struct gpud_fair_lock *l)
{
    return pthread_equal(atomic_load_explicit(&l->owner, memory_order_relaxed), pthread_self());
}

/* How many threads are queued (host test). */
static inline unsigned gpud_fair_queued(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    const unsigned n = l->waiting;
    pthread_mutex_unlock(&l->m);
    return n;
}

/* ETIMEDOUT when the lock was not ours within timeout_ms of joining the queue (the place in it is given up), 0 when taken.  The deadline is read off CLOCK_MONOTONIC after
 * every wake, so a wall-clock step cannot stretch it: the condition variable's own timeout is only the wake-up. */
static inline int gpud_fair_timedlock(struct gpud_fair_lock *l, unsigned timeout_ms)
{
    struct timespec mono;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    const int64_t deadline_ns = (int64_t)mono.tv_sec * 1000000000ll + mono.tv_nsec + (int64_t)timeout_ms * 1000000ll;
    pthread_mutex_lock(&l->m);
    if (!l->held) {
        gpud_fair_take_locked(l);
        pthread_mutex_unlock(&l->m);
        return 0;
    }
    pthread_mutex_unlock(&l->m);
    struct gpud_fair_waiter *w = gpud_fair_my_waiter();     /* as in gpud_fair_lock */
    pthread_mutex_lock(&l->m);
    if (!l->held) {
        gpud_fair_take_locked(l);
        pthread_mutex_unlock(&l->m);
        return 0;
    }
    gpud_fair_enqueue_locked(l, w);
    while (!w->granted) {
        clock_gettime(CLOCK_MONOTONIC, &mono);
        const int64_t left_ns = deadline_ns - ((int64_t)mono.tv_sec * 1000000000ll + mono.tv_nsec);
        if (left_ns <= 0) {
            gpud_fair_dequeue_locked(l, w);     /* not granted under the mutex: still in the queue */
            pthread_mutex_unlock(&l->m);
            return ETIMEDOUT;
        }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        const int64_t ns = (int64_t)until.tv_nsec + left_ns;
        until.tv_sec += (time_t)(ns / 1000000000ll);
        until.tv_nsec = (long)(ns % 1000000000ll);
        pthread_cond_timedwait(&w->c, &l->m, &until);
    }
    gpud_fair_take_locked(l);
    pthread_mutex_unlock(&l->m);
    return 0;
}

static inline void gpud_fair_unlock(struct gpud_fair_lock *l)
{
    pthread_mutex_lock(&l->m);
    struct gpud_fair_waiter *w = l->head;
    atomic_store_explicit(&l->owner, (pthread_t)0, memory_order_relaxed);
    if (w) {
        gpud_fair_dequeue_locked(l, w);
        w->granted = true;              /* `held` stays set: the first waiter owns the lock from here */
        pthread_cond_signal(&w->c);
    } else {
        l->held = false;
    }
    pthread_mutex_unlock(&l->m);
}
#endif
