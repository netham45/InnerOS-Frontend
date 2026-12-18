/* The always-on timing of the descriptor commands (venus_cost_begin / venus_cost_end) reads the thread CPU clock, a system call, only when
 * PS5WL_VENUS_COST_CPU=1.  clock_gettime is interposed here (the executable's definition wins over libc's for the calls in venus_metrics.c) to count the
 * CLOCK_THREAD_CPUTIME_ID reads: none by default, one at each end with the switch, and the wall time is recorded either way. */
#define _GNU_SOURCE
#include "venus_metrics.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static unsigned thread_clock_reads;

int clock_gettime(clockid_t clock, struct timespec *ts)
{
    if (clock == CLOCK_THREAD_CPUTIME_ID) __atomic_fetch_add(&thread_clock_reads, 1, __ATOMIC_RELAXED);
    return (int)syscall(SYS_clock_gettime, clock, ts);
}

static void spin(void)
{
    const uint64_t until = venus_thread_cpu_ns() + 200000; /* a clock that has moved: the begin stamp is never 0 */
    while (venus_thread_cpu_ns() < until) {}
}

static void run(struct venus_metrics *m, unsigned calls)
{
    for (unsigned i = 0; i < calls; i++) {
        const struct venus_cost_stamp total = venus_cost_begin(m);
        const struct venus_cost_stamp phase = venus_cost_begin(m);
        venus_cost_end(m, VENUS_DESCRIPTOR_UPDATE_NATIVE, phase);
        venus_cost_end(m, VENUS_DESCRIPTOR_UPDATE_TOTAL, total);
    }
}

int main(void)
{
    struct venus_metrics *m = calloc(1, sizeof(*m));
    assert(m);
    setenv("PS5WL_VENUS_PROFILE", "0", 1); /* timing and the PC sampler off: only the cost switch is read */

    unsetenv("PS5WL_VENUS_COST_CPU");
    venus_profile_start();
    assert(!venus_cost_cpu);
    spin();
    thread_clock_reads = 0;
    run(m, 1000);
    printf("default: %u thread-clock reads for 4000 stamps, wall count %u, cpu count %u\n", thread_clock_reads,
           m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].wall.count, m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].cpu.count);
    assert(!thread_clock_reads);
    assert(m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].wall.count == 1000);
    assert(m->cost[VENUS_DESCRIPTOR_UPDATE_NATIVE].wall.count == 1000);
    assert(!m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].cpu.count && !m->cost[VENUS_DESCRIPTOR_UPDATE_NATIVE].cpu.count);
    assert(m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].wall.ticks >= m->cost[VENUS_DESCRIPTOR_UPDATE_NATIVE].wall.ticks);

    /* an unsampled ring: no stamp reads anything */
    thread_clock_reads = 0;
    run(NULL, 1000);
    assert(!thread_clock_reads);

    setenv("PS5WL_VENUS_COST_CPU", "1", 1);
    venus_profile_start();
    assert(venus_cost_cpu);
    thread_clock_reads = 0;
    run(m, 1000);
    printf("PS5WL_VENUS_COST_CPU=1: %u thread-clock reads for 4000 stamps, cpu count %u\n", thread_clock_reads,
           m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].cpu.count);
    assert(thread_clock_reads == 4000);
    assert(m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].wall.count == 2000);
    assert(m->cost[VENUS_DESCRIPTOR_UPDATE_TOTAL].cpu.count == 1000);

    setenv("PS5WL_VENUS_COST_CPU", "0", 1);
    venus_profile_start();
    assert(!venus_cost_cpu);
    free(m);
    printf("ok\n");
    return 0;
}
