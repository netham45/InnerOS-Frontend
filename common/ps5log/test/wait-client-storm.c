/* ps5log_wait_client keeps its deadline under a signal storm: every EINTR used to count a full 10 ms interval as waited, so a process that was signalled often (the
 * Venus PC sampler, a watchdog sweep) saw ETIMEDOUT after a fraction of the time it asked for.  The wait now counts real elapsed (monotonic) time.
 *   cc -std=c11 -D_GNU_SOURCE -pthread -Icommon/ps5log common/ps5log/ps5log.c common/ps5log/test/wait-client-storm.c -o wait-client-storm && ./wait-client-storm */
#define _POSIX_C_SOURCE 200809L
#include "ps5log.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

static pthread_t waiter;
static atomic_bool stop;
static atomic_ullong sent;

static void ignore(int signo) { (void)signo; }   /* installed without SA_RESTART: poll returns EINTR */

static void *storm(void *unused)
{
    (void)unused;
    while (!atomic_load(&stop)) {
        pthread_kill(waiter, SIGUSR2);
        atomic_fetch_add(&sent, 1);
        const struct timespec nap = { .tv_nsec = 20000 };
        nanosleep(&nap, NULL);
    }
    return NULL;
}

static double elapsed_ms(const struct timespec *a, const struct timespec *b)
{
    return (double)(b->tv_sec - a->tv_sec) * 1000.0 + (double)(b->tv_nsec - a->tv_nsec) / 1e6;
}

int main(void)
{
    if (ps5log_init("wait-client-storm", 0) != 0) {
        perror("ps5log_init");
        return 1;
    }
    struct sigaction action = { .sa_handler = ignore };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR2, &action, NULL)) return 2;
    waiter = pthread_self();
    pthread_t storm_thread;
    if (pthread_create(&storm_thread, NULL, storm, NULL)) return 3;

    int failed = 0;
    for (unsigned ask = 100; ask <= 300; ask += 200) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        const int rc = ps5log_wait_client(ask);
        const int err = errno;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const double ms = elapsed_ms(&t0, &t1);
        printf("wait_client(%u) under the storm: rc=%d errno=%d after %.1f ms (%llu signals sent)\n", ask, rc, err, ms, atomic_load(&sent));
        /* The wait counts whole milliseconds of a millisecond clock: it may end up to a millisecond early. */
        if (rc != -1 || err != ETIMEDOUT || ms < ask - 2 || ms > ask + 150) failed = 1;
    }
    atomic_store(&stop, 1);
    pthread_join(storm_thread, NULL);
    if (atomic_load(&sent) < 1000) failed = 1;
    puts(failed ? "FAIL" : "ps5log_wait_client keeps its deadline under a signal storm");
    return failed;
}
