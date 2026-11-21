#define _GNU_SOURCE
#include "ps5wl_gpud.h"
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
static volatile sig_atomic_t stop;
static void handler(int sig) { (void)sig; stop = 1; }
/* GPUD_HOST_IDLE_PROBE=<path>: a test hook for ps5wl_gpud_wait_resource_idle(), which only exists in-process. One byte (+ optionally one SCM_RIGHTS descriptor) in, the
 * function's result (int32, native endian) out. */
static void *idle_probe(void *path)
{
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", (const char *)path);
    unlink(sa.sun_path);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) || listen(l, 4)) return NULL;
    for (;;) {
        int c = accept(l, NULL, NULL);
        if (c < 0) continue;
        for (;;) {
            char byte, control[CMSG_SPACE(sizeof(int))];
            struct iovec iov = { &byte, 1 };
            struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
            int fd = -1;
            if (recvmsg(c, &mh, 0) != 1) break;
            for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(cm), sizeof(int));
            int32_t result = ps5wl_gpud_wait_resource_idle(fd, 1000);
            if (fd >= 0) close(fd);
            if (send(c, &result, sizeof(result), MSG_NOSIGNAL) != sizeof(result)) break;
        }
        close(c);
    }
}
int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) { fprintf(stderr, "usage: gpud-host VTEST_PATH RENDER_PATH [--ps5-limits|--require-virgl]\n"); return 2; }
    signal(SIGTERM, handler); signal(SIGINT, handler);
    struct ps5wl_gpud_config config = {.vtest_path = argv[1], .render_path = argv[2]};
    bool check_virgl = argc == 4 && !strcmp(argv[3], "--require-virgl");
    if (argc == 4 && !check_virgl) {
        if (strcmp(argv[3], "--ps5-limits")) return 2;
        config.host_bytes_per_ctx = UINT64_C(128) * 1024 * 1024;
        config.max_ctx = 2;
    }
    int result = ps5wl_gpud_start(&config);
    if (result) { fprintf(stderr, "gpud start: %d\n", result); return 1; }
    if (check_virgl) {
        /* A native host built without hardware GL must reject the guest
         * profile before it can connect and fall back to software. */
        int preflight = ps5wl_gpud_require_virgl();
        if (preflight != -ENODEV) {
            fprintf(stderr, "virgl preflight unexpectedly accepted: %d\n", preflight);
            ps5wl_gpud_stop(5000);
            return 1;
        }
        fprintf(stderr, "virgl preflight refused unsupported renderer: %d\n", preflight);
        stop = 1;
    }
    if (getenv("GPUD_HOST_IDLE_PROBE")) { pthread_t t; pthread_create(&t, NULL, idle_probe, getenv("GPUD_HOST_IDLE_PROBE")); pthread_detach(t); }
    fprintf(stderr, "gpud ready pid=%ld in-process threads\n", (long)getpid());
    while (!stop) usleep(10000);
    result = ps5wl_gpud_stop(5000);
    return result ? 1 : 0;
}
