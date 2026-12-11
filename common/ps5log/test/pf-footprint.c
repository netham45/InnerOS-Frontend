/* Compile this TU with -DPS5WL_PF=1. Keep assertions against real objects. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <stdio.h>
#include "../ps5log.c"

/* PF capture must not allocate native record banks or request realtime policy. */
#define malloc(...) PF_capture_must_not_allocate
#define calloc(...) PF_capture_must_not_allocate
#define realloc(...) PF_capture_must_not_allocate
#define pthread_setschedparam(...) PF_capture_must_not_change_priority
#define sysctl(...) PF_capture_must_not_sweep_processes
#undef SCHED_RR
#undef SCHED_FIFO
#define SCHED_RR PF_capture_must_not_request_realtime
#define SCHED_FIFO PF_capture_must_not_request_realtime
#include "../pf.c"

_Static_assert(PF_RING_SIZE == 256 && sizeof(struct pf_slot) == 56,
               "PF record queue must stay in KiB");
_Static_assert(sizeof(streams) <= 2 * (256 * 56 + 0x1500 * 4 + sizeof(uint64_t) * 2 + sizeof(uint32_t) + 8),
               "PF streams grew beyond the fixed ring and drop counters");
_Static_assert(sizeof(lock_sums) + sizeof(cmd_sums) + sizeof(nested_sums) == 3 * 256 * 40,
               "PF aggregate tables must stay bounded");
_Static_assert(sizeof(ring) + sizeof(lengths) == 256 * 1024 + 256 * sizeof(size_t),
               "TCP logger must not retain a full profiling window");
int main(int argc, char **argv)
{
    if (setenv("INNEROS_PF", "comp,venus", 1) ||
        !ps5pf_enabled("comp") || !ps5pf_enabled("venus") ||
        ps5pf_enabled("gpud") || ps5pf_enabled("radv") ||
        ps5pf_enabled("hcpu") || unsetenv("INNEROS_PF") ||
        !ps5pf_enabled("gpud"))
        return 1;
    if (argc > 1 && !strcmp(argv[1], "--stream")) {
        ps5pf_init("gpud");
        struct timespec begin, now, nap = { 0, 1000000 };
        clock_gettime(CLOCK_MONOTONIC, &begin);
        do {
            const uint64_t t = ps5pf_now_ns();
            if (t)
                ps5pf_rec(0x1000, 7, t, t + 1000, 1, 2, 3);
            nanosleep(&nap, NULL);
            clock_gettime(CLOCK_MONOTONIC, &now);
        } while ((now.tv_sec - begin.tv_sec) * 1000000000L +
                 now.tv_nsec - begin.tv_nsec < 2000000000L);
        ps5log_flush_wait(300);
        return 0;
    }
    puts("frontend PF footprint: PASS");
    return 0;
}
