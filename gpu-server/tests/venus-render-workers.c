/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <signal.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "render_context.h"
#include "render_worker.h"
#include "ps5wl_render_server.h"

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

static void check_disconnected_fence_notifier(void)
{
    assert(signal(SIGPIPE, SIG_DFL) != SIG_ERR);
    int pair[2];
    atomic_uint timeline = 0;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    struct render_context ctx = {
        .shmem_timelines = &timeline,
        .fence_eventfd = pair[1],
        .fence_notify_socket = true,
    };
    render_context_update_timeline(&ctx, 0, 1);
    uint64_t wake;
    assert(recv(pair[0], &wake, sizeof(wake), MSG_DONTWAIT) == sizeof(wake));
    assert(wake == 1 && atomic_load(&timeline) == 1);

    /* The queue worker may retire an already-submitted fence after gpud
     * has closed the polling endpoint, but before the worker is joined. */
    assert(close(pair[0]) == 0);
    render_context_update_timeline(&ctx, 0, 2);
    assert(atomic_load(&timeline) == 2);
    assert(close(pair[1]) == 0);
    puts("Venus renderer: a closed fence socket does not signal SIGPIPE");
}

int main(void)
{
    check_disconnected_fence_notifier();
    struct completion old = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false};
    struct completion new = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false};
    struct completion *a = &old, *b = &new;
    const uint64_t finalized_before = ps5wl_render_worker_finished_count();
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
    assert(ps5wl_render_worker_finished_count() == finalized_before);
    release(&old);
    struct render_worker *replacement = NULL;
    for (unsigned i = 0; i < 500 && !replacement; i++) {
        render_worker_jail_reap_workers(jail);
        replacement = render_worker_create(jail, close_context, &a, sizeof(a));
        if (!replacement) nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    assert(replacement);
    assert(ps5wl_render_worker_finished_count() >= finalized_before + 1);
    render_worker_destroy(jail, replacement);
    render_worker_destroy(jail, other);
    release(&new);
    render_worker_jail_destroy(jail);
    assert(ps5wl_render_worker_finished_count() == finalized_before + 3);
    pthread_cond_destroy(&old.cond);
    pthread_cond_destroy(&new.cond);
    pthread_mutex_destroy(&old.mutex);
    pthread_mutex_destroy(&new.mutex);
    puts("Venus renderer: delayed context shutdown does not block creation; jail joins all workers");
}
