/* timeline_send (core/timeline_send.h) under a signal storm: the CPU artifact reaches the reader whole even though a signal ends the poll that waits for socket room
 * again and again, and a reader that never reads still ends the send at the deadline, not before and not long after.
 *   cc -std=gnu11 -O1 -pthread -I gpu-server/core -o timeline-send gpu-server/tests/timeline-send.c && ./timeline-send */
#define _GNU_SOURCE 1
#include "timeline_send.h"

#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static pthread_t sender_thread;
static atomic_bool stop;
static atomic_ullong signals;

static void ignore(int signo) { (void)signo; }   /* no SA_RESTART: poll and send return EINTR */

static void *storm(void *unused)
{
    (void)unused;
    while (!atomic_load(&stop)) {
        pthread_kill(sender_thread, SIGUSR2);
        atomic_fetch_add(&signals, 1);
        const struct timespec nap = { .tv_nsec = 20000 };
        nanosleep(&nap, NULL);
    }
    return NULL;
}

#define TOTAL (3u << 20)
static int reader_fd;
static unsigned char *received;
static size_t received_bytes;

static void *reader(void *unused)
{
    (void)unused;
    unsigned char buffer[4096];
    for (;;) {
        const ssize_t n = read(reader_fd, buffer, sizeof(buffer));
        if (n <= 0) break;
        if (received_bytes + (size_t)n <= TOTAL) memcpy(received + received_bytes, buffer, (size_t)n);
        received_bytes += (size_t)n;
        const struct timespec slow = { .tv_nsec = 200000 };   /* slower than the writer: it waits for room */
        nanosleep(&slow, NULL);
    }
    return NULL;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

int main(void)
{
    struct sigaction action = { .sa_handler = ignore };
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGUSR2, &action, NULL) == 0);
    sender_thread = pthread_self();

    unsigned char *sent = malloc(TOTAL);
    received = calloc(1, TOTAL);
    assert(sent && received);
    for (size_t i = 0; i < TOTAL; i++) sent[i] = (unsigned char)(i * 131u + (i >> 8));

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    const int small = 8192;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    reader_fd = sv[1];
    pthread_t storm_thread, reader_thread;
    assert(pthread_create(&reader_thread, NULL, reader, NULL) == 0);
    assert(pthread_create(&storm_thread, NULL, storm, NULL) == 0);

    /* 1. the whole artifact arrives under the storm */
    const uint64_t t0 = now_ns();
    const bool ok = timeline_send(sv[0], (const char *)sent, TOTAL, t0 + UINT64_C(60) * 1000000000);
    const double sent_ms = (double)(now_ns() - t0) / 1e6;
    shutdown(sv[0], SHUT_WR);
    pthread_join(reader_thread, NULL);
    printf("sent %u bytes under %llu signals in %.0f ms: ok=%d received=%zu intact=%d\n", TOTAL, atomic_load(&signals), sent_ms, ok, received_bytes,
           received_bytes == TOTAL && !memcmp(sent, received, TOTAL));
    fflush(stdout);
    assert(ok && received_bytes == TOTAL && !memcmp(sent, received, TOTAL));

    /* 2. a reader that never reads: the send ends at the deadline, in spite of the signals */
    int dead[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, dead) == 0);
    setsockopt(dead[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    setsockopt(dead[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    const uint64_t t1 = now_ns();
    const bool late = timeline_send(dead[0], (const char *)sent, TOTAL, t1 + UINT64_C(300) * 1000000);
    const double dead_ms = (double)(now_ns() - t1) / 1e6;
    printf("stalled reader: ok=%d after %.0f ms (deadline 300 ms)\n", late, dead_ms);
    fflush(stdout);
    assert(!late && dead_ms >= 299 && dead_ms < 600);

    atomic_store(&stop, true);
    pthread_join(storm_thread, NULL);
    assert(atomic_load(&signals) > 1000);
    puts("timeline_send: the artifact survives a signal storm and the deadline holds");
    return 0;
}
