/* Host test of compositor/src/loop_errlog.c: a closed epoll fd and a bad timerfd are reported with errno and fd state; success paths are silent.
 * cc -std=gnu11 -Wall -Wextra -Werror -Icommon/ps5log -Wl,--wrap=epoll_wait,--wrap=timerfd_settime -o build/loop-errlog gpu-server/tests/loop-errlog.c compositor/src/loop_errlog.c */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

static char captured[4096];
void ps5log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(captured);
    vsnprintf(captured + n, sizeof(captured) - n, fmt, ap);
    va_end(ap);
    strncat(captured, "\n", sizeof(captured) - strlen(captured) - 1);
}

int main(void)
{
    struct epoll_event ev[2];
    int ep = epoll_create1(0);
    assert(ep >= 0);
    assert(epoll_wait(ep, ev, 2, 0) == 0);                 /* timeout: silent */
    int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec its = { .it_value = { .tv_nsec = 1000000 } };
    assert(timerfd_settime(tfd, 0, &its, NULL) == 0);      /* success: silent */
    assert(captured[0] == '\0');

    close(ep);
    errno = 0;
    assert(epoll_wait(ep, ev, 2, 0) < 0 && errno == EBADF);   /* errno survives the wrapper */
    assert(strstr(captured, "loop-error: epoll_wait failed") && strstr(captured, "errno=9") && strstr(captured, "F_GETFD=-1 errno=9"));
    captured[0] = '\0';
    errno = 0;
    assert(timerfd_settime(9999, 0, &its, NULL) < 0 && errno == EBADF);
    assert(strstr(captured, "loop-error: timerfd_settime failed fd=9999 errno=9"));
    puts("PASS");
    return 0;
}
