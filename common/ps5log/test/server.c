#include "ps5log.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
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
        else if (!strcmp(command, "quit\n")) break;
    }
    ps5log("goodbye");
    ps5log_flush_wait(200);
    return 0;
}
