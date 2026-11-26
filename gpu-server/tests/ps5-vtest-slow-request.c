/* Host-only wire test of the PS5 slow-request instrumentation.
 * Build gpud-host with -DPS5WL_GPUD_SLOW_REQUEST=1, then:
 * cc -std=gnu11 -O2 -Wall -Wextra -o \"$HOME/lkl-kernel/build/GpuSlowRequestsM-test\" gpu-server/tests/ps5-vtest-slow-request.c
 * \"$HOME/lkl-kernel/build/GpuSlowRequestsM-test\" build/gpud/host/gpud-host
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int send_all(int fd, const void *data, size_t length)
{
    const char *p = data;
    while (length) {
        ssize_t n = send(fd, p, length, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        length -= (size_t)n;
        p += n;
    }
    return 0;
}

static int receive_all(int fd, void *data, size_t length)
{
    char *p = data;
    while (length) {
        ssize_t n = recv(fd, p, length, 0);
        if (n <= 0) return -1;
        length -= (size_t)n;
        p += n;
    }
    return 0;
}

static int ping(int fd)
{
    uint32_t command[2] = {0, 10}, reply[2];
    return send_all(fd, command, sizeof(command)) ||
           receive_all(fd, reply, sizeof(reply)) || reply[0] || reply[1] != 10;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s gpud-host\n", argv[0]);
        return 2;
    }
    char dir[256], vtest[300], render[300];
    const char *home = getenv("HOME");
    if (!home || snprintf(dir, sizeof(dir), "%s/lkl-kernel/build/GpuSlowRequestsM-XXXXXX", home) >= (int)sizeof(dir) || !mkdtemp(dir)) {
        perror("mkdtemp ~/lkl-kernel/build");
        return 2;
    }
    snprintf(vtest, sizeof(vtest), "%s/vtest", dir);
    snprintf(render, sizeof(render), "%s/render", dir);
    int logs[2];
    if (pipe(logs)) { perror("pipe"); rmdir(dir); return 2; }
    pid_t server = fork();
    if (server == 0) {
        close(logs[0]);
        dup2(logs[1], STDERR_FILENO);
        close(logs[1]);
        execl(argv[1], argv[1], vtest, render, (char *)NULL);
        _exit(127);
    }
    close(logs[1]);
    if (server < 0) { perror("fork"); close(logs[0]); rmdir(dir); return 2; }
    int client = -1, failed = 0, phase = 0;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlen(vtest) >= sizeof(address.sun_path)) failed = 1;
    else strcpy(address.sun_path, vtest);
    for (int attempt = 0; !failed && attempt < 100; ++attempt) {
        client = socket(AF_UNIX, SOCK_STREAM, 0);
        if (client >= 0 && !connect(client, (struct sockaddr *)&address, sizeof(address))) break;
        if (client >= 0) close(client);
        client = -1;
        struct timespec delay = {0, 50000000};
        nanosleep(&delay, NULL);
    }
    if (client < 0) failed = 1;
    else phase = 1; /* connected */
    if (!failed) {
        struct timeval timeout = {.tv_sec = 5};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        const char name[] = "slow-request-test";
        uint32_t create[] = {sizeof(name), 8};
        uint32_t version[] = {1, 11, 4};
        uint32_t response[3];
        failed = send_all(client, create, sizeof(create)) ||
                 send_all(client, name, sizeof(name)) ||
                 send_all(client, version, sizeof(version)) ||
                 receive_all(client, response, sizeof(response)) ||
                 response[0] != 1 || response[1] != 11 || response[2] != 4;
        if (!failed) { phase = 2; failed = ping(client); }
        if (!failed) phase = 3; /* fast PING answered */
        /* Partial header: only this request must wait >1s in socket poll. */
        if (!failed) {
            const uint32_t zero = 0, command = 10;
            struct timespec delay = {1, 200000000};
            failed = send_all(client, &zero, sizeof(zero));
            if (!failed) nanosleep(&delay, NULL);
            failed = failed || send_all(client, &command, sizeof(command));
            if (!failed) {
                uint32_t response[2];
                failed = receive_all(client, response, sizeof(response)) ||
                         response[0] || response[1] != 10;
            }
        }
        if (!failed) phase = 4; /* fragmented PING answered */
        if (!failed) { failed = ping(client); if (!failed) phase = 5; }
        close(client);
    }
    kill(server, SIGTERM);
    int status = 0;
    waitpid(server, &status, 0);
    char log[65536];
    size_t used = 0;
    ssize_t n;
    while (used < sizeof(log) - 1 && (n = read(logs[0], log + used, sizeof(log) - 1 - used)) > 0)
        used += (size_t)n;
    close(logs[0]);
    log[used] = 0;
    char *raw_log = strdup(log);
    unsigned slow_lines = 0;
    uint64_t wall = 0, cpu = 0, socket_wait = 0;
    for (char *line = strtok(log, "\n"); line; line = strtok(NULL, "\n")) {
        if (!strstr(line, "gpud vtest slow-request ")) continue;
        ++slow_lines;
        unsigned long long w = 0, c = 0, s = 0;
        char *wall_field = strstr(line, "wall_ns="), *cpu_field = strstr(line, "cpu_ns=");
        char *wait_field = strstr(line, "socket_wait_ns=");
        if (!strstr(line, "cmd=10/PING_PROTOCOL_VERSION") ||
            !strstr(line, "resource=unknown") || !strstr(line, "phase=partial-request-socket-wait") ||
            !wall_field || !cpu_field || !wait_field ||
            sscanf(wall_field, "wall_ns=%llu", &w) != 1 ||
            sscanf(cpu_field, "cpu_ns=%llu", &c) != 1 ||
            sscanf(wait_field, "socket_wait_ns=%llu", &s) != 1) failed = 1;
        wall = w; cpu = c; socket_wait = s;
    }
    if (slow_lines != 1 || wall <= 1000000000ull || cpu >= wall ||
        socket_wait <= 1000000000ull) failed = 1;
    unlink(vtest);
    unlink(render);
    rmdir(dir);
    if (failed) {
        fprintf(stderr, "slow-request host wire test failed: phase=%d errno=%d lines=%u wall_ns=%llu cpu_ns=%llu socket_wait_ns=%llu status=%d\n",
                phase, errno, slow_lines, (unsigned long long)wall, (unsigned long long)cpu,
                (unsigned long long)socket_wait, status);
        fprintf(stderr, "captured gpud stderr:\n%s\n", raw_log ? raw_log : "(capture unavailable)");
        free(raw_log);
        return 1;
    }
    free(raw_log);
    puts("slow-request host wire test passed: exactly one slow PING, fast PINGs silent");
    return 0;
}
