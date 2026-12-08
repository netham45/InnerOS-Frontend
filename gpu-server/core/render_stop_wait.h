/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_RENDER_STOP_WAIT_H
#define PS5WL_RENDER_STOP_WAIT_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* The stock render server joins its own Vulkan context workers before it
 * publishes done. A shared shutdown budget is only a warning: every context
 * finalized extends the idle deadline. No completion may be inferred from a
 * closed control socket or from an elapsed deadline. */
static int render_stop_wait(pthread_mutex_t *lock, pthread_cond_t *cond,
                            const bool *done, uint64_t (*finished)(void),
                            unsigned shared_ms, unsigned idle_ms,
                            void (*heartbeat)(unsigned), bool *shared_expired)
{
    struct timespec mono;
    if (clock_gettime(CLOCK_MONOTONIC, &mono)) return -EBUSY;
    uint64_t started = (uint64_t)mono.tv_sec * 1000 + mono.tv_nsec / 1000000;
    uint64_t last_progress = started, seen = finished();
    *shared_expired = false;
    pthread_mutex_lock(lock);
    while (!*done) {
        if (clock_gettime(CLOCK_MONOTONIC, &mono)) {
            pthread_mutex_unlock(lock);
            return -EBUSY;
        }
        uint64_t now = (uint64_t)mono.tv_sec * 1000 + mono.tv_nsec / 1000000;
        uint64_t progress = finished();
        if (progress != seen) {
            seen = progress;
            last_progress = now;
        }
        if (now - started >= shared_ms) *shared_expired = true;
        if (now - last_progress >= idle_ms) {
            pthread_mutex_unlock(lock);
            return -EBUSY;
        }
        unsigned wait_ms = (unsigned)(idle_ms - (now - last_progress));
        if (wait_ms > 1000) wait_ms = 1000;
        if (clock_gettime(CLOCK_REALTIME, &mono)) {
            pthread_mutex_unlock(lock);
            return -EBUSY;
        }
        mono.tv_sec += wait_ms / 1000;
        mono.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
        if (mono.tv_nsec >= 1000000000L) { mono.tv_sec++; mono.tv_nsec -= 1000000000L; }
        pthread_mutex_unlock(lock);
        if (heartbeat) heartbeat(idle_ms + 15000);
        pthread_mutex_lock(lock);
        if (!*done) (void)pthread_cond_timedwait(cond, lock, &mono);
    }
    pthread_mutex_unlock(lock);
    return 0;
}

#endif
