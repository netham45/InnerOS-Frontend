/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "ps5wl_render_server.h"
#include "render_worker.h"

struct gate {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool entered, release;
};

static int finish_context(void *arg)
{
    struct gate *g = *(struct gate **)arg;
    pthread_mutex_lock(&g->lock);
    g->entered = true;
    pthread_cond_signal(&g->cond);
    while (!g->release)
        pthread_cond_wait(&g->cond, &g->lock);
    pthread_mutex_unlock(&g->lock);
    return 0;
}

int main(void)
{
    struct gate g = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false};
    struct gate *arg = &g;
    const uint64_t before = ps5wl_render_worker_finished_count();
    struct render_worker_jail *jail = render_worker_jail_create(1, RENDER_WORKER_JAIL_SECCOMP_NONE, NULL);
    assert(jail);
    struct render_worker *worker = render_worker_create(jail, finish_context, &arg, sizeof(arg));
    assert(worker);
    pthread_mutex_lock(&g.lock);
    while (!g.entered)
        pthread_cond_wait(&g.cond, &g.lock);
    pthread_mutex_unlock(&g.lock);
    render_worker_destroy(jail, worker);
    assert(ps5wl_render_worker_finished_count() == before);
    pthread_mutex_lock(&g.lock);
    g.release = true;
    pthread_cond_signal(&g.cond);
    pthread_mutex_unlock(&g.lock);
    render_worker_jail_destroy(jail); /* joins the actual context worker */
    assert(ps5wl_render_worker_finished_count() == before + 1);
    pthread_cond_destroy(&g.cond);
    pthread_mutex_destroy(&g.lock);
    puts("render worker progress: owner finalization published after teardown PASS");
    return 0;
}
