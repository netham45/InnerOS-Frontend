#ifndef PS5WL_PS5_LOOP_H
#define PS5WL_PS5_LOOP_H
/* The compositor's own replacement for wl_display_run.  libwayland's loop returns when wl_event_loop_dispatch() fails (epoll_wait or its timerfd re-arm)
 * and says nothing; this loop ends only on a quit request or on a failure it has logged, and it never spins on a failing dispatch. */
#include <stdatomic.h>
#include <stdbool.h>

enum ps5_loop_end {
    PS5_LOOP_QUIT_REQUESTED = 1,   /* the quit flag was set (every wl_display_terminate call sets it) */
    PS5_LOOP_FD_DEAD,              /* dispatch failed and the loop's own descriptor is no longer valid */
    PS5_LOOP_RETRIES_EXHAUSTED,    /* dispatch kept failing through the whole bounded back-off */
};

struct ps5_loop_ops {
    void *ctx;
    void (*flush)(void *ctx);              /* wl_display_flush_clients */
    int (*dispatch)(void *ctx);            /* wl_event_loop_dispatch(loop, -1): 0, or -1 with errno set */
    bool (*loop_fd_alive)(void *ctx);      /* fcntl(wl_event_loop_get_fd(loop), F_GETFD) >= 0 */
    void (*backoff_ms)(void *ctx, unsigned ms);
};

#define PS5_LOOP_MAX_FAILURES 20u     /* consecutive failed dispatches before giving up: 1+2+4+...+64 then 100 ms each of back-off */
#define PS5_LOOP_BACKOFF_CAP_MS 100u

/* Runs until quit or a logged end.  *quit is cleared on entry (as wl_display_run's run=true did), a request that was already pending is logged. */
enum ps5_loop_end ps5_loop_run(const struct ps5_loop_ops *ops, atomic_bool *quit);
const char *ps5_loop_end_name(enum ps5_loop_end end);

#endif
