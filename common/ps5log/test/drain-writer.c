/* Test writer for common/ps5log/test/drain-test.py: drains descriptor 2 (ps5log_drain_stderr), then pours 4 MiB of Mesa-style lines and 2000
 * ps5log() lines into stderr, and prints what the drain saw.  -DDRAIN_MUTANT_NONE skips the drain (the stderr the test gives it is a pipe nobody
 * reads, like the console's: the writer must then block). */
#include "ps5log.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(void)
{
    char was[64] = "-";
#ifndef DRAIN_MUTANT_NONE
    if (ps5log_drain_stderr(was, sizeof was)) {
        perror("ps5log_drain_stderr");
        return 2;
    }
#endif
    const int flags = fcntl(2, F_GETFL);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 50000; ++i)
        fprintf(stderr, "radv/ps5 syncfd export begin t_ns=%d sync=0x7f00dead pending=1 seq=%d imported=-1 (padding to ~84 bytes)\n", i, i);
    for (int i = 0; i < 2000; ++i)
        ps5log("drain test line %d", i);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    usleep(300000);
    uint64_t bytes = 0, lines = 0;
    char last[200];
    ps5log_stderr_stats(&bytes, &lines, last, sizeof last);
    printf("DRAIN was=%s nonblock=%d write_ms=%.1f bytes=%llu lines=%llu last=%s\n", was, (flags & O_NONBLOCK) != 0,
           (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6, (unsigned long long)bytes, (unsigned long long)lines, last);
    return 0;
}
