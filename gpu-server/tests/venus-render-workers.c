/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>

#include "render_worker.h"

struct completion {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    bool entered, release;
};

static int close_context(void *arg)
{
    struct completion *c = *(struct completion **)arg;
    pthread_mutex_lock(&c->mutex);
    c->entered = true;
    pthread_cond_signal(&c->cond);
    while (!c->release)
        pthread_cond_wait(&c->cond, &c->mutex);
    pthread_mutex_unlock(&c->mutex);
    return 0;
}

static void wait_entered(struct completion *c)
{
    pthread_mutex_lock(&c->mutex);
    while (!c->entered)
        pthread_cond_wait(&c->cond, &c->mutex);
    pthread_mutex_unlock(&c->mutex);
}

static void release(struct completion *c)
{
    pthread_mutex_lock(&c->mutex);
    c->release = true;
    pthread_cond_signal(&c->cond);
    pthread_mutex_unlock(&c->mutex);
}

int main(void)
{
    struct completion old = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false};
    struct completion new = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false};
    struct completion *a = &old, *b = &new;
    struct render_worker_jail *jail = render_worker_jail_create(2, RENDER_WORKER_JAIL_SECCOMP_NONE, NULL);
    assert(jail);
    struct render_worker *dying = render_worker_create(jail, close_context, &a, sizeof(a));
    assert(dying);
    wait_entered(&old);
    /* The old implementation joins here while the GPU cleanup is blocked. */
    render_worker_destroy(jail, dying);
    struct render_worker *other = render_worker_create(jail, close_context, &b, sizeof(b));
    assert(other);
    wait_entered(&new);
    /* Withdrawn-but-running workers still count against the resource cap. */
    assert(!render_worker_create(jail, close_context, &b, sizeof(b)));
    release(&old);
    struct render_worker *replacement = NULL;
    for (unsigned i = 0; i < 500 && !replacement; i++) {
        render_worker_jail_reap_workers(jail);
        replacement = render_worker_create(jail, close_context, &a, sizeof(a));
        if (!replacement) nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    assert(replacement);
    render_worker_destroy(jail, replacement);
    render_worker_destroy(jail, other);
    release(&new);
    render_worker_jail_destroy(jail);
    pthread_cond_destroy(&old.cond);
    pthread_cond_destroy(&new.cond);
    pthread_mutex_destroy(&old.mutex);
    pthread_mutex_destroy(&new.mutex);
    puts("Venus renderer: delayed context shutdown does not block creation; jail joins all workers");
}
