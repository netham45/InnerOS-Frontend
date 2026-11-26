#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>

/* POSIX waitid for the payload SDK, whose sys/wait.h declares it but whose
 * libc does not export it (libkernel_web.so only). Built on wait4, which the
 * SDK provides. WEXITED is required; WNOWAIT, WSTOPPED, WCONTINUED and
 * WTRAPPED need kernel support wait4 lacks and fail with EINVAL, never
 * silently reap.
 */
int waitid(idtype_t idtype, id_t id, siginfo_t *info, int options) {
    if (info == NULL || !(options & WEXITED) ||
        (options & ~(WEXITED | WNOHANG))) {
        errno = EINVAL;
        return -1;
    }
    pid_t target;
    switch (idtype) {
    case P_PID:  target = (pid_t)id; break;
    case P_PGID: target = id == 0 ? 0 : -(pid_t)id; break;
    case P_ALL:  target = -1; break;
    default:     errno = EINVAL; return -1;
    }
    int status = 0;
    pid_t pid;
    do {
        pid = wait4(target, &status, options & WNOHANG, NULL);
    } while (pid < 0 && errno == EINTR);
    if (pid < 0)
        return -1;
    memset(info, 0, sizeof *info);
    if (pid == 0)
        return 0;
    info->si_signo = SIGCHLD;
    info->si_pid = pid;
    if (WIFEXITED(status)) {
        info->si_code = CLD_EXITED;
        info->si_status = WEXITSTATUS(status);
    } else {
        info->si_code = WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED;
        info->si_status = WTERMSIG(status);
    }
    return 0;
}
