#define _POSIX_C_SOURCE 200809L
#include "ps5log.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#ifdef PS5LOG_TEST
#include <pthread.h>
void ps5log_test_hold_first(int hold);
unsigned long long ps5log_test_pollout_wakes(void);
void ps5log_test_sndbuf(int bytes);

static void flood_line(int i) {
    if (i % 4 == 0) ps5log("pf flood-%04d", i);
    else ps5log("flood-%04d", i);
}

#define BURST_LINES 450
static atomic_int burst_state; /* 1 running, 2 done */
static unsigned burst_sent;
/* One PF window: header, clock, then 448 thr lines. */
static void burst_line(unsigned i) {
    if (i == 0) ps5log("pf core win w=7");
    else if (i == 1) ps5log("pf core clock w=7");
    else ps5log("pf core thr w=7 i=%03u", i);
}
static void *burst_main(void *unused) {
    (void)unused;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    unsigned next = 0;
    while (next < BURST_LINES) {
        unsigned room = ps5log_room();
        if (!room) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - start.tv_sec >= 5) break; /* the core's PF_HOLD_MS eviction */
            (void)ps5log_wait_room(1, 50);
            continue;
        }
        for (; room && next < BURST_LINES; --room) burst_line(next++);
    }
    burst_sent = next;
    atomic_store(&burst_state, 2);
    return NULL;
}
#endif
static atomic_uint ticks;
static void tick(void) { atomic_fetch_add_explicit(&ticks, 1, memory_order_relaxed); }
static void emergency(int sig) {
    (void)sig;
    static const char message[] = "fatal-signal-test\n";
    ps5log_emergency_write(message, sizeof(message) - 1);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (ps5log_init("host-test", (uint16_t)atoi(argv[1])) != 0) {
        perror("ps5log_init");
        return 1;
    }
    if (ps5log_init("duplicate", 0) != -1 || errno != EALREADY) return 3;
    ps5log_set_tick(tick);
    if (signal(SIGUSR1, emergency) == SIG_ERR) return 4;
    for (int i = 0; i < 300; ++i) ps5log("backlog-%03d", i);
    puts("ready");
    fflush(stdout);
    char command[32];
    while (fgets(command, sizeof(command), stdin)) {
        if (!strcmp(command, "wait-timeout\n")) {
            if (ps5log_wait_client(0) != -1 || errno != ETIMEDOUT) return 5;
            puts("wait-timeout");
            fflush(stdout);
        } else if (!strcmp(command, "wait-ready\n")) {
            if (ps5log_wait_client(50) != 0) return 6;
            puts("wait-ready");
            fflush(stdout);
        } else if (!strcmp(command, "live\n")) ps5log("live-one\nlive-two\n");
        else if (!strcmp(command, "network-lost\n")) {
            /* The PS5 ends listening sockets when its network goes away. */
            for (int fd = 3; fd < 64; ++fd) {
                int listening = 0;
                socklen_t size = sizeof(listening);
                if (!getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &size) && listening)
                    shutdown(fd, SHUT_RDWR);
            }
            puts("network-lost");
            fflush(stdout);
        }
        else if (!strcmp(command, "cpu\n")) {
            struct timespec used;
            clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used);
            printf("cpu %ld\n", (long)used.tv_sec * 1000 + used.tv_nsec / 1000000);
            fflush(stdout);
        }
        else if (!strcmp(command, "emergency\n")) raise(SIGUSR1);
        else if (!strcmp(command, "tick\n")) {
            if (!atomic_load_explicit(&ticks, memory_order_relaxed)) return 7;
            puts("tick");
            fflush(stdout);
        }
        else if (!strcmp(command, "drain\n")) {
            if (ps5log_drain_stderr(NULL, 0)) return 8;
            char long_line[1027];
            memset(long_line, 'x', sizeof(long_line) - 1);
            long_line[sizeof(long_line) - 1] = '\n';
            static const char bracket[] = "[bracketed] normal\n";
            static const char partial[] = "unterminated";
            if (write(STDERR_FILENO, bracket, sizeof(bracket) - 1) != (ssize_t)(sizeof(bracket) - 1) ||
                write(STDERR_FILENO, long_line, sizeof(long_line)) != (ssize_t)sizeof(long_line) ||
                write(STDERR_FILENO, partial, sizeof(partial) - 1) != (ssize_t)(sizeof(partial) - 1))
                return 9;
            close(STDERR_FILENO);
            puts("drain-ready");
            fflush(stdout);
        }
#ifdef PS5LOG_TEST
        else if (!strcmp(command, "hold\n")) ps5log_test_hold_first(1);
        else if (!strcmp(command, "unhold\n")) ps5log_test_hold_first(0);
        else if (!strcmp(command, "flood\n")) {
            /* 1500 lines in bursts of 100, paced so a caught-up client keeps up;
             * every fourth is a PF line so a lap notice can split by kind. */
            for (int burst = 0; burst < 15; ++burst) {
                for (int i = 0; i < 100; ++i) flood_line(burst * 100 + i);
                struct timespec pause = { 0, 40 * 1000000L };
                nanosleep(&pause, NULL);
            }
            ps5log("flood-done");
            puts("flood-ready");
            fflush(stdout);
        }
        else if (!strcmp(command, "lost\n")) {
            printf("lost %llu\n", ps5log_relay_lost_lines());
            fflush(stdout);
        }
        else if (!strncmp(command, "marker ", 7)) {
            ps5log("marker-%d", atoi(command + 7));
        }
        else if (!strcmp(command, "fill\n")) {
            for (int i = 0; i < 700; ++i) ps5log("fill-%03d", i);
            puts("fill-ready");
            fflush(stdout);
        }
        else if (!strcmp(command, "burst\n")) {
            /* The follower's discipline: forward only as ps5log_room() allows. */
            pthread_t thread;
            atomic_store(&burst_state, 1);
            if (pthread_create(&thread, NULL, burst_main, NULL)) return 10;
            pthread_detach(thread);
        }
        else if (!strcmp(command, "burst-naive\n")) {
            for (unsigned i = 0; i < BURST_LINES; ++i) burst_line(i);
        }
        else if (!strcmp(command, "burst-state\n")) {
            if (atomic_load(&burst_state) == 2)
                printf("burst done sent=%u dropped=%u\n", burst_sent, BURST_LINES - burst_sent);
            else
                puts("burst running");
            fflush(stdout);
        }
        else if (!strcmp(command, "wrap\n")) {
            /* Variable-length lines (0..~900 bytes) across several ring wraps. */
            for (int i = 0; i < 3500; ++i) {
                char pad[901];
                size_t n = (size_t)(i * 37) % 900;
                memset(pad, 'a' + i % 26, n);
                pad[n] = '\0';
                ps5log("wrap-%04d %s", i, pad);
                if (i % 100 == 99) {
                    struct timespec pause = { 0, 30 * 1000000L };
                    nanosleep(&pause, NULL);
                }
            }
            ps5log("wrap-done");
            puts("wrap-ready");
            fflush(stdout);
        }
        else if (!strcmp(command, "push\n")) {
            /* 700 KB at once: more than a client with a tiny receive buffer can take. */
            char pad[1000];
            memset(pad, 'p', sizeof(pad) - 1);
            pad[sizeof(pad) - 1] = '\0';
            for (int i = 0; i < 700; ++i) ps5log("push-%03d %.960s", i, pad);
            ps5log("push-done");
            puts("push-ready");
            fflush(stdout);
        }
        else if (!strcmp(command, "smallbuf\n")) ps5log_test_sndbuf(4096);
        else if (!strcmp(command, "pollout\n")) {
            printf("pollout %llu\n", ps5log_test_pollout_wakes());
            fflush(stdout);
        }
#endif
        else if (!strcmp(command, "quit\n")) break;
    }
    ps5log("goodbye");
    ps5log_flush_wait(200);
    return 0;
}
