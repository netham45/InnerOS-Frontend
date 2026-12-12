#include "venus_async.h"

#include <pthread.h>
#include <stdlib.h>

/* Compiles are CPU heavy and the console shares its cores with the guest:
 * a few workers, a bounded backlog, and the caller's own thread as overflow. */
enum { WORKERS = 4, BACKLOG = 64 };

struct item {
    struct item *next;
    struct venus_async_group *group;
    venus_async_fn run;
    void *job;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t progress = PTHREAD_COND_INITIALIZER;
static struct item *head, *tail;
static unsigned queued, started, idle;

/* Lock held, queue not empty. Prefer the group with the fewest jobs running so one
 * context's burst of compiles cannot keep the others waiting; FIFO within a tie. */
static struct item *take(void)
{
    struct item *best = head, *best_prev = NULL, *prev = NULL;
    unsigned best_running = best->group ? best->group->running : 0;
    for (struct item *item = head; item; prev = item, item = item->next) {
        const unsigned running = item->group ? item->group->running : 0;
        if (running < best_running) {
            best = item;
            best_prev = prev;
            best_running = running;
        }
    }
    if (best_prev)
        best_prev->next = best->next;
    else
        head = best->next;
    if (tail == best)
        tail = best_prev;
    queued--;
    if (best->group)
        best->group->running++;
    return best;
}

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        idle++;
        while (!head)
            pthread_cond_wait(&work, &lock);
        idle--;
        struct item *item = take();
        pthread_mutex_unlock(&lock);

        item->run(item->job);

        pthread_mutex_lock(&lock);
        if (item->group) {
            item->group->running--;
            atomic_fetch_sub_explicit(&item->group->pending, 1, memory_order_release);
        }
        pthread_cond_broadcast(&progress);
        free(item);
    }
    return NULL;
}

/* Called with the lock held. */
static bool start_worker(void)
{
    pthread_t thread;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr))
        return false;
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    const int rc = pthread_create(&thread, &attr, worker, NULL);
    pthread_attr_destroy(&attr);
    if (rc)
        return false;
    started++;
    return true;
}

bool venus_async_submit(struct venus_async_group *group, venus_async_fn run, void *job)
{
    struct item *item = malloc(sizeof(*item));
    if (!item)
        return false;
    *item = (struct item){ .group = group, .run = run, .job = job };

    pthread_mutex_lock(&lock);
    /* Grow the pool while no idle worker can take this item. */
    if (queued >= BACKLOG || ((idle <= queued && started < WORKERS) && !start_worker() && !started)) {
        pthread_mutex_unlock(&lock);
        free(item);
        return false;
    }
    if (group)
        atomic_fetch_add_explicit(&group->pending, 1, memory_order_relaxed);
    if (tail)
        tail->next = item;
    else
        head = item;
    tail = item;
    queued++;
    pthread_cond_signal(&work);
    pthread_mutex_unlock(&lock);
    return true;
}

void venus_async_wait_flag(const atomic_bool *pending)
{
    if (!atomic_load_explicit(pending, memory_order_acquire))
        return;
    pthread_mutex_lock(&lock);
    while (atomic_load_explicit(pending, memory_order_acquire))
        pthread_cond_wait(&progress, &lock);
    pthread_mutex_unlock(&lock);
}

void venus_async_wait_idle(struct venus_async_group *group)
{
    if (!atomic_load_explicit(&group->pending, memory_order_acquire))
        return;
    pthread_mutex_lock(&lock);
    while (atomic_load_explicit(&group->pending, memory_order_acquire))
        pthread_cond_wait(&progress, &lock);
    pthread_mutex_unlock(&lock);
}
