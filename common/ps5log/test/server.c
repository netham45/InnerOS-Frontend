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
#ifdef PS5LOG_TEST
void ps5log_test_hold_first(int hold);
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
            /* 600 lines in bursts of 100, paced so a caught-up client keeps up. */
            for (int burst = 0; burst < 6; ++burst) {
                for (int i = 0; i < 100; ++i) ps5log("flood-%03d", burst * 100 + i);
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
#endif
        else if (!strcmp(command, "quit\n")) break;
    }
    ps5log("goodbye");
    ps5log_flush_wait(200);
    return 0;
}
