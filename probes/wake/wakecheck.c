/* lklfb-wakecheck: cross-process wake + reply timing (system payload <-> BigApp or system payload).
 *
 * Roles are compile-time (-DWC_SENDER | -DWC_WAITER, plus -DWC_BIGAPP for the waiter injected as a BigApp
 * by the launcher diagnostic driver).  Setup follows ps5_wayland's compositor/vkcube arrangement: the waiter
 * (the "compositor" side) creates a 16 KiB SHM_ANON object and listens on an AF_UNIX socket under /system_tmp;
 * the sender (the "client" payload) connects and receives the fd by SCM_RIGHTS.  Wake primitive = the LKL
 * runtime's runner_notify protocol on the shared page: store mailbox, fetch_add(seq, release), seq_cst fence,
 * UMTX_OP_WAKE only if sleepers != 0; consumer: load seq, sleepers++, re-check, UMTX_OP_WAIT_UINT(seq),
 * sleepers--.  Phase 1 = shared-umtx wake (alternating wake count 1 / INT_MAX); phase 2 = the same
 * exchange over the AF_UNIX socket (blocking read, kernel SO_RCVTIMEO).
 *
 * No spinning, no polling, no priority/affinity changes, no fork, no calls on other processes.  Per-iteration
 * records are kept in memory and served once over a TCP port after the run (ps5log's ring is only 256 lines). */
#include "ps5log.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/cpuset.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/umtx.h>
#include <sys/un.h>

#if defined(WC_SENDER) == defined(WC_WAITER)
#error define exactly one of WC_SENDER, WC_WAITER
#endif

/* Embedded so probe_ban.py can recognise the (user-approved) wake test. */
static const char wc_marker[] __attribute__((used)) = "lklfb-wakecheck";

#ifndef WC_ITERS
#define WC_ITERS 2000
#endif
#define WC_PAGE 16384UL
#define WC_SOCK "/system_tmp/ps5wl-wakecheck.sock"
#define WC_PACE_NS 2000000L       /* sender sleeps 2 ms between iterations: waiter is truly blocked */
#define WC_WAITER_TIMEOUT_NS 50000000L
#define WC_REPLY_TIMEOUT_NS 200000000L
#define WC_WATCHDOG_S 85
#define WC_HARD_S 25
#define WC_RENDEZVOUS_S 45
#define WC_STOP UINT64_MAX

/* Wake direction (WC_SENDER wakes, WC_WAITER sleeps) is independent of who creates the shm object and listens on the socket
 * (the listener, default = the waiter).  Case B (BigApp wakes a system thread) keeps the BigApp as the shm creator, the
 * direction proven on the console: -DWC_SENDER -DWC_LISTENER -DWC_BIGAPP, with the system waiter -DWC_CONNECTOR. */
#if (defined(WC_WAITER) && !defined(WC_CONNECTOR)) || (defined(WC_SENDER) && defined(WC_LISTENER))
#define WC_IS_LISTENER 1
#endif
#ifdef WC_SENDER
#define WC_LOGPORT 9542
#define WC_DUMPPORT 9544
#ifdef WC_BIGAPP
#define WC_ROLE "sender-big"
#else
#define WC_ROLE "sender"
#endif
#else
#define WC_LOGPORT 9541
#define WC_DUMPPORT 9543
#ifdef WC_BIGAPP
#define WC_ROLE "waiter-big"
#elif defined(WC_CONNECTOR)
#define WC_ROLE "waiter-sysc"
#else
#define WC_ROLE "waiter-sys"
#endif
#endif

struct ps5_app_info { uint32_t app_id; uint64_t unknown1; char title_id[14]; char unknown2[0x3c]; };
int sceKernelGetAppInfo(pid_t, struct ps5_app_info *);
int sceKernelGetCurrentCpu(void) __attribute__((weak));
int sceSystemServiceLoadExec(const char *, const char **);

struct shared {
    _Alignas(64) _Atomic uint32_t fwd_seq;
    _Atomic uint32_t fwd_sleepers;
    _Alignas(64) _Atomic uint32_t rev_seq;
    _Atomic uint32_t rev_sleepers;
    _Alignas(64) uint64_t m_iter, m_t_pub;               /* sender -> waiter mailbox */
    _Alignas(64) uint64_t r_iter, r_t_pub;               /* waiter -> sender mailbox */
};

struct wrec { uint64_t t_arm, t_entry, t_obs, t_rep_pub, t_rep_ret; int32_t wait_rc; uint32_t seq0, seq1, cpu, rep_sleepers, timeouts, sender_iter; };
struct srec { uint64_t t_pub, t_wake_ret, t_reply_obs; int32_t wake_rc; uint32_t sleepers, wake_n, cpu, reply_ok, reply_timeouts; int32_t reply_wait_rc; };
struct msg { uint64_t iter, t; };

static struct shared *sh;
static int sock = -1;
static unsigned char *records[2];            /* [phase] */

static inline uint64_t tsc(void) { unsigned a, d; __asm__ volatile("lfence; rdtsc" : "=a"(a), "=d"(d)::"memory"); return ((uint64_t)d << 32) | a; }
static inline uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec; }
static uint32_t cpu_now(void) { return sceKernelGetCurrentCpu ? (uint32_t)sceKernelGetCurrentCpu() : 0xffffffffu; }

/* Raw umtx syscall: the exact shape of the hardware-proven probes/lkl/umtx.c. */
static long umtx_op(void *addr, int op, unsigned long val, long timeout_ns) {
    struct timespec t = { timeout_ns / 1000000000L, timeout_ns % 1000000000L };
    long r;
    unsigned char bad;
    register long r10 __asm__("r10") = 0;
    register long r8 __asm__("r8") = timeout_ns ? (long)&t : 0;
    __asm__ volatile("syscall; setc %1" : "=a"(r), "=qm"(bad)
        : "a"((long)SYS__umtx_op), "D"((long)addr), "S"((long)op), "d"(val), "r"(r10), "r"(r8)
        : "rcx", "r11", "memory");
    return bad ? -r : r;
}

/* Direct (non-ring) breadcrumbs: written by write()/send() on the log sockets, so they survive a stuck ps5log. */
static volatile size_t progress_phase, progress_iter;
static void crumb(const char *fmt, size_t a, size_t b) {
    char line[96];
    int n = snprintf(line, sizeof(line), fmt, a, b);
    if (n > 0) ps5log_emergency_write(line, (size_t)n);
}
static void terminate(int status) {
    char line[32];
    int n = snprintf(line, sizeof(line), "EXIT %d\n", status);
    ps5log_emergency_write(line, (size_t)n);
#ifdef WC_BIGAPP
    /* A BigApp exits only through the lifecycle request (never raw _exit). Retry nothing: if it does not
     * leave, the shipping close (ps5wl-close.elf) is the guaranteed stop. */
    sceSystemServiceLoadExec("exit", NULL);
    for (;;) pause();
#else
    _exit(status);
#endif
}
static volatile sig_atomic_t abort_run;
/* Soft stop first (loops see abort_run within one bounded wait, partial records are still served), hard exit later. */
static void watchdog(int sig) {
    (void)sig;
    if (!abort_run) {
        static const char line[] = "WATCHDOG soft stop: aborting the run, serving partial records\n";
        abort_run = 1;
        ps5log_emergency_write(line, sizeof(line) - 1);
        crumb("WATCHDOG progress phase=%zu iter=%zu\n", progress_phase, progress_iter);
        alarm(WC_HARD_S);
        return;
    }
    terminate(124);
}

static void set_timeout(int fd, int which, long ns) {
    struct timeval tv = { ns / 1000000000L, (ns % 1000000000L) / 1000 };
    setsockopt(fd, SOL_SOCKET, which, &tv, sizeof(tv));
}
static int full(int fd, void *p, size_t n, int sending) {
    while (n) {
        ssize_t r = sending ? write(fd, p, n) : read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p = (char *)p + r; n -= (size_t)r;
    }
    return 0;
}
#ifdef WC_IS_LISTENER
static int sendfd(int s, int fd, uint64_t magic) {
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec i = { &magic, sizeof(magic) };
    struct msghdr m = { .msg_iov = &i, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    return sendmsg(s, &m, 0) == (ssize_t)sizeof(magic) ? 0 : -1;
}
#endif
#ifndef WC_IS_LISTENER
static int recvfd(int s) {
    char control[CMSG_SPACE(sizeof(int))] = {0};
    uint64_t magic = 0;
    struct iovec i = { &magic, sizeof(magic) };
    struct msghdr m = { .msg_iov = &i, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    int fd = -1;
    ssize_t n = recvmsg(s, &m, 0);
    struct cmsghdr *c = n == (ssize_t)sizeof(magic) ? CMSG_FIRSTHDR(&m) : NULL;
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len >= CMSG_LEN(sizeof(int)) &&
        !(m.msg_flags & MSG_CTRUNC))
        memcpy(&fd, CMSG_DATA(c), sizeof(fd));
    return magic == 0x77616b6563686b31ULL ? fd : -1;
}
#endif

static void describe(void) {
    struct ps5_app_info info = {0};
    int rc = sceKernelGetAppInfo(getpid(), &info);
    cpuset_t mask;
    unsigned long bits = 0;
    CPU_ZERO(&mask);
    int arc = cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, sizeof(mask), &mask);
    for (int c = 0; c < 64; c++) if (CPU_ISSET(c, &mask)) bits |= 1UL << c;
    ps5log("BEGIN %s pid=%d ppid=%d uid=%d euid=%d page=%d appinfo_rc=%d app_id=0x%x title=%.14s affinity_rc=%d mask=0x%lx iters=%d",
        WC_ROLE, getpid(), getppid(), getuid(), geteuid(), getpagesize(), rc, info.app_id, info.title_id, arc, bits, WC_ITERS);
    ps5log("INFO thread priority/policy not read (no rtprio call by design): UNKNOWN");
}

static int dump_listener = -1;
/* Bound before the run so a pull can connect early (kernel backlog); records are served once at the end. */
static int dump_open(void) {
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_len = sizeof(a), .sin_family = AF_INET, .sin_port = htons(WC_DUMPPORT),
        .sin_addr.s_addr = htonl(INADDR_ANY) };
    int one = 1;
    if (l < 0) return -1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(l, (void *)&a, sizeof(a)) || listen(l, 1)) { ps5log("FAIL dump listen errno=%d", errno); close(l); return -1; }
    dump_listener = l;
    ps5log("DUMP listening tcp port %d", WC_DUMPPORT);
    return 0;
}
static int dump(const char *summary_name, size_t phase_bytes[2], size_t rec_size) {
    int l = dump_listener;
    if (l < 0) return -1;
    ps5log("DUMP %s record_size=%zu phase1_bytes=%zu phase2_bytes=%zu", summary_name, rec_size, phase_bytes[0], phase_bytes[1]);
    set_timeout(l, SO_RCVTIMEO, (long)WC_RENDEZVOUS_S * 1000000000L);
    int c = accept(l, NULL, NULL);
    if (c >= 0) {
        for (int p = 0; p < 2; p++) {
            char head[64];
            int n = snprintf(head, sizeof(head), "PHASE %d %zu\n", p + 1, phase_bytes[p]);
            full(c, head, (size_t)n, 1);
            full(c, records[p], phase_bytes[p], 1);
        }
        close(c);
        ps5log("DUMP served");
    } else ps5log("DUMP no client within %d s (errno=%d)", WC_RENDEZVOUS_S, errno);
    close(l);
    return c >= 0 ? 0 : -1;
}

#ifdef WC_IS_LISTENER
static int setup_listener(void) {
    int fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, WC_PAGE)) { ps5log("FAIL shm create errno=%d", errno); return -1; }
    sh = mmap(NULL, WC_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) { ps5log("FAIL shm map errno=%d", errno); return -1; }
    memset(sh, 0, sizeof(*sh));
    ps5log("SHM listener size=%lu fd=%d map=%p prot=RW flags=MAP_SHARED struct=%zu", WC_PAGE, fd, (void *)sh, sizeof(*sh));
    unlink(WC_SOCK);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_len = sizeof(a), .sun_family = AF_UNIX };
    strcpy(a.sun_path, WC_SOCK);
    if (l < 0 || bind(l, (void *)&a, sizeof(a)) || listen(l, 1)) { ps5log("FAIL listen errno=%d", errno); return -1; }
    ps5log("READY waiting for peer on %s (%d s kernel timeout)", WC_SOCK, WC_RENDEZVOUS_S);
    set_timeout(l, SO_RCVTIMEO, (long)WC_RENDEZVOUS_S * 1000000000L);
    sock = accept(l, NULL, NULL);
    close(l);
    unlink(WC_SOCK);
    if (sock < 0) { ps5log("FAIL accept errno=%d", errno); return -1; }
    if (sendfd(sock, fd, 0x77616b6563686b31ULL)) { ps5log("FAIL sendfd errno=%d", errno); return -1; }
    close(fd);
    ps5log("CONNECTED peer, fd sent");
    return dump_open();
}

#else
static int setup_connector(void) {
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_len = sizeof(a), .sun_family = AF_UNIX };
    strcpy(a.sun_path, WC_SOCK);
    if (sock < 0 || connect(sock, (void *)&a, sizeof(a))) { ps5log("FAIL connect %s errno=%d", WC_SOCK, errno); return -1; }
    set_timeout(sock, SO_RCVTIMEO, (long)WC_RENDEZVOUS_S * 1000000000L);
    int fd = recvfd(sock);
    if (fd < 0) { ps5log("FAIL recvfd errno=%d", errno); return -1; }
    sh = mmap(NULL, WC_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sh == MAP_FAILED) { ps5log("FAIL shm map errno=%d", errno); return -1; }
    ps5log("SHM connector size=%lu fd=%d map=%p prot=RW flags=MAP_SHARED", WC_PAGE, fd, (void *)sh);
    close(fd);
    return dump_open();
}

#endif

#ifdef WC_WAITER
static int run_waiter(void) {
    size_t iters = WC_ITERS;
    struct wrec *w[2] = { calloc(iters, sizeof(**w)), calloc(iters, sizeof(**w)) };
    if (!w[0] || !w[1]) return -1;
    records[0] = (void *)w[0]; records[1] = (void *)w[1];
    size_t done[2] = {0, 0}, lost = 0, late = 0;
    uint64_t deadline = mono_ns() + 90ULL * 1000000000ULL;
    /* Phase 1: shared-umtx wakes. */
    progress_phase = 1;
    for (size_t i = 0; i < iters && !abort_run; i++) {
        struct wrec *r = &w[0][i];
        progress_iter = i;
        if (i % 500 == 0) crumb("W p1 i=%zu (%zu)\n", i, 0);
        for (;;) {
            r->seq0 = atomic_load_explicit(&sh->fwd_seq, memory_order_acquire);
            atomic_fetch_add_explicit(&sh->fwd_sleepers, 1, memory_order_seq_cst);
            r->t_arm = tsc();
            if (atomic_load_explicit(&sh->fwd_seq, memory_order_acquire) != r->seq0) {
                r->t_entry = 0; r->t_obs = tsc(); r->wait_rc = 1000; /* changed before entering the wait */
            } else {
                r->t_entry = tsc();
                r->wait_rc = (int32_t)umtx_op((void *)&sh->fwd_seq, UMTX_OP_WAIT_UINT, r->seq0, WC_WAITER_TIMEOUT_NS);
                r->t_obs = tsc();
            }
            atomic_fetch_sub_explicit(&sh->fwd_sleepers, 1, memory_order_seq_cst);
            r->seq1 = atomic_load_explicit(&sh->fwd_seq, memory_order_acquire);
            r->cpu = cpu_now();
            if (r->seq1 != r->seq0) break;
            r->timeouts++;
            if (abort_run || mono_ns() > deadline) { crumb("W p1 stopped at i=%zu (%zu)\n", i, 0); goto phase1_end; }
        }
        r->sender_iter = (uint32_t)sh->m_iter;
        if (sh->m_iter == WC_STOP) { iters = i; break; }
        if (r->wait_rc == -ETIMEDOUT) lost++;   /* candidate: classified offline against t_arm/t_pub/sleepers */
        if (r->timeouts) late++;
        r->t_rep_pub = tsc();
        sh->r_iter = sh->m_iter; sh->r_t_pub = r->t_rep_pub;
        atomic_fetch_add_explicit(&sh->rev_seq, 1, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);
        r->rep_sleepers = atomic_load_explicit(&sh->rev_sleepers, memory_order_relaxed);
        if (r->rep_sleepers) (void)umtx_op((void *)&sh->rev_seq, UMTX_OP_WAKE, 1, 0);
        r->t_rep_ret = tsc();
        done[0] = i + 1;
    }
phase1_end:
    crumb("W p1 done observed=%zu (%zu)\n", done[0], 0);
    ps5log("PHASE1 umtx waiter observed=%zu timeout_wakes(candidate lost)=%zu late_or_retried=%zu", done[0], lost, late);
    /* Phase 2: socket wake. */
    set_timeout(sock, SO_RCVTIMEO, WC_REPLY_TIMEOUT_NS);
    size_t got = 0;
    progress_phase = 2;
    for (size_t i = 0; i < (size_t)WC_ITERS && !abort_run; i++) {
        struct wrec *r = &w[1][i];
        progress_iter = i;
        if (i % 500 == 0) crumb("W p2 i=%zu (%zu)\n", i, 0);
        struct msg m;
        r->t_arm = tsc();
        r->t_entry = r->t_arm;
        ssize_t n = read(sock, &m, sizeof(m));
        r->t_obs = tsc();
        r->cpu = cpu_now();
        r->wait_rc = n == (ssize_t)sizeof(m) ? 0 : -(errno ? errno : EIO);
        if (n != (ssize_t)sizeof(m)) {
            if (n == 0 || (n < 0 && errno != EWOULDBLOCK && errno != EAGAIN)) break;
            r->timeouts++;
            i--; /* retry the same record slot */
            if (mono_ns() > deadline) break;
            continue;
        }
        if (m.iter == WC_STOP) break;
        r->sender_iter = (uint32_t)m.iter;
        struct msg rep = { m.iter, tsc() };
        r->t_rep_pub = rep.t;
        (void)full(sock, &rep, sizeof(rep), 1);
        r->t_rep_ret = tsc();
        got = i + 1;
    }
    done[1] = got;
    ps5log("PHASE2 socket waiter observed=%zu", got);
    size_t bytes[2] = { done[0] * sizeof(struct wrec), done[1] * sizeof(struct wrec) };
    return dump("waiter", bytes, sizeof(struct wrec));
}
#endif

#ifdef WC_SENDER
static void pace(void) { struct timespec t = { 0, WC_PACE_NS }; nanosleep(&t, NULL); }

static int run_sender(void) {
    size_t iters = WC_ITERS;
    struct srec *s[2] = { calloc(iters, sizeof(**s)), calloc(iters, sizeof(**s)) };
    if (!s[0] || !s[1]) return -1;
    records[0] = (void *)s[0]; records[1] = (void *)s[1];
    size_t sent[2] = {0, 0}, replied[2] = {0, 0}, wakes_issued = 0;
    /* Phase 1. */
    progress_phase = 1;
    for (size_t i = 0; i < iters && !abort_run; i++) {
        struct srec *r = &s[0][i];
        progress_iter = i;
        if (i % 500 == 0) crumb("S p1 i=%zu (%zu)\n", i, 0);
        pace();
        uint32_t rseq = atomic_load_explicit(&sh->rev_seq, memory_order_acquire);
        r->wake_n = (i & 1) ? (uint32_t)INT_MAX : 1u;
        sh->m_iter = i;
        r->t_pub = tsc();
        sh->m_t_pub = r->t_pub;
        atomic_fetch_add_explicit(&sh->fwd_seq, 1, memory_order_release);
        atomic_thread_fence(memory_order_seq_cst);
        r->sleepers = atomic_load_explicit(&sh->fwd_sleepers, memory_order_relaxed);
        if (r->sleepers) { r->wake_rc = (int32_t)umtx_op((void *)&sh->fwd_seq, UMTX_OP_WAKE, r->wake_n, 0); wakes_issued++; }
        else r->wake_rc = 1000;   /* wake not issued: waiter not armed */
        r->t_wake_ret = tsc();
        sent[0] = i + 1;
        /* Wait for the reply of THIS iteration; earlier (late) replies are skipped. */
        uint64_t end = mono_ns() + (uint64_t)WC_REPLY_TIMEOUT_NS;
        atomic_fetch_add_explicit(&sh->rev_sleepers, 1, memory_order_seq_cst);
        for (;;) {
            if (atomic_load_explicit(&sh->rev_seq, memory_order_acquire) != rseq) {
                if (sh->r_iter == i) { r->reply_ok = 1; r->t_reply_obs = tsc(); r->cpu = cpu_now(); break; }
                rseq = atomic_load_explicit(&sh->rev_seq, memory_order_acquire); /* stale reply */
                continue;
            }
            uint64_t now = mono_ns();
            if (abort_run || now >= end) { r->reply_timeouts++; break; }
            r->reply_wait_rc = (int32_t)umtx_op((void *)&sh->rev_seq, UMTX_OP_WAIT_UINT, rseq, (long)(end - now));
        }
        atomic_fetch_sub_explicit(&sh->rev_sleepers, 1, memory_order_seq_cst);
        if (r->reply_ok) replied[0]++;
    }
    crumb("S p1 done sent=%zu replied=%zu\n", sent[0], replied[0]);
    ps5log("PHASE1 umtx sender sent=%zu wakes_issued=%zu replied=%zu", sent[0], wakes_issued, replied[0]);
    /* Stop marker for the waiter's umtx phase. */
    pace();
    sh->m_iter = WC_STOP;
    atomic_fetch_add_explicit(&sh->fwd_seq, 1, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&sh->fwd_sleepers, memory_order_relaxed)) (void)umtx_op((void *)&sh->fwd_seq, UMTX_OP_WAKE, INT_MAX, 0);
    /* Phase 2: socket. */
    set_timeout(sock, SO_RCVTIMEO, WC_REPLY_TIMEOUT_NS);
    progress_phase = 2;
    for (size_t i = 0; i < iters && !abort_run; i++) {
        struct srec *r = &s[1][i];
        progress_iter = i;
        if (i % 500 == 0) crumb("S p2 i=%zu (%zu)\n", i, 0);
        pace();
        struct msg m = { i, 0 };
        r->t_pub = tsc();
        m.t = r->t_pub;
        r->wake_n = 0;
        r->wake_rc = full(sock, &m, sizeof(m), 1) ? -(errno ? errno : EIO) : 0;
        r->t_wake_ret = tsc();
        r->sleepers = 0;
        sent[1] = i + 1;
        if (r->wake_rc) break;
        struct msg rep;
        for (;;) {
            ssize_t n = read(sock, &rep, sizeof(rep));
            if (n == (ssize_t)sizeof(rep)) {
                if (rep.iter != i) continue;   /* stale */
                r->reply_ok = 1; r->t_reply_obs = tsc(); r->cpu = cpu_now(); replied[1]++;
            } else r->reply_timeouts++;
            break;
        }
    }
    struct msg stop = { WC_STOP, 0 };
    (void)full(sock, &stop, sizeof(stop), 1);
    ps5log("PHASE2 socket sender sent=%zu replied=%zu", sent[1], replied[1]);
    size_t bytes[2] = { sent[0] * sizeof(struct srec), sent[1] * sizeof(struct srec) };
    return dump("sender", bytes, sizeof(struct srec));
}
#endif

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGALRM, watchdog);
    alarm(WC_WATCHDOG_S);
    if (ps5log_init("wakecheck-" WC_ROLE, WC_LOGPORT)) _exit(1);
    describe();
    uint64_t t0 = tsc(), m0 = mono_ns();
    ps5log("CLOCK tsc0=%llu mono0_ns=%llu", (unsigned long long)t0, (unsigned long long)m0);
    int rc;
#ifdef WC_IS_LISTENER
    int setup = setup_listener();
#else
    int setup = setup_connector();
#endif
#ifdef WC_WAITER
    rc = setup ? -1 : run_waiter();
#else
    rc = setup ? -1 : run_sender();
#endif
    uint64_t t1 = tsc(), m1 = mono_ns();
    ps5log("CLOCK tsc1=%llu mono1_ns=%llu tsc_hz_est=%.0f", (unsigned long long)t1, (unsigned long long)m1,
        (double)(t1 - t0) * 1e9 / (double)(m1 - m0));
    ps5log("EXIT %d", rc ? 1 : 0);
    ps5log_flush_wait(3000);
    alarm(0);
#ifdef WC_BIGAPP
    terminate(rc ? 1 : 0);
#endif
    return rc ? 1 : 0;
}
