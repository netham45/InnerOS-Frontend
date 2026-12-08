/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "../core/render_stop_wait.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool done;
    atomic_uint_fast64_t finished;
} server = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

static uint64_t progress(void)
{
    return atomic_load_explicit(&server.finished, memory_order_acquire);
}

static void nap(unsigned ms)
{
    const struct timespec pause = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&pause, NULL);
}

static void *slow_contexts(void *arg)
{
    (void)arg;
    for (unsigned i = 0; i != 4; ++i) {
        nap(40);
        atomic_fetch_add_explicit(&server.finished, 1, memory_order_release);
        pthread_mutex_lock(&server.lock);
        pthread_cond_signal(&server.cond);
        pthread_mutex_unlock(&server.lock);
    }
    pthread_mutex_lock(&server.lock);
    server.done = true;
    pthread_cond_signal(&server.cond);
    pthread_mutex_unlock(&server.lock);
    return NULL;
}

int main(void)
{
    bool expired;
    /* Clean stop: completed worker, zero waits, no budget overrun. */
    server.done = true;
    assert(render_stop_wait(&server.lock, &server.cond, &server.done,
                            progress, 5, 90, NULL, &expired) == 0);
    assert(!expired);

    /* Real worker finishes four contexts over 160 ms, longer than the 5 ms
     * shared budget and 90 ms idle timeout. Continued finalization extends
     * the deadline; only publication of done makes it safe to join. */
    server.done = false;
    pthread_t worker;
    assert(pthread_create(&worker, NULL, slow_contexts, NULL) == 0);
    assert(render_stop_wait(&server.lock, &server.cond, &server.done,
                            progress, 5, 90, NULL, &expired) == 0);
    assert(expired && progress() == 4);
    pthread_join(worker, NULL);

    /* Hung worker: budget expiration is not success or proof of a wedge.
     * Its completion bit remains false; a later publication can be joined. */
    server.done = false;
    assert(render_stop_wait(&server.lock, &server.cond, &server.done,
                            progress, 5, 90, NULL, &expired) == -EBUSY);
    assert(expired && !server.done);
    pthread_mutex_lock(&server.lock);
    server.done = true;
    pthread_cond_signal(&server.cond);
    pthread_mutex_unlock(&server.lock);
    assert(render_stop_wait(&server.lock, &server.cond, &server.done,
                            progress, 5, 90, NULL, &expired) == 0);
    puts("render stop: clean, slow progress, hung retained, eventual join PASS");
    return 0;
}
