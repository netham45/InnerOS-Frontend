/* SPDX-License-Identifier: MIT */
#ifndef PS5WL_TIMELINE_SEND_H
#define PS5WL_TIMELINE_SEND_H

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <time.h>

/* One deadline for the entire CPU artifact, not a fresh timeout per row.  A signal (EINTR from send or from the poll that waits for room) is not a failure: the loop
 * goes round again with the time that is left, so a process that is signalled often neither drops the artifact nor waits longer than the deadline. */
static inline bool timeline_send(int fd, const char *data, size_t length, uint64_t deadline_ns)
{
    const uint64_t second = UINT64_C(1000000000);

    while (length) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * second + (uint64_t)ts.tv_nsec;
        if (now >= deadline_ns) return false;
        ssize_t n = send(fd, data, length, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            data += n;
            length -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            unsigned wait_ms = (unsigned)((deadline_ns - now + 999999) / 1000000);
            const int ready = poll(&pfd, 1, (int)wait_ms);
            if (ready < 0 && errno == EINTR) continue;   /* the top of the loop re-reads the clock: the deadline is kept */
            if (ready <= 0) return false;
        } else {
            return false;
        }
    }
    return true;
}

#endif
