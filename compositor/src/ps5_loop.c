#include "ps5_loop.h"

#include "ps5log.h"

#include <errno.h>

const char *ps5_loop_end_name(enum ps5_loop_end end)
{
    switch (end) {
    case PS5_LOOP_QUIT_REQUESTED: return "quit requested";
    case PS5_LOOP_FD_DEAD: return "event loop descriptor dead";
    case PS5_LOOP_RETRIES_EXHAUSTED: return "dispatch kept failing";
    }
    return "unknown";
}

enum ps5_loop_end ps5_loop_run(const struct ps5_loop_ops *ops, atomic_bool *quit)
{
    if (atomic_exchange(quit, false))
        ps5log("loop: a terminate request made before the loop started is ignored (wl_display_run behaved the same)");
    unsigned failures = 0;
    for (;;) {
        ops->flush(ops->ctx);
        const int rc = ops->dispatch(ops->ctx);
        const int err = errno;
        if (atomic_load(quit))
            return PS5_LOOP_QUIT_REQUESTED;
        if (rc == 0) {
            if (failures)
                ps5log("loop: dispatch recovered after %u failure(s)", failures);
            failures = 0;
            continue;
        }
        failures++;
        const bool alive = ops->loop_fd_alive(ops->ctx);
        ps5log("loop: dispatch failed #%u errno=%d loop_fd=%s%s", failures, err, alive ? "valid" : "DEAD",
               alive ? " (timers due in this dispatch may have been dropped if the timerfd re-arm failed)" : "");
        if (!alive)
            return PS5_LOOP_FD_DEAD;
        if (failures >= PS5_LOOP_MAX_FAILURES)
            return PS5_LOOP_RETRIES_EXHAUSTED;
        unsigned ms = 1u << (failures - 1 < 7 ? failures - 1 : 7);
        ops->backoff_ms(ops->ctx, ms < PS5_LOOP_BACKOFF_CAP_MS ? ms : PS5_LOOP_BACKOFF_CAP_MS);
    }
}
