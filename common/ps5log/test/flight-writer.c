/* Helper for flight-test.py: starts the flight recorder and logs through ps5log.
 * writer PATH RING_BYTES MODE N
 *   steady N   : one line every 5 ms, prints "SENT <i> <mono_ms>" after each line (for the SIGKILL test), runs until killed (N = max lines)
 *   burst N    : N lines as fast as possible; prints "MAXLAT_US <worst ps5log call>" and "DROPPED <n>"
 *   fatal      : logs 3 lines, then ps5log_emergency_write("FATAL ...") from a signal handler (SIGUSR1 to self), then 1 more line, exits normally */
#define _GNU_SOURCE
#include "flight.h"
#include "ps5log.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static void on_usr1(int s)
{
    (void)s;
    static const char msg[] = "ps5wl FATAL signal=0x0b address=0x0000000000000118 (flight test)\n";
    ps5log_emergency_write(msg, sizeof(msg) - 1);
}

int main(int argc, char **argv)
{
    if (argc < 4)
        return 2;
    if (ps5log_flight_start(argv[1], (size_t)atol(argv[2])) != 0) {
        perror("flight_start");
        return 3;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!strcmp(argv[3], "steady")) {
        const long n = argc > 4 ? atol(argv[4]) : 1000000;
        for (long i = 0; i < n; i++) {
            ps5log("steady line %ld payload payload payload payload", i);
            printf("SENT %ld %llu\n", i, (unsigned long long)now_us() / 1000);
            struct timespec d = { 0, 5000000 };
            nanosleep(&d, NULL);
        }
    } else if (!strcmp(argv[3], "burst")) {
        const long n = atol(argv[4]);
        uint64_t worst = 0;
        for (long i = 0; i < n; i++) {
            const uint64_t t0 = now_us();
            ps5log("burst line %ld %s", i, "0123456789012345678901234567890123456789012345678901234567890123456789");
            const uint64_t d = now_us() - t0;
            if (d > worst)
                worst = d;
        }
        printf("MAXLAT_US %llu\n", (unsigned long long)worst);
        printf("DROPPED %llu\n", (unsigned long long)ps5log_flight_dropped());
        ps5log_flight_flush_async();
        struct timespec d = { 3, 0 };       /* let the recorder drain what the slow disk allows */
        nanosleep(&d, NULL);
    } else if (!strcmp(argv[3], "fatal")) {
        signal(SIGUSR1, on_usr1);
        for (int i = 0; i < 3; i++)
            ps5log("before fatal %d", i);
        raise(SIGUSR1);
        ps5log("after fatal");
        struct timespec d = { 3, 0 };
        nanosleep(&d, NULL);
    }
    return 0;
}
