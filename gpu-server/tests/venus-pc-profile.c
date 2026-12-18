#define _GNU_SOURCE 1
#include "venus_metrics.h"

#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static unsigned valid_samples;
static unsigned exported_mutex;
static unsigned spin_valid, spin_expected, spin_getcontext, mutex_valid;
static unsigned op_samples[512]; /* samples the report carried per Vulkan command type */

static void ps5log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    char line[256];
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    unsigned requests, valid, op, n;
    if (sscanf(line, "gpud venus pc window requests=%u valid=%u", &requests, &valid) == 2)
        valid_samples += valid;
    if (sscanf(line, "gpud venus pc tid=%*u ctx=%*u ring=%*x op=%u n=%u", &op, &n) == 2 && op < 512)
        op_samples[op] += n;
    if (sscanf(line, "gpud venus pc calibration mode=spin requests=%u valid=%u spin=%u getcontext=%u",
               &requests, &spin_valid, &spin_expected, &spin_getcontext) == 4) return;
    if (sscanf(line, "gpud venus pc calibration mode=mutex requests=%u valid=%u",
               &requests, &mutex_valid) == 2) return;
    if (!strncmp(line, "gpud venus pc export symbol=pthread_mutex_lock pc=",
                 sizeof("gpud venus pc export symbol=pthread_mutex_lock pc=") - 1))
        exported_mutex++;
}

uint64_t venus_mono_ns(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

#define VENUS_PC_TEST_CALIBRATION
#include "venus_pc_profile.h"

static bool blocked(int signo)
{
    sigset_t mask;
    assert(pthread_sigmask(SIG_SETMASK, NULL, &mask) == 0);
    return sigismember(&mask, signo) == 1;
}

static void unrelated(int signo)
{
    (void)signo;
}

struct ring_arg { unsigned ctx, capacity, ring, op; };

static void *ring(void *arg)
{
    const struct ring_arg *a = arg;
    struct venus_metrics metrics = { .ctx_id = a->ctx, .ring_id = a->ring, .capacity = a->capacity };
    assert(blocked(SIGUSR1) && blocked(SIGUSR2) && blocked(pc_signal));
    venus_pc_register(&metrics);
    if (metrics.ctx_id != 7) {
        assert(!metrics.pc_in_batch && !metrics.pc_op && blocked(pc_signal));
        return NULL;
    }
    /* Every ring of the selected context registers, the 16 KiB compile rings too. */
    assert(metrics.pc_in_batch && metrics.pc_op && !blocked(pc_signal));
    assert(atomic_load_explicit(metrics.pc_op, memory_order_relaxed) == VENUS_PC_OP_BETWEEN); /* before any command */
    atomic_store_explicit(metrics.pc_op, a->op, memory_order_relaxed);
    assert(blocked(SIGUSR1) && blocked(SIGUSR2));
    atomic_store_explicit(metrics.pc_in_batch, true, memory_order_relaxed);
    const uint64_t end = venus_mono_ns() + UINT64_C(250000000);
    while (venus_mono_ns() < end) {
        const struct timespec nap = { .tv_nsec = 1000000 };
        nanosleep(&nap, NULL);
    }
    atomic_store_explicit(metrics.pc_in_batch, false, memory_order_relaxed);
    venus_pc_unregister();
    assert(blocked(SIGUSR1) && blocked(SIGUSR2) && blocked(pc_signal));
    return NULL;
}

int main(void)
{
    const int diagnostic = SIGRTMIN + VENUS_PC_SIGNAL_OFFSET;
    const unsigned selected = 7, other = 8;
    struct ring_arg main_ring = { selected, 131072, 1, 18 }, compile_ring = { selected, 16384, 2, 66 }, other_ring = { other, 131072, 3, 21 };
    struct sigaction action = { .sa_handler = unrelated }, current;
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGUSR1, &action, NULL) == 0);
    assert(sigaction(SIGUSR2, &action, NULL) == 0);
    assert(sigaction(diagnostic, &action, NULL) == 0);
    venus_pc_start(selected);
    assert(!pc_started);
    assert(sigaction(diagnostic, NULL, &current) == 0 && current.sa_handler == unrelated);
    action.sa_handler = SIG_DFL;
    assert(sigaction(diagnostic, &action, NULL) == 0);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    sigaddset(&mask, diagnostic);
    assert(pthread_sigmask(SIG_BLOCK, &mask, NULL) == 0);
    venus_pc_start(selected);
    assert(pc_started);
    uintptr_t artifact[3] = {0};
    venus_pc_calibrate(false, 32, artifact);
    venus_pc_calibrate(true, 32, artifact);
    assert(spin_valid >= 16 && spin_expected + 1 >= spin_valid &&
           !spin_getcontext && !artifact[0] && mutex_valid >= 16);
    pthread_t in_scope, compile, out_of_scope;
    assert(pthread_create(&in_scope, NULL, ring, &main_ring) == 0);
    assert(pthread_create(&compile, NULL, ring, &compile_ring) == 0);
    assert(pthread_create(&out_of_scope, NULL, ring, &other_ring) == 0);
    assert(pthread_join(in_scope, NULL) == 0);
    assert(pthread_join(compile, NULL) == 0);
    assert(pthread_join(out_of_scope, NULL) == 0);
    venus_pc_stop();
    assert(valid_samples > 0);
    /* Each sample names the command its ring thread was in; the out-of-scope ring contributes none. */
    assert(op_samples[18] > 0 && op_samples[66] > 0 && !op_samples[21]);
    assert(exported_mutex == 1);
    assert(blocked(SIGUSR1) && blocked(SIGUSR2) && blocked(diagnostic));
    assert(sigaction(diagnostic, NULL, &current) == 0 && current.sa_handler == SIG_DFL);
    assert(sigaction(SIGUSR1, NULL, &current) == 0 && current.sa_handler == unrelated);
    assert(sigaction(SIGUSR2, NULL, &current) == 0 && current.sa_handler == unrelated);
    printf("Venus PC profile: %u valid samples, shutdown and watchdog signals undisturbed\n", valid_samples);
    return 0;
}
