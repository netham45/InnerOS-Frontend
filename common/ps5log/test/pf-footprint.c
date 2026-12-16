/* Compile this TU with -DPS5WL_PF=1. Keep assertions against real objects. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <stdio.h>
#include "../../../compositor/src/backend/ps5/hcpu.h"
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
_Static_assert(sizeof(streams) / sizeof(streams[0]) == 2 &&
               sizeof(streams[0].drop) == 0x1500 * 4,
               "per-kind drop counters must cover every frontend record kind");
_Static_assert(sizeof(streams) <= 2 * (256 * 56 + 0x1500 * 4 + sizeof(uint64_t) * 2 + sizeof(uint32_t) + 8),
               "PF streams grew beyond the fixed ring and drop counters");
_Static_assert(sizeof(lock_sums) + sizeof(cmd_sums) + sizeof(nested_sums) +
               sizeof(gpud_lock_sums) == 4 * 256 * 40,
               "PF aggregate tables must stay bounded");
_Static_assert(RING_LINES == 1024 && sizeof(ring) + sizeof(lengths) == 1024 * 1024 + 1024 * sizeof(size_t),
               "TCP logger ring stays a fixed 1 MiB, not a full profiling window");
_Static_assert((PF_PACK_RAW + 2) / 3 * 4 + 48 + sizeof(log_name) + 28 < LINE_BYTES,
               "a packed pfb line must fit a ring line with the worst-case prefix");
static void *read_tcp(void *arg)
{
    const int fd = *(int *)arg;
    char bytes[4096];
    ssize_t n;
    while ((n = recv(fd, bytes, sizeof(bytes), 0)) > 0)
        if (fwrite(bytes, 1, (size_t)n, stdout) != (size_t)n)
            return (void *)1;
    return n < 0 ? (void *)1 : NULL;
}

/* Synthetic process table: thread 11 gains 1.5 ms per set (packed), thread 12
 * 250 ms (wide), thread 13 nothing. */
static int fake_snapshot(struct hcpu_set *set)
{
    static unsigned calls;
    ++calls;
    const struct hcpu_process process = {
        .pid = 4242, .ppid = 1, .threads = 3, .runtime_us = 1000000u + calls * 251500u,
        .name = "fake-host",
    };
    hcpu_add_process(set, &process);
    const struct { uint32_t tid; uint64_t us; const char *name; } rows[] = {
        { 11, 5000u + calls * 1500u, "fake-small" },
        { 12, 9000u + calls * 250000u, "fake-large-thread-name" },
        { 13, 7000u, "fake-idle" },
    };
    for (unsigned i = 0; i < 3; ++i) {
        struct hcpu_thread t = { .identity = 0x1000 + rows[i].tid, .runtime_us = rows[i].us,
                                 .pid = 4242, .tid = rows[i].tid,
                                 .info = hcpu_pack_info(i == 2 ? 3 : 1, 2, i == 0 ? 2 : -1, 120) };
        memcpy(t.name, rows[i].name, strnlen(rows[i].name, sizeof(t.name)));
        hcpu_add_thread(set, &t);
    }
    hcpu_set_source(set, 3, 4242);
    return 0;
}

static volatile unsigned hb_polls;
static void count_poll(void) { hb_polls++; }

int main(int argc, char **argv)
{
    if (setenv("INNEROS_PF", "comp,venus", 1) ||
        !ps5pf_enabled("comp") || !ps5pf_enabled("venus") ||
        ps5pf_enabled("gpud") || ps5pf_enabled("radv") ||
        ps5pf_enabled("hcpu") || unsetenv("INNEROS_PF") ||
        !ps5pf_enabled("gpud"))
        return 1;
    if (argc > 1 && !strcmp(argv[1], "--isolation")) {
        if (setenv("INNEROS_PF", "venus", 1))
            return 1;
        ps5pf_init("gpud");
        if (worker_started || atomic_load(&enabled))
            return 1;
        atomic_store(&window_begin_ns, 1000);
        atomic_store(&window_width_ns, 1000);
        atomic_store(&enabled, 1u << PF_GPUD);
        atomic_store(&sources, PF_SOURCE_GPUD);
        ps5pf_rec(0x1122, 7, 1001, 1002, 1, 2, 3);
        ps5pf_rec(0x1200, 7, 1001, 1002, 1, 2, 3);
        if (atomic_load(&streams[PF_GPUD].head) != 1)
            return 1;
        atomic_store(&sources, PF_SOURCE_RADV);
        ps5pf_rec(0x1122, 7, 1001, 1002, 1, 2, 3);
        ps5pf_rec(0x1000, 7, 1001, 1002, 1, 2, 3);
        ps5pf_rec(0x1200, 7, 1001, 1002, 1, 2, 3);
        if (atomic_load(&streams[PF_GPUD].head) != 2)
            return 1;
        atomic_store(&enabled, 1u << PF_COMP);
        atomic_store(&sources, PF_SOURCE_HCPU);
        ps5pf_rec_comp(0x1300, 7, 1001, 1002, 1, 2, 3);
        ps5pf_rec_comp(0x1400, 7, 1001, 1002, 1, 2, 3);
        if (atomic_load(&streams[PF_COMP].head) != 1)
            return 1;
        puts("frontend PF source isolation: PASS");
        return 0;
    }
#ifdef PS5WL_PS5
    if (argc > 1 && !strcmp(argv[1], "--aggregate")) {
        atomic_store(&window_begin_ns, 1000);
        atomic_store(&window_width_ns, 1000000000);
        const uint64_t key = (UINT64_C(4) << 32) | 9; /* class 4, connection 9 */
        /* GPUD_LOCK a=req b=class<<32|conn c=absolute acquire time. */
        append(&streams[PF_GPUD], 0x1005, 1, 1001, 1101, 1, key, 1050);      /* 49 ns wait, 51 hold: folded */
        append(&streams[PF_GPUD], 0x1005, 1, 2000, 402000, 2, key, 302000);  /* 300 us wait: retained */
        append(&streams[PF_GPUD], 0x1005, 1, 5000, 1105000, 3, key, 5100);   /* 1.0999 ms hold: retained */
        append(&streams[PF_GPUD], 0x1005, 1, 9000, 9500, 4, key, 9100);      /* folded */
        append(&streams[PF_GPUD], 0x1005, 1, 12000, 212000, 5, key, 211999); /* 199.999 us wait: folded */
        if (atomic_load(&streams[PF_GPUD].head) != 2)
            return 1;
        unsigned found = 0;
        for (unsigned i = 0; i < PF_AGG_BUCKETS; ++i) {
            struct pf_aggregate *entry = &gpud_lock_sums[i];
            if (atomic_load(&entry->key) != key + 1)
                continue;
            ++found;
            if (atomic_load(&entry->count) != 5 || atomic_load(&entry->first) != 1001 ||
                atomic_load(&entry->wait) != 49 + 300000 + 100 + 100 + 199999 ||
                atomic_load(&entry->hold) != 51 + 100000 + 1099900 + 400 + 1)
                return 1;
        }
        if (found != 1)
            return 1;
        atomic_store(&window_begin_ns, 0);
        drain(PF_GPUD, 1, 1);
        drain_aggregates(1);
        /* No subscriber: every shipped line fails, and each row is counted by kind. */
        if (atomic_load(&streams[PF_GPUD].drop[0x1005]) != 2 ||
            atomic_load(&streams[PF_GPUD].drop[0x1026]) != 1 || streams[PF_GPUD].sent != 0)
            return 1;
        puts("frontend PF GPUD_LOCK aggregation: PASS");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--drop")) {
        atomic_store(&window_begin_ns, 1000);
        atomic_store(&window_width_ns, 1000);
        for (unsigned i = 0; i <= PF_RING_SIZE; ++i)
            append(&streams[PF_GPUD], 0x1000, 7, 1001, 1002, 1, 2, 3);
        atomic_store(&window_begin_ns, 0);
        drain(PF_GPUD, 1, 1);
        if (atomic_load(&streams[PF_GPUD].drop[0x1000]) != PF_RING_SIZE + 1 ||
            atomic_load(&streams[PF_GPUD].tail) != PF_RING_SIZE ||
            streams[PF_GPUD].sent != 0)
            return 1;
        puts("frontend PF overflow accounting: PASS");
        return 0;
    }
#endif
    if (argc > 1 && (!strcmp(argv[1], "--stream") || !strcmp(argv[1], "--hcpu") ||
                     !strcmp(argv[1], "--hcpu-sampler"))) {
        if (ps5log_init("pf-test", 0))
            return 2;
        struct sockaddr_in address;
        socklen_t address_size = sizeof(address);
        if (getsockname(listener, (struct sockaddr *)&address, &address_size))
            return 2;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0 || connect(fd, (struct sockaddr *)&address, address_size))
            return 2;
        pthread_t reader;
        if (pthread_create(&reader, NULL, read_tcp, (void *)&fd) ||
            ps5log_wait_client(1000))
            return 2;
        const int sampler = !strcmp(argv[1], "--hcpu-sampler");
        const int hcpu = sampler || !strcmp(argv[1], "--hcpu");
        if (hcpu && setenv("INNEROS_PF", "hcpu", 1))
            return 2;
        ps5pf_set_hb_poll(count_poll);
        ps5pf_init(hcpu ? "comp" : "gpud");
        if (hcpu && (!worker_started ||
                     atomic_load(&enabled) != (1u << PF_COMP) ||
                     atomic_load(&sources) != PF_SOURCE_HCPU))
            return 2;
        if (sampler) {
            static const struct hcpu_source source = { fake_snapshot, NULL };
            if (hcpu_start(&source))
                return 2;
        }
        struct timespec begin, now, nap = { 0, 1000000 };
        clock_gettime(CLOCK_MONOTONIC, &begin);
        do {
            if (sampler) {
                /* Only the sampler thread produces records. */
            } else if (hcpu) {
                ps5pf_thread_cpu_tick("comp-main");
            } else {
                const uint64_t t = ps5pf_now_ns();
                if (t)
                    ps5pf_rec(0x1000, 7, t, t + 1000, 1, 2, 3);
                if (t && !hcpu) {
                    ps5pf_rec(0x120d, 7, t, t + 500, 5, 0, 1);   /* RADV_AGC: a submission handed to the kernel */
                    ps5pf_rec(0x120e, 7, t, t + 500, 1, 0, 0);   /* RADV_KICK: a kick that returned */
                }
            }
            nanosleep(&nap, NULL);
            clock_gettime(CLOCK_MONOTONIC, &now);
        } while ((now.tv_sec - begin.tv_sec) * 1000000000L +
                 now.tv_nsec - begin.tv_nsec < (sampler ? 5200000000L : 2000000000L));
        ps5log_flush_wait(300);
        shutdown(fd, SHUT_RDWR);
        void *failed = NULL;
        pthread_join(reader, &failed);
        close(fd);
        fflush(stdout);
        printf("hb-polls=%u\n", hb_polls);
        fflush(stdout);
        return failed ? 2 : 0;
    }
    puts("frontend PF footprint: PASS");
    return 0;
}
