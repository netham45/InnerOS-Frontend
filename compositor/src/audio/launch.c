/* SPDX-License-Identifier: MIT */
#include "audio.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <unistd.h>
#ifdef PS5WL_PS5
#include "ps5log.h"
#define launch_log(...) ps5log(__VA_ARGS__)
#else
#define launch_log(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif
int ps5wl_pulse_autostart(void) {
    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe < 0) return -1;
    struct sockaddr_un native = {.sun_family = AF_UNIX};
    strcpy(native.sun_path, "/system_tmp/pulse/native");
    int rc = connect(probe, (struct sockaddr *)&native, sizeof(native));
    int saved = errno;
    close(probe);
    if (!rc) { launch_log("pulse: daemon already listening"); return 0; }
    if (saved != ENOENT && saved != ECONNREFUSED) return -1;
    const char *path = "/data/ps5wl/ps5wl-pulse.elf";
    struct stat st;
    if (stat(path, &st) < 0) {
        /* tools/ps5ctl run/upload path, before installing the bundled app. */
        path = "/data/pldmgr/payloads/ps5wl-pulse/ps5wl-pulse.elf";
        if (stat(path, &st) < 0) { launch_log("pulse: payload not installed"); return -1; }
    }
    char request[256];
    int length = snprintf(request, sizeof(request), "file:%s\n", path);
    if (length < 0 || (size_t)length >= sizeof(request)) return -1;
    struct sockaddr_in loader = {.sin_family = AF_INET, .sin_port = htons(9021),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, O_NONBLOCK);
    rc = connect(fd, (struct sockaddr *)&loader, sizeof(loader));
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    struct pollfd pfd = {fd, POLLOUT, 0};
    if (poll(&pfd, 1, 500) <= 0) { close(fd); return -1; }
    int error = 0;
    socklen_t size = sizeof(error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) { close(fd); return -1; }
    size_t sent = 0;
    while (sent < (size_t)length) {
        ssize_t n = send(fd, request + sent, (size_t)length - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return -1; }
        sent += (size_t)n;
    }
    shutdown(fd, SHUT_WR);
    close(fd);
    launch_log("pulse: requested elfldr start %s (no fork)", path);
    return 0;
}
