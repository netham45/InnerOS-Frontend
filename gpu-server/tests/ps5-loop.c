/* Host test of compositor/src/ps5_loop.c.
 * cc -std=gnu11 -Wall -Wextra -Werror -Icommon/ps5log -Icompositor/src -o build/ps5-loop gpu-server/tests/ps5-loop.c compositor/src/ps5_loop.c */
#include "ps5_loop.h"

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static char captured[8192];
void ps5log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(captured);
    vsnprintf(captured + n, sizeof(captured) - n, fmt, ap);
    va_end(ap);
    strncat(captured, "\n", sizeof(captured) - strlen(captured) - 1);
}

static atomic_bool quit;
static struct {
    unsigned dispatches, flushes, backoffs, backoff_total_ms, fail_first, fail_count, quit_at;
    bool fd_alive;
    int fail_errno;
} s;

static void flush(void *c) { (void)c; s.flushes++; }
static int dispatch(void *c)
{
    (void)c;
    s.dispatches++;
    if (s.quit_at && s.dispatches == s.quit_at)
        atomic_store(&quit, true);
    if (s.dispatches >= s.fail_first && s.dispatches < s.fail_first + s.fail_count) {
        errno = s.fail_errno;
        return -1;
    }
    errno = 0;
    return 0;
}
static bool alive(void *c) { (void)c; return s.fd_alive; }
static void backoff(void *c, unsigned ms) { (void)c; s.backoffs++; s.backoff_total_ms += ms; }

static const struct ps5_loop_ops ops = { NULL, flush, dispatch, alive, backoff };

static void reset(void) { memset(&s, 0, sizeof(s)); captured[0] = '\0'; atomic_store(&quit, false); s.fd_alive = true; }

int main(void)
{
    /* the loop survives a forced dispatch error without spinning: 3 failures, back-off 1+2+4 ms, then recovers and ends on the quit request */
    reset();
    s.fail_first = 2; s.fail_count = 3; s.fail_errno = EBADF; s.quit_at = 10;
    assert(ps5_loop_run(&ops, &quit) == PS5_LOOP_QUIT_REQUESTED);
    assert(s.backoffs == 3 && s.backoff_total_ms == 1 + 2 + 4);
    assert(strstr(captured, "dispatch failed #1 errno=9 loop_fd=valid") && strstr(captured, "recovered after 3 failure(s)"));
    assert(s.dispatches == 10 && s.flushes == 10);

    /* a dead loop descriptor is logged and ends the loop at the first failure (no retries) */
    reset();
    s.fail_first = 1; s.fail_count = 1000; s.fail_errno = EBADF; s.fd_alive = false;
    assert(ps5_loop_run(&ops, &quit) == PS5_LOOP_FD_DEAD);
    assert(s.dispatches == 1 && s.backoffs == 0 && strstr(captured, "loop_fd=DEAD"));

    /* a dispatch that never recovers is bounded: PS5_LOOP_MAX_FAILURES attempts, back-off capped, then a logged end */
    reset();
    s.fail_first = 1; s.fail_count = 1000; s.fail_errno = ENOMEM;
    assert(ps5_loop_run(&ops, &quit) == PS5_LOOP_RETRIES_EXHAUSTED);
    assert(s.dispatches == PS5_LOOP_MAX_FAILURES && s.backoffs == PS5_LOOP_MAX_FAILURES - 1);
    assert(s.backoff_total_ms == 1 + 2 + 4 + 8 + 16 + 32 + 64 + 100u * (PS5_LOOP_MAX_FAILURES - 1 - 7));

    /* a quit request made before the loop starts is cleared and logged; a quit during a failing dispatch wins */
    reset();
    atomic_store(&quit, true);
    s.quit_at = 3;
    assert(ps5_loop_run(&ops, &quit) == PS5_LOOP_QUIT_REQUESTED && s.dispatches == 3);
    assert(strstr(captured, "terminate request made before the loop started"));
    reset();
    s.fail_first = 1; s.fail_count = 5; s.fail_errno = EIO; s.quit_at = 2;
    assert(ps5_loop_run(&ops, &quit) == PS5_LOOP_QUIT_REQUESTED && s.dispatches == 2 && s.backoffs == 1);

    puts("PASS");
    return 0;
}
