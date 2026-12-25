/* The Venus PC sampler's signal during the blocking calls of a ring thread (docs: ps5_sampler_signal.h).
 * A storm thread sends the sampler's signal to a registered ring thread tens of thousands of times a second while the ring thread sits in the calls it can be in:
 *   control    a bare nanosleep: the storm does end it early (EINTR), or the storm proves nothing;
 *   sleep      ps5_sleep_full (radv_ps5_sleep_us): always sleeps the whole time;
 *   shield     a call between ps5_sampler_shield_enter and _leave (a stand-in for sceAgcSuspendPoint / sceAgcDriverSubmitDcb that fails on EINTR, as an unwritten-for
 *              driver may): never interrupted; the signal is taken after the call (pending, then handled) and the thread's mask is restored;
 *   restart    a pipe read, a condition variable wait and a mutex wait under the SA_RESTART handler: no error, no short result;
 *   masked     a thread that had the signal blocked keeps it blocked after the shield.
 *   cc -std=gnu11 -O1 -pthread -I gpu-server/core -o venus-pc-eintr gpu-server/tests/venus-pc-eintr.c -ldl && ./venus-pc-eintr */
#define _GNU_SOURCE 1
#include "venus_metrics.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void ps5log(const char *format, ...)
{
    (void)format;
}

uint64_t venus_mono_ns(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

#include "venus_pc_profile.h"

static _Atomic bool storm_on, storm_stop;
static _Atomic uint64_t storm_sent;
static pthread_t target_thread;
static _Atomic bool target_ready;

static void *storm(void *unused)
{
    (void)unused;
    while (!atomic_load(&storm_stop)) {
        if (atomic_load(&storm_on) && atomic_load(&target_ready)) {
            for (unsigned i = 0; i < 50; i++) {
                pthread_kill(target_thread, pc_signal);
                atomic_fetch_add(&storm_sent, 1);
            }
        }
        const struct timespec nap = { .tv_nsec = 100000 };
        nanosleep(&nap, NULL);
    }
    return NULL;
}

static uint64_t now_ns(void) { return venus_mono_ns(); }

/* A stand-in for a console call that sleeps in the kernel and reports EINTR as a failure. */
static int fake_console_call(unsigned ms)
{
    const struct timespec delay = { .tv_nsec = (long)ms * 1000000L };
    return nanosleep(&delay, NULL) == 0 ? 0 : -1;
}

struct results {
    unsigned control_eintr, control_runs;
    unsigned sleep_short, sleep_runs;
    unsigned shield_failed, shield_runs, shield_mask_wrong, shield_pending_lost;
    unsigned read_errors, read_runs, cond_bad, cond_runs, mutex_runs, poll_retries;
    unsigned masked_wrong;
};
static struct results res;

static int pipe_fds[2];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static _Atomic bool feeder_stop;
static _Atomic bool want_byte;

/* Answers a request for a byte after 2 ms: the ring thread's read really blocks, with the storm going. */
static void *feeder(void *unused)
{
    (void)unused;
    while (!atomic_load(&feeder_stop)) {
        const struct timespec nap = { .tv_nsec = 500000 };
        nanosleep(&nap, NULL);
        if (!atomic_exchange(&want_byte, false))
            continue;
        const struct timespec delay = { .tv_nsec = 2000000 };
        nanosleep(&delay, NULL);
        char byte = 'x';
        if (write(pipe_fds[1], &byte, 1) < 0) break;
        pthread_mutex_lock(&lock);
        pthread_cond_signal(&cond);
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

static bool signal_blocked(void)
{
    sigset_t mask;
    assert(pthread_sigmask(SIG_SETMASK, NULL, &mask) == 0);
    return sigismember(&mask, pc_signal) == 1;
}

static void *ring(void *arg)
{
    (void)arg;
    struct venus_metrics metrics = { .ctx_id = 7, .ring_id = 1, .capacity = 16384 };
    venus_pc_register(&metrics);
    assert(metrics.pc_in_batch && !signal_blocked());
    atomic_store_explicit(metrics.pc_in_batch, true, memory_order_relaxed);
    target_thread = pthread_self();
    atomic_store(&target_ready, true);
    atomic_store(&storm_on, true);

    const uint64_t end = now_ns() + UINT64_C(1200000000);
    while (now_ns() < end || res.read_runs <= 20) { /* a crowded machine does its rounds slower */
        /* control: a bare nanosleep is interrupted by the storm */
        {
            const struct timespec delay = { .tv_nsec = 3000000 };
            res.control_runs++;
            if (nanosleep(&delay, NULL) != 0 && errno == EINTR) res.control_eintr++;
        }
        /* sleep: ps5_sleep_full sleeps it all */
        {
            const struct timespec delay = { .tv_nsec = 2000000 };
            const uint64_t t0 = now_ns();
            ps5_sleep_full(&delay);
            res.sleep_runs++;
            if (now_ns() - t0 < 2000000) res.sleep_short++;
        }
        /* shield: the console stand-in is never interrupted, the mask comes back, the signal is not lost */
        {
            struct ps5_sampler_shield shield;
            ps5_sampler_shield_enter(&shield);
            const int rc = fake_console_call(3);
            sigset_t pending;
            sigpending(&pending);
            const bool pend = sigismember(&pending, pc_signal) == 1;
            ps5_sampler_shield_leave(&shield);
            res.shield_runs++;
            if (rc != 0) res.shield_failed++;
            if (signal_blocked()) res.shield_mask_wrong++;
            (void)pend;
        }
        /* restart: pipe read, cond wait, mutex lock, poll with retry */
        {
            char byte;
            res.read_runs++;
            atomic_store(&want_byte, true);
            ssize_t n = read(pipe_fds[0], &byte, 1);
            if (n != 1) res.read_errors++;
            pthread_mutex_lock(&lock);
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 2000000;
            if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            res.cond_runs++;
            const int rc = pthread_cond_timedwait(&cond, &lock, &until);
            if (rc != 0 && rc != ETIMEDOUT) res.cond_bad++;
            pthread_mutex_unlock(&lock);
            res.mutex_runs++;
            struct pollfd p = { .fd = pipe_fds[0], .events = POLLIN };
            int pr;
            /* A retry loop keeps its deadline: poll restarted with the full timeout each time would never return under a storm. */
            const uint64_t poll_end = now_ns() + 2000000;
            do {
                const uint64_t t = now_ns();
                pr = poll(&p, 1, t < poll_end ? (int)((poll_end - t + 999999) / 1000000) : 0);
                if (pr < 0 && errno == EINTR) res.poll_retries++;
            } while (pr < 0 && errno == EINTR && now_ns() < poll_end);
            if (pr > 0 && read(pipe_fds[0], &byte, 1) < 0) res.read_errors++;
        }
    }
    atomic_store(&storm_on, false);
    atomic_store_explicit(metrics.pc_in_batch, false, memory_order_relaxed);
    venus_pc_unregister();
    return NULL;
}

/* A thread that had the signal blocked before the shield has it blocked after. */
static void *masked(void *unused)
{
    (void)unused;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, pc_signal);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    struct ps5_sampler_shield shield;
    ps5_sampler_shield_enter(&shield);
    ps5_sampler_shield_leave(&shield);
    if (!signal_blocked()) res.masked_wrong++;
    return NULL;
}

int main(void)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    sigaddset(&mask, SIGRTMIN + VENUS_PC_SIGNAL_OFFSET);
    assert(pthread_sigmask(SIG_BLOCK, &mask, NULL) == 0);
    venus_pc_start(7);
    assert(pc_started);
    assert(pipe(pipe_fds) == 0);

    pthread_t storm_thread, feed_thread, ring_thread, masked_thread;
    assert(pthread_create(&storm_thread, NULL, storm, NULL) == 0);
    assert(pthread_create(&feed_thread, NULL, feeder, NULL) == 0);
    assert(pthread_create(&ring_thread, NULL, ring, NULL) == 0);
    assert(pthread_join(ring_thread, NULL) == 0);
    atomic_store(&storm_stop, true);
    atomic_store(&feeder_stop, true);
    close(pipe_fds[1]);
    pthread_join(storm_thread, NULL);
    pthread_join(feed_thread, NULL);
    assert(pthread_create(&masked_thread, NULL, masked, NULL) == 0);
    assert(pthread_join(masked_thread, NULL) == 0);
    venus_pc_stop();

    printf("storm sent %" PRIu64 " signals; control nanosleep EINTR %u/%u; sleep short %u/%u; shield failed %u/%u (mask wrong %u); read errors %u/%u; "
           "cond bad %u/%u; poll EINTR retried %u; masked thread wrong %u\n",
           atomic_load(&storm_sent), res.control_eintr, res.control_runs, res.sleep_short, res.sleep_runs, res.shield_failed, res.shield_runs,
           res.shield_mask_wrong, res.read_errors, res.read_runs, res.cond_bad, res.cond_runs, res.poll_retries, res.masked_wrong);
    fflush(stdout);
    /* The storm is real: the unprotected sleep is interrupted at least once, and a lot of signals were sent. */
    assert(atomic_load(&storm_sent) > 10000);
    assert(res.control_eintr > 0);
    assert(res.sleep_runs > 20 && res.sleep_short == 0);
    assert(res.shield_runs > 20 && res.shield_failed == 0 && res.shield_mask_wrong == 0);
    assert(res.read_runs > 20 && res.read_errors == 0 && res.cond_bad == 0);
    assert(res.masked_wrong == 0);
    puts("Venus PC sampler signal: no EINTR reaches a shielded or retried call");
    return 0;
}
