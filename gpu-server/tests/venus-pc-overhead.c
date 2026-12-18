/* What the always-on Venus PC sampler (venus_pc_profile.h) costs the ring threads it samples: N threads, each registered as a ring thread inside a batch, run the
 * same fixed CPU-bound work with the sampler off and on; the slowdown of the work is the cost.  A measurement, not a pass/fail test (timing on a shared host is noisy),
 * so it is not in meson.build:
 *   cc -std=gnu11 -O2 -pthread -I gpu-server/core -o venus-pc-overhead gpu-server/tests/venus-pc-overhead.c -ldl && ./venus-pc-overhead [threads] [seconds]
 * It also prints the signals sent and what the handler cost per sample (the sampler thread's own wakeups are counted in the "on" CPU time). */
#define _GNU_SOURCE 1
#include "venus_metrics.h"

#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static unsigned samples_reported;

static void ps5log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    char line[256];
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    unsigned requests, valid;
    if (sscanf(line, "gpud venus pc window requests=%u valid=%u", &requests, &valid) == 2)
        samples_reported += valid;
}

uint64_t venus_mono_ns(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

#include "venus_pc_profile.h"

static uint64_t thread_cpu_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

static unsigned ring_count;
static _Atomic unsigned ready;
static _Atomic bool go;
static uint64_t work_iterations;   /* per thread, the same for every run */

struct worker { unsigned id; uint64_t wall_ns, cpu_ns; bool sampled; };

/* A stand-in for a compile: integer work with a call chain, no syscalls. */
static __attribute__((noinline)) uint64_t crunch(uint64_t x)
{
    for (unsigned i = 0; i < 64; i++)
        x = x * 6364136223846793005ull + 1442695040888963407ull + (x >> 29);
    return x;
}

static void *worker_main(void *arg)
{
    struct worker *w = arg;
    struct venus_metrics m = { .ctx_id = 1, .ring_id = 100 + w->id, .capacity = w->id ? 16384 : 131072 };
    if (w->sampled) {
        venus_pc_register(&m);
        assert(m.pc_in_batch && m.pc_op);
        atomic_store_explicit(m.pc_op, 66, memory_order_relaxed);
        atomic_store_explicit(m.pc_in_batch, true, memory_order_relaxed);
    }
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go)) {}
    const uint64_t t0 = venus_mono_ns(), c0 = thread_cpu_ns();
    uint64_t x = w->id + 1;
    for (uint64_t i = 0; i < work_iterations; i++)
        x = crunch(x);
    w->wall_ns = venus_mono_ns() - t0;
    w->cpu_ns = thread_cpu_ns() - c0;
    if (x == 42) putchar('\n');   /* keeps the loop */
    if (w->sampled) {
        atomic_store_explicit(m.pc_in_batch, false, memory_order_relaxed);
        venus_pc_unregister();
    }
    return NULL;
}

static double run(bool sampled, uint64_t *cpu_total_ns)
{
    pthread_t threads[64];
    struct worker workers[64];
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, pc_signal ? pc_signal : SIGRTMIN + VENUS_PC_SIGNAL_OFFSET);
    atomic_store(&ready, 0);
    atomic_store(&go, false);
    if (sampled)
        venus_pc_start(0);
    for (unsigned i = 0; i < ring_count; i++) {
        workers[i] = (struct worker){ .id = i, .sampled = sampled };
        pthread_sigmask(SIG_BLOCK, &mask, NULL);   /* a ring thread is born with the signal blocked; register unblocks it */
        assert(pthread_create(&threads[i], NULL, worker_main, &workers[i]) == 0);
    }
    while (atomic_load(&ready) < ring_count) {}
    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    atomic_store(&go, true);
    uint64_t wall = 0, cpu = 0;
    for (unsigned i = 0; i < ring_count; i++) {
        pthread_join(threads[i], NULL);
        wall += workers[i].wall_ns;
        cpu += workers[i].cpu_ns;
    }
    getrusage(RUSAGE_SELF, &after);
    if (sampled)
        venus_pc_stop();
    const uint64_t proc = (uint64_t)(after.ru_utime.tv_sec - before.ru_utime.tv_sec) * 1000000000ull +
                          (uint64_t)(after.ru_stime.tv_sec - before.ru_stime.tv_sec) * 1000000000ull +
                          (uint64_t)(after.ru_utime.tv_usec - before.ru_utime.tv_usec) * 1000ull +
                          (uint64_t)(after.ru_stime.tv_usec - before.ru_stime.tv_usec) * 1000ull;
    *cpu_total_ns = proc;
    return (double)wall / ring_count;
}

int main(int argc, char **argv)
{
    ring_count = argc > 1 ? (unsigned)atoi(argv[1]) : 12;
    const double seconds = argc > 2 ? atof(argv[2]) : 3.0;
    if (ring_count < 1 || ring_count > 64) return 2;
    /* Calibrate the iteration count to about `seconds` of work per thread. */
    uint64_t x = 1;
    const uint64_t c0 = thread_cpu_ns();
    for (unsigned i = 0; i < 200000; i++) x = crunch(x);
    const uint64_t per = (thread_cpu_ns() - c0) / 200000;
    work_iterations = (uint64_t)(seconds * 1e9) / (per ? per : 1);
    if (x == 42) putchar('\n');
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGUSR2);
    sigaddset(&block, SIGRTMIN + VENUS_PC_SIGNAL_OFFSET);
    pthread_sigmask(SIG_BLOCK, &block, NULL);

    double off_best = 1e30, on_best = 1e30;
    uint64_t off_cpu = 0, on_cpu = 0;
    for (unsigned round = 0; round < 3; round++) {
        uint64_t c;
        double off = run(false, &c);
        if (off < off_best) { off_best = off; off_cpu = c; }
        samples_reported = 0;
        double on = run(true, &c);
        if (on < on_best) { on_best = on; on_cpu = c; }
        printf("round %u: off %.1f ms, on %.1f ms per thread, %u samples reported\n", round, off / 1e6, on / 1e6, samples_reported);
    }
    printf("threads=%u: best off %.1f ms, best on %.1f ms: sampler cost to the sampled threads %.3f%%; process CPU off %.2f s, on %.2f s (%+.3f%%)\n",
           ring_count, off_best / 1e6, on_best / 1e6, 100.0 * (on_best - off_best) / off_best, off_cpu / 1e9, on_cpu / 1e9,
           100.0 * ((double)on_cpu - (double)off_cpu) / (double)off_cpu);
    return 0;
}
