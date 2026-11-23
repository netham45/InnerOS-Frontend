/* Guest probe for the Firefox/glibc abort "The futex facility returned an unexpected error code."
 *
 * glibc's sem_timedwait()/sem_wait()/pthread_cond_* abort when the futex syscall returns anything but 0/EAGAIN/EINTR/ETIMEDOUT.
 * Firefox's accelerated canvas waits on process-shared semaphores that live in memfd shared memory (mapped in two processes), so every
 * case here issues the raw FUTEX_WAIT_BITSET the glibc path uses against a word in exactly such memory and prints the errno.
 *
 *   cc -O2 -static -o futex-shared futex-shared.c            run: ./futex-shared        exit 0 = every case returned an allowed errno
 *
 * Cases: private anon / shared anon / memfd shared RW (same process, forked child, fd inherited, child-first-touch) / memfd read-only
 * mapping (FUTEX_WAIT only needs read access) / /dev/shm file / wake round trips across the two processes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static long fwait(uint32_t *addr, uint32_t val, long timeout_ms, int priv, int realtime)
{
    struct timespec ts;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + (uint64_t)timeout_ms * 1000000ull;
    ts.tv_sec += ns / 1000000000ull;
    ts.tv_nsec = ns % 1000000000ull;
    int op = FUTEX_WAIT_BITSET | (priv ? FUTEX_PRIVATE_FLAG : 0) | (realtime ? FUTEX_CLOCK_REALTIME : 0);
    long r = syscall(SYS_futex, addr, op, val, &ts, NULL, FUTEX_BITSET_MATCH_ANY);
    return r < 0 ? -errno : r;
}

static void check(const char *what, long got, long want_a, long want_b)
{
    int ok = got == want_a || got == want_b;
    if (!ok && (got == 0 || got == -EAGAIN || got == -ETIMEDOUT || got == -EINTR)) ok = 0;   /* a legal errno, but not the one this case must give */
    printf("%-58s %6ld (%s)  %s\n", what, got, got < 0 ? strerror((int)-got) : "woken", ok ? "ok" : "FAIL");
    if (!ok) failures++;
}

static void value_cases(const char *name, uint32_t *w, int priv)
{
    char buf[160];
    if (*w != 5) *w = 5;               /* (a read-only mapping is pre-set through its RW twin) */
    for (int rt = 0; rt < 2; rt++) {
        snprintf(buf, sizeof buf, "%s: value mismatch -> EAGAIN (%s clock)", name, rt ? "REALTIME" : "MONOTONIC");
        check(buf, fwait(w, 7, 50, priv, rt), -EAGAIN, -EAGAIN);
        snprintf(buf, sizeof buf, "%s: value match, 20 ms timeout -> ETIMEDOUT (%s clock)", name, rt ? "REALTIME" : "MONOTONIC");
        check(buf, fwait(w, 5, 20, priv, rt), -ETIMEDOUT, -ETIMEDOUT);
    }
}

static void *map_fd(int fd, int prot)
{
    void *p = mmap(NULL, 4096, prot, MAP_SHARED, fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* a forked child maps `fd` itself, waits on the word, the parent wakes it */
static void cross_process(const char *name, int fd, int child_touches_first)
{
    uint32_t *pw = map_fd(fd, PROT_READ | PROT_WRITE);
    if (!pw) { printf("%s: mmap failed %s\n", name, strerror(errno)); failures++; return; }
    atomic_store(pw, 1);
    int pfd[2];
    if (pipe(pfd)) return;
    pid_t pid = fork();
    if (pid == 0) {
        uint32_t *cw = map_fd(fd, PROT_READ | PROT_WRITE);
        if (!cw) _exit(100);
        if (child_touches_first) (void)atomic_load(cw);
        char c = 1;
        if (write(pfd[1], &c, 1) != 1) _exit(101);
        long r = fwait(cw, 1, 2000, 0, 1);         /* what sem_timedwait(pshared) does */
        _exit(r == 0 ? 0 : (r == -EAGAIN ? 1 : (r == -ETIMEDOUT ? 2 : 3 + (int)(-r & 0x7f))));
    }
    char c;
    if (read(pfd[0], &c, 1) != 1) return;
    usleep(100000);                                  /* the child is blocked in the futex by now */
    atomic_store(pw, 2);
    long wk = syscall(SYS_futex, pw, FUTEX_WAKE, 1, NULL, NULL, 0);
    int st = 0;
    waitpid(pid, &st, 0);
    char buf[160];
    snprintf(buf, sizeof buf, "%s: parent FUTEX_WAKE reports woken waiters", name);
    check(buf, wk, 1, 1);
    snprintf(buf, sizeof buf, "%s: child's FUTEX_WAIT_BITSET result (0=woken)", name);
    long cr = WIFEXITED(st) ? WEXITSTATUS(st) : -999;
    check(buf, cr == 0 ? 0 : -cr, 0, 0);
    if (cr >= 3 && cr < 130) printf("   child errno = %ld (%s)\n", cr - 3, strerror((int)(cr - 3)));
    munmap(pw, 4096);
}

int main(void)
{
    /* the same shapes glibc/Firefox use */
    uint32_t *w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    value_cases("private anon (FUTEX_PRIVATE)", w, 1);
    value_cases("private anon (shared futex op)", w, 0);
    w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    value_cases("shared anon", w, 0);

    int fd = memfd_create("mozilla-ipc", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 65536)) { perror("memfd"); return 2; }
    w = map_fd(fd, PROT_READ | PROT_WRITE);
    value_cases("memfd shared RW", w, 0);
    uint32_t *ro = map_fd(fd, PROT_READ);
    *w = 5;
    value_cases("memfd shared read-only mapping", ro, 0);
    /* a page nobody touched yet */
    uint32_t *fresh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 8192);
    check("memfd shared RW, untouched page: value 0 == 0, 20 ms -> ETIMEDOUT", fwait(fresh, 0, 20, 0, 1), -ETIMEDOUT, -ETIMEDOUT);
    check("memfd shared RW, untouched page: value mismatch -> EAGAIN", fwait(fresh, 9, 20, 0, 1), -EAGAIN, -EAGAIN);
    close(fd);

    int sfd = open("/dev/shm/futex-shared-probe", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (sfd >= 0) {
        unlink("/dev/shm/futex-shared-probe");
        if (!ftruncate(sfd, 65536)) { w = map_fd(sfd, PROT_READ | PROT_WRITE); value_cases("/dev/shm file shared RW", w, 0); }
        close(sfd);
    }

    fd = memfd_create("mozilla-ipc-x", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 65536)) { perror("memfd"); return 2; }
    cross_process("memfd, fork, child maps+touches first", fd, 1);
    cross_process("memfd, fork, child maps, no touch before wait", fd, 0);
    close(fd);

    /* many short timed waits in a row, the semaphore pattern */
    fd = memfd_create("mozilla-ipc-y", MFD_CLOEXEC);
    if (fd >= 0 && !ftruncate(fd, 4096)) {
        w = map_fd(fd, PROT_READ | PROT_WRITE);
        *w = 0;
        long bad = 0, first_bad = 0;
        for (int i = 0; i < 2000; i++) {
            long r = fwait(w, 0, 1, 0, 1);
            if (r != -ETIMEDOUT) { bad++; if (!first_bad) first_bad = r; }
        }
        char buf[120];
        snprintf(buf, sizeof buf, "2000 x 1 ms timed waits on one shared word: unexpected results = %ld", bad);
        printf("%-58s first=%ld  %s\n", buf, first_bad, bad ? "FAIL" : "ok");
        if (bad) failures++;
    }
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
