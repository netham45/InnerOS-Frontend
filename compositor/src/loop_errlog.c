/* The event loop of libwayland ends wl_display_run when epoll_wait fails (anything but EINTR/EAGAIN) or when re-arming its timerfd fails, and says
 * nothing: the compositor then tears the guest down with no reason in the log.  --wrap=epoll_wait / --wrap=timerfd_settime (ps5wl executable only)
 * put these two calls on the record, with errno and the state of the descriptor, when -- and only when -- they fail. */
#include "ps5log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>
#if PS5WL_PF
#include "pf.h"
#include <pthread.h>
static _Atomic int pf_epoll_fd = -1;
static pthread_t pf_loop_owner;

void ps5wl_pf_epoll_register(int fd)
{
    pf_loop_owner = pthread_self();
    atomic_store_explicit(&pf_epoll_fd, fd, memory_order_release);
}
#endif

extern int __real_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout);
extern int __real_timerfd_settime(int fd, int flags, const struct itimerspec *new_value, struct itimerspec *old_value);

static atomic_uint reports;

static void report(const char *call, int fd, int err)
{
    if (atomic_fetch_add(&reports, 1) >= 32)
        return;
    struct stat st;
    const int fl = fcntl(fd, F_GETFD);
    const int fl_errno = fl < 0 ? errno : 0;
    const int st_rc = fstat(fd, &st);
    const int st_errno = st_rc < 0 ? errno : 0;
    int open_fds = 0;
    const int table = getdtablesize();
    for (int i = 0; i < table && i < 65536; i++)
        if (fcntl(i, F_GETFD) >= 0)
            open_fds++;
    ps5log("loop-error: %s failed fd=%d errno=%d | fd F_GETFD=%d errno=%d fstat rc=%d errno=%d mode=0%o | open_fds=%d dtablesize=%d",
           call, fd, err, fl, fl_errno, st_rc, st_errno, st_rc == 0 ? (unsigned)st.st_mode : 0u, open_fds, table);
}

int __wrap_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
#if PS5WL_PF
    if (epfd >= 0 &&
        epfd == atomic_load_explicit(&pf_epoll_fd, memory_order_acquire) &&
        pthread_equal(pf_loop_owner, pthread_self())) {
        const int saved_errno = errno;
        ps5pf_thread_cpu_tick(PS5WL_VIDEOOUT_ONLY ? "videoout" : "comp-main");
        errno = saved_errno;
    }
#endif
    const int rc = __real_epoll_wait(epfd, events, maxevents, timeout);
    if (rc < 0 && errno != EINTR && errno != EAGAIN) {
        const int err = errno;
        report("epoll_wait", epfd, err);
        errno = err;
    }
    return rc;
}

int __wrap_timerfd_settime(int fd, int flags, const struct itimerspec *new_value, struct itimerspec *old_value)
{
    const int rc = __real_timerfd_settime(fd, flags, new_value, old_value);
    if (rc < 0) {
        const int err = errno;
        report("timerfd_settime", fd, err);
        errno = err;
    }
    return rc;
}
