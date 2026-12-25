#include "venus_workers.h"

#include <stdint.h>
#include <time.h>

#include "ps5wl_fpmode.h"

/* gpud_threads.c: pooled stacks and the thread counts.  common/census: whose work a thread does.  Absent in the tests that link this file alone. */
extern int ps5wl_thread_create(pthread_t *thread, void *(*entry)(void *), void *arg) __attribute__((weak));
extern int ps5wl_thread_adopt(pthread_t thread) __attribute__((weak));
extern void ps5wl_thread_event(int started, void *func) __attribute__((weak));
extern void ps5wl_census_thread_set(unsigned owner, unsigned role) __attribute__((weak));
extern unsigned ps5wl_census_thread_owner(void) __attribute__((weak));

static void *worker_main(void *arg);

/* The caller counted the thread in w->threads. */
static bool thread_begin(struct venus_workers *w)
{
    pthread_t thread;
    if (ps5wl_thread_create ? ps5wl_thread_create(&thread, worker_main, w) : pthread_create(&thread, NULL, worker_main, w)) {
        pthread_mutex_lock(&w->lock);
        w->threads--;
        pthread_cond_broadcast(&w->left);
        pthread_mutex_unlock(&w->lock);
        return false;
    }
    if (ps5wl_thread_adopt) ps5wl_thread_adopt(thread);
    else pthread_detach(thread);
    return true;
}

/* The caller holds the lock.  True: a thread was counted that the caller must start once it has let go of it. */
static bool spare_wanted(struct venus_workers *w)
{
    if (w->idle || w->threads >= w->limit) return false;
    w->threads++;
    return true;
}

static void ready_push(struct venus_workers *w, struct venus_source *s)
{
    if (!w->ready) w->ready_tail = &w->ready;
    s->next = NULL;
    *w->ready_tail = s;
    w->ready_tail = &s->next;
}

/* The oldest source that is due, for one visit; it goes behind the others when more visits are due. */
static struct venus_source *ready_take(struct venus_workers *w)
{
    struct venus_source *s = w->ready;
    if (!s) return NULL;
    w->ready = s->next;
    if (--s->visits_due) ready_push(w, s);
    s->visitors++;
    return s;
}

/* The caller holds the lock.  False when this thread should end. */
static bool idle_wait(struct venus_workers *w)
{
    if (w->threads > w->limit) return false;
    int rc = 0;
    if (w->idle++) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += VENUS_WORKERS_LINGER_S;
        rc = pthread_cond_timedwait(&w->work, &w->lock, &until);
    } else {
        pthread_cond_wait(&w->work, &w->lock);
    }
    w->idle--;
    return !(rc && w->idle && !w->ready);
}

static void *worker_main(void *arg)
{
    struct venus_workers *w = arg;
    unsigned owner = 0;
    ps5wl_fp_mode_default();
    if (ps5wl_thread_event) ps5wl_thread_event(1, (void *)(uintptr_t)worker_main);
    if (w->thread_start) w->thread_start();
    pthread_mutex_lock(&w->lock);
    for (;;) {
        struct venus_source *s = ready_take(w);
        if (!s) {
            if (idle_wait(w)) continue;
            w->threads--;   /* with the decision, under one lock: an add that follows sees that a thread is missing */
            pthread_cond_broadcast(&w->left);
            break;
        }
        const bool spare = spare_wanted(w);
        const unsigned works_for = s->owner;
        pthread_mutex_unlock(&w->lock);
        if (spare) (void)thread_begin(w);
        if (works_for != owner && ps5wl_census_thread_set) ps5wl_census_thread_set(works_for, 0);
        owner = works_for;
        s->serve(s);
        pthread_mutex_lock(&w->lock);
        if (!--s->visitors && s->closing) pthread_cond_broadcast(&w->left);
    }
    pthread_mutex_unlock(&w->lock);
    if (ps5wl_thread_event) ps5wl_thread_event(0, (void *)(uintptr_t)worker_main);
    return NULL;
}

bool venus_workers_add(struct venus_workers *w, struct venus_source *s, unsigned limit)
{
    pthread_mutex_lock(&w->lock);
    s->limit = limit;
    s->owner = ps5wl_census_thread_owner ? ps5wl_census_thread_owner() : 0;
    w->limit += limit;
    const bool spare = spare_wanted(w);
    pthread_mutex_unlock(&w->lock);
    if (!spare || thread_begin(w)) return true;
    pthread_mutex_lock(&w->lock);
    const bool served = w->threads != 0;
    if (!served) w->limit -= limit;
    pthread_mutex_unlock(&w->lock);
    return served;
}

void venus_workers_wake(struct venus_workers *w, struct venus_source *s)
{
    pthread_mutex_lock(&w->lock);
    if (!s->closing && s->visits_due < s->limit) {
        if (!s->visits_due++) ready_push(w, s);
        pthread_cond_signal(&w->work);
    }
    pthread_mutex_unlock(&w->lock);
}

void venus_workers_remove(struct venus_workers *w, struct venus_source *s)
{
    pthread_mutex_lock(&w->lock);
    s->closing = true;
    if (s->visits_due) {
        struct venus_source **at = &w->ready;
        while (*at != s) at = &(*at)->next;
        *at = s->next;
        if (!s->next) w->ready_tail = at;
        s->visits_due = 0;
    }
    while (s->visitors) pthread_cond_wait(&w->left, &w->lock);
    w->limit -= s->limit;
    if (!w->limit) pthread_cond_broadcast(&w->work);
    while (!w->limit && w->threads) pthread_cond_wait(&w->left, &w->lock);
    pthread_mutex_unlock(&w->lock);
}
