#define _GNU_SOURCE
#include "ps5wl_gpud.h"
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
static volatile sig_atomic_t stop;
static void handler(int sig) { (void)sig; stop = 1; }
/* GPUD_HOST_IDLE_PROBE=<path>: 'x' exercises the legacy blocking diagnostic;
 * 'e' arms a readiness check and returns an int32 followed by a readable FD
 * only when pending. The peer acknowledges or closes before cancellation. */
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
            struct ps5wl_gpud_idle_watch *watch = NULL;
            int event_fd = -1;
            int32_t result = byte == 'e' ?
                ps5wl_gpud_resource_ready_v1(fd, &watch, &event_fd) :
                ps5wl_gpud_wait_resource_idle(fd, 1000);
            if (fd >= 0) close(fd);
            bool sent = send(c, &result, sizeof(result), MSG_NOSIGNAL) == sizeof(result);
            if (watch) {
                struct cmsghdr *cm = (struct cmsghdr *)control;
                char tag = 0;
                struct iovec iov = { &tag, 1 };
                struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
                    .msg_control = control, .msg_controllen = sizeof(control) };
                memset(control, 0, sizeof(control));
                cm->cmsg_level = SOL_SOCKET;
                cm->cmsg_type = SCM_RIGHTS;
                cm->cmsg_len = CMSG_LEN(sizeof(int));
                memcpy(CMSG_DATA(cm), &event_fd, sizeof(event_fd));
                if (sent) sent = sendmsg(c, &msg, MSG_NOSIGNAL) == 1;
                close(event_fd);
                if (sent) sent = recv(c, &tag, 1, 0) == 1 && tag == 'c';
                ps5wl_gpud_resource_ready_cancel_v1(watch);
            }
            if (!sent) break;
        }
        close(c);
    }
}
/* GPUD_HOST_TEST_GUEST_CLOCK_BEHIND_NS: a guest whose CLOCK_MONOTONIC is that far behind ours, as the PS5 guest's is behind the GPU's. */
static uint64_t guest_behind_ns;
static uint64_t test_guest_now_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec - guest_behind_ns;
}
int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) { fprintf(stderr, "usage: gpud-host VTEST_PATH RENDER_PATH [--ps5-limits|--require-virgl]\n"); return 2; }
    signal(SIGTERM, handler); signal(SIGINT, handler);
    struct ps5wl_gpud_config config = {.vtest_path = argv[1], .render_path = argv[2]};
    const char *behind = getenv("GPUD_HOST_TEST_GUEST_CLOCK_BEHIND_NS");
    if (behind) {
        guest_behind_ns = strtoull(behind, NULL, 10);
        ps5wl_gpud_set_guest_clock(test_guest_now_ns);
    }
    bool check_virgl = argc == 4 && !strcmp(argv[3], "--require-virgl");
    if (argc == 4 && !check_virgl) {
        if (strcmp(argv[3], "--ps5-limits")) return 2;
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
