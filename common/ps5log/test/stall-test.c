/* A log send can sleep for seconds in the kernel (no free page for a socket buffer).  Wrap send/sendmsg (-Wl,--wrap) so that the server thread's
 * sends sleep and then take only part of what they were given: ps5log() on other threads must not wait for them, and the subscriber must still get
 * every line, whole and in order. */
#define _POSIX_C_SOURCE 200809L
#include "ps5log.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define LINES 900
#define STALL_MS 1500

ssize_t __real_send(int fd, const void *data, size_t size, int flags);
ssize_t __real_sendmsg(int fd, const struct msghdr *message, int flags);
ssize_t __wrap_send(int fd, const void *data, size_t size, int flags);
ssize_t __wrap_sendmsg(int fd, const struct msghdr *message, int flags);

static atomic_int stalls_left, sleeping;
static atomic_uint calls;

static void sleep_ms(unsigned ms) {
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

static size_t stall(size_t size) {
    if (atomic_load(&stalls_left) > 0) {
        atomic_fetch_sub(&stalls_left, 1);
        atomic_store(&sleeping, 1);
        sleep_ms(STALL_MS);
        atomic_store(&sleeping, 0);
    }
    const size_t some = 1 + atomic_fetch_add(&calls, 1) * 37 % 251; /* ends inside lines as often as between them */
    return size < some ? size : some;
}

ssize_t __wrap_send(int fd, const void *data, size_t size, int flags) {
    return __real_send(fd, data, stall(size), flags);
}

ssize_t __wrap_sendmsg(int fd, const struct msghdr *message, int flags) {
    return __real_send(fd, message->msg_iov[0].iov_base, stall(message->msg_iov[0].iov_len), flags);
}

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void line_text(char *out, size_t cap, int i) {
    int n = snprintf(out, cap, "line-%04d-", i);
    for (int k = 0; k < i * 7 % 90 && (size_t)n + 1 < cap; ++k)
        out[n++] = (char)('a' + (i + k) % 26);
    out[n] = 0;
}

static int next_line, broken;
static void *reader(void *arg) {
    FILE *stream = fdopen((int)(intptr_t)arg, "r");
    char got[2048], want[256];
    while (next_line < LINES && fgets(got, sizeof(got), stream)) {
        const char *text = strstr(got, "] t: ");
        line_text(want, sizeof(want), next_line);
        strcat(want, "\n");
        if (got[0] != '[' || !text || strcmp(text + 5, want)) {
            fprintf(stderr, "line %d: got %s", next_line, got);
            broken = 1;
            break;
        }
        ++next_line;
    }
    fclose(stream);
    return NULL;
}

int main(void) {
    const uint16_t port = (uint16_t)(20000 + getpid() % 20000);
    if (ps5log_init("t", port)) return perror("ps5log_init"), 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) || ps5log_wait_client(2000)) return perror("connect"), 1;
    pthread_t thread;
    pthread_create(&thread, NULL, reader, (void *)(intptr_t)fd);

    char text[256];
    int i = 0;
    for (; i < 100; ++i) line_text(text, sizeof(text), i), ps5log("%s", text);
    sleep_ms(1000); /* the backlog is out */
    atomic_store(&stalls_left, 2);
    uint64_t worst = 0;
    int stalled = 0;
    for (uint64_t until = now_ms() + 2 * STALL_MS + 500; now_ms() < until && i < LINES;) {
        stalled += atomic_load(&sleeping);
        line_text(text, sizeof(text), i++);
        const uint64_t begin = now_ms();
        ps5log("%s", text);
        (void)ps5log_room();
        const uint64_t took = now_ms() - begin;
        if (took > worst) worst = took;
        sleep_ms(5);
    }
    while (i < LINES) { line_text(text, sizeof(text), i++); ps5log("%s", text); sleep_ms(1); }
    pthread_join(thread, NULL);
    printf("STALL_TEST_RESULT %s stalled_logs=%d worst_ps5log_ms=%llu lines=%d/%d lost=%llu\n",
           !broken && next_line == LINES && stalled > 0 && worst < 500 ? "PASS" : "FAIL", stalled,
           (unsigned long long)worst, next_line, LINES, ps5log_relay_lost_lines());
    return !(!broken && next_line == LINES && stalled > 0 && worst < 500);
}
