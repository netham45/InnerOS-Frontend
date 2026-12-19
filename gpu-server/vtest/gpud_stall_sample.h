/* Names where a stalled gpud thread is blocked (compile with PS5WL_GPUD_STALL_SAMPLE=1; default off, no handler or thread otherwise).
 *
 * The watchdog (1 Hz) calls gss_sample() for a worker that has been inside one request for seconds and for whichever thread holds a
 * global lock for seconds.  A signal (GSS_SIGNAL) makes the target thread copy its registers and the top of its stack; the watchdog thread then
 * resolves the program counter, the rbp frame chain and the words found on the stack with dladdr (module + offset + exported symbol) and
 * logs one line.  The handler allocates nothing and takes no lock (the resolution is done by the caller afterwards).  A library built
 * without frame pointers gives a short chain, so the stack words are scanned as well: a return address of the blocked call shows among them.
 * Host test: tests/gpud-stall-sample.c (decodes a Linux ucontext); production decodes the firmware-measured PS5 native context.
 *
 * Owners: a sampled thread blocked in _umtx_op has its wait object and operation in rdi/rsi.  gss_follow_owners() reads the umutex word through a pipe
 * (no fault possible), takes the owner's kernel thread id out of it (libthr mutexes: pool_lock, the libc heap mutex, ...), and samples that one thread by tid
 * (thr_kill), following a chain of waits up to GSS_OWNER_DEPTH owners.  Mesa's EGL display mutex is a futex word (simple_mtx) with no owner in it: its wait is
 * logged as such.  No signal goes to anything but the one named owner, at most once per 5 s per tid. */
#ifndef PS5WL_GPUD_STALL_SAMPLE_H
#define PS5WL_GPUD_STALL_SAMPLE_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#ifdef PS5WL_GPUD_STALL_SAMPLE_TEST
#include <sys/syscall.h>
#else
#include <sys/thr.h>
#endif

#define GPUD_STALL_SAMPLE_MS 3000u    /* blocked this long: sample; and again at most every 5 s */
#define GSS_FRAMES 10u
#define GSS_WORDS 160u
/* SIGUSR1 is the compositor's HALT request and is blocked in every thread (ps5wl.c main), so a SIGUSR1 sample was never delivered
 * ("signal not handled"); SIGUSR2 is the compositor watchdog, SIGRTMAX the LKL bridge kick, SIGRTMIN+8 the Venus PC profiler.  The number is shared with the Mesa winsys
 * (gpu-server/core/ps5_sampler_signal.h), which holds it off around the console calls that sleep in the kernel: a worker blocked in one of those is not interrupted (the
 * sample then reports "signal not handled within 200 ms") and takes the signal when the call returns. */
#include "../core/ps5_sampler_signal.h"
#define GSS_SIGNAL (SIGRTMIN + PS5_STALL_SIGNAL_OFFSET)

struct gss_request {
    pthread_t target;
    long target_tid;                /* != 0: the thread is named by its kernel thread id (a mutex owner) and `target` is unused */
    uintptr_t rip, rsp, rbp;
    uintptr_t rdi, rsi, rdx;        /* the syscall arguments of a thread blocked in _umtx_op: the wait object and the operation */
    uintptr_t frames[GSS_FRAMES];
    uintptr_t words[GSS_WORDS];
    volatile sig_atomic_t nframes, nwords, done, invalid;
};

/* The kernel thread id; a syscall, async-signal-safe. */
static long gss_self_tid(void)
{
#ifdef PS5WL_GPUD_STALL_SAMPLE_TEST
    return (long)syscall(SYS_gettid);
#else
    long id = 0;
    return thr_self(&id) ? 0 : id;
#endif
}

static _Atomic(struct gss_request *) gss_current;
static bool gss_installed;

static void gss_handler(int signal_number, siginfo_t *info, void *context)
{
    (void)signal_number;
    (void)info;
    struct gss_request *r = atomic_load_explicit(&gss_current, memory_order_acquire);
    if (!r || !context) return;
    if (r->target_tid ? gss_self_tid() != r->target_tid : !pthread_equal(pthread_self(), r->target)) return;
    uintptr_t rip = 0, rsp = 0, rbp = 0, rdi = 0, rsi = 0, rdx = 0;
#ifdef PS5WL_GPUD_STALL_SAMPLE_TEST
    const ucontext_t *uc = context;
    rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    rbp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    rdi = (uintptr_t)uc->uc_mcontext.gregs[REG_RDI];
    rsi = (uintptr_t)uc->uc_mcontext.gregs[REG_RSI];
    rdx = (uintptr_t)uc->uc_mcontext.gregs[REG_RDX];
#else
    /* The PS5 signal ucontext's measured native prefix is 64 bytes; mc_len validates the layout before any register is read. */
    const mcontext_t *mc = &((const struct {
        unsigned char native_prefix[64]; mcontext_t machine;
    } *)context)->machine;
    if (mc->mc_len < 256 || mc->mc_len > 2048) {
        r->invalid = 1;
        r->done = 1;
        return;
    }
    rip = (uintptr_t)mc->mc_rip;
    rsp = (uintptr_t)mc->mc_rsp;
    rbp = (uintptr_t)mc->mc_rbp;
    rdi = (uintptr_t)mc->mc_rdi;
    rsi = (uintptr_t)mc->mc_rsi;
    rdx = (uintptr_t)mc->mc_rdx;
#endif
    r->rip = rip;
    r->rsp = rsp;
    r->rbp = rbp;
    r->rdi = rdi;
    r->rsi = rsi;
    r->rdx = rdx;
    /* Never leave the interrupted stack's current 16 KiB page: a corrupt frame must not send this handler into a guard page. */
    const uintptr_t page_end = (rsp & ~(uintptr_t)0x3fff) + 0x4000;
    uintptr_t frame = rbp;
    sig_atomic_t n = 0;
    while (n < (sig_atomic_t)GSS_FRAMES && !(frame & 7) && frame >= rsp && frame <= page_end - 16) {
        const uintptr_t *fp = (const uintptr_t *)frame;
        r->frames[n++] = fp[1];
        if (fp[0] <= frame) break;
        frame = fp[0];
    }
    r->nframes = n;
    sig_atomic_t w = 0;
    for (uintptr_t at = rsp & ~(uintptr_t)7; w < (sig_atomic_t)GSS_WORDS && at + 8 <= page_end; at += 8)
        r->words[w++] = *(const uintptr_t *)at;
    r->nwords = w;
    r->done = 1;
}

/* Only when GSS_SIGNAL has no other consumer and is not blocked on the calling thread. */
static bool gss_install(void)
{
    struct sigaction previous;
    sigset_t mask;
    if (GSS_SIGNAL >= SIGRTMAX || sigaction(GSS_SIGNAL, NULL, &previous) || previous.sa_handler != SIG_DFL ||
        pthread_sigmask(SIG_SETMASK, NULL, &mask) || sigismember(&mask, GSS_SIGNAL) != 0)
        return false;
    struct sigaction action = { .sa_sigaction = gss_handler, .sa_flags = SA_SIGINFO };
    sigemptyset(&action.sa_mask);
    if (sigaction(GSS_SIGNAL, &action, NULL)) return false;
    gss_installed = true;
    return true;
}

/* Interrupts one thread (by pthread_t, or by kernel thread id when tid != 0), waits at most wait_ms (1 ms naps) for the handler.  True when
 * registers were captured.  Exactly one thread is signalled per call: never a sweep. */
static bool gss_sample_target(pthread_t target, long tid, struct gss_request *r, unsigned wait_ms)
{
    if (!gss_installed) return false;
    memset(r, 0, sizeof(*r));
    r->target = target;
    r->target_tid = tid;
    atomic_store_explicit(&gss_current, r, memory_order_release);
    bool ok;
    if (!tid)
        ok = !pthread_kill(target, GSS_SIGNAL);
    else
#ifdef PS5WL_GPUD_STALL_SAMPLE_TEST
        ok = !syscall(SYS_tgkill, (long)getpid(), tid, GSS_SIGNAL);
#else
        ok = !thr_kill(tid, GSS_SIGNAL);
#endif
    for (unsigned waited = 0; ok && !r->done && waited < wait_ms; waited++) {
        struct timespec nap = { .tv_nsec = 1000000 };
        nanosleep(&nap, NULL);
    }
    atomic_store_explicit(&gss_current, NULL, memory_order_release);
    /* A signal still pending would reach the next sample's request: the target test in the handler rejects another thread's, and
     * the next sample waits for its own `done`. */
    return ok && r->done && !r->invalid;
}
static bool gss_sample(pthread_t target, struct gss_request *r, unsigned wait_ms)
{
    return gss_sample_target(target, 0, r, wait_ms);
}
static bool gss_sample_tid(long tid, struct gss_request *r, unsigned wait_ms)
{
    return tid > 0 && gss_sample_target((pthread_t)0, tid, r, wait_ms);
}

/* Read one 32-bit word of the target's memory without risking a fault: the kernel copies it out of the address into a pipe and reports
 * EFAULT for an unmapped one.  One caller at a time per pipe (the stall watchdog has one, the fatal report its own). */
static int gss_peek_pipe[2] = { -1, -1 };
static bool gss_peek32_on(int fds[2], uintptr_t addr, uint32_t *out)
{
    if (!addr || (addr & 3)) return false;
    if (fds[0] < 0) {
        if (pipe(fds)) {
            fds[0] = fds[1] = -1;
            return false;
        }
        for (int i = 0; i < 2; i++) fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    }
    if (write(fds[1], (const void *)addr, sizeof(*out)) != (ssize_t)sizeof(*out)) return false;
    return read(fds[0], out, sizeof(*out)) == (ssize_t)sizeof(*out);
}
static bool gss_peek32(uintptr_t addr, uint32_t *out) { return gss_peek32_on(gss_peek_pipe, addr, out); }

/* What a thread blocked in _umtx_op waits on.  libthr's mutex slow path is _umtx_op(&m->m_lock, UMTX_OP_MUTEX_LOCK/WAIT): rdi is the
 * struct umutex (sys/_umtx.h), whose first word is the owner's kernel thread id with the contention bit on top.  A futex-style wait
 * (Mesa's simple_mtx, as in eglMakeCurrent's _eglLockDisplay) is UMTX_OP_WAIT_UINT*: a bare word with no owner in it. */
#define GSS_UMTX_OP_WAIT 2u
#define GSS_UMTX_OP_MUTEX_TRYLOCK 4u
#define GSS_UMTX_OP_MUTEX_LOCK 5u
#define GSS_UMTX_OP_WAIT_UINT 11u
#define GSS_UMTX_OP_WAIT_UINT_PRIVATE 15u
#define GSS_UMTX_OP_MUTEX_WAIT 17u
#define GSS_UMUTEX_CONTESTED 0x80000000u
/* Not thread ids: UMUTEX_UNOWNED, the RB_OWNERDEAD/NOTRECOV markers and everything up to PID_MAX (sys/umtx.h: thread ids start at PID_MAX + 2), which also keeps a
 * stray small word (a file descriptor read through a mis-decoded poll() wait) from naming a thread.  The Linux host test has small tids. */
#ifdef PS5WL_GPUD_STALL_SAMPLE_TEST
#define GSS_UMUTEX_MARKER_MAX 0x20u
#else
#define GSS_UMUTEX_MARKER_MAX 99999u
#endif
struct gss_wait {
    const char *kind;                /* "umutex", "futex-word" or "other" */
    uintptr_t obj;
    unsigned op;
    uint32_t word;
    bool word_ok;
    long owner;                      /* kernel thread id; 0 when the object has no owner field or is free */
};
static void gss_wait_decode(uintptr_t obj, uintptr_t op, struct gss_wait *w)
{
    memset(w, 0, sizeof(*w));
    w->obj = obj;
    w->op = (unsigned)op;
    switch (w->op) {
    case GSS_UMTX_OP_MUTEX_LOCK:
    case GSS_UMTX_OP_MUTEX_TRYLOCK:
    case GSS_UMTX_OP_MUTEX_WAIT:
        w->kind = "umutex";
        w->word_ok = gss_peek32(obj, &w->word);
        if (w->word_ok) {
            const uint32_t id = w->word & ~GSS_UMUTEX_CONTESTED;
            if (id > GSS_UMUTEX_MARKER_MAX) w->owner = (long)id;
        }
        break;
    case GSS_UMTX_OP_WAIT:
    case GSS_UMTX_OP_WAIT_UINT:
    case GSS_UMTX_OP_WAIT_UINT_PRIVATE:
        w->kind = "futex-word";
        w->word_ok = gss_peek32(obj, &w->word);
        break;
    default:
        w->kind = "other";
        break;
    }
}

static int gss_resolve(char *out, size_t size, uintptr_t pc)
{
    Dl_info info;
    if (!pc || !dladdr((void *)pc, &info) || !info.dli_fname || !info.dli_fbase) return snprintf(out, size, "0x%llx", (unsigned long long)pc);
    const char *base = strrchr(info.dli_fname, '/');
    base = base ? base + 1 : info.dli_fname;
    if (info.dli_sname)
        return snprintf(out, size, "%.28s+0x%llx(%.40s+0x%llx)", base, (unsigned long long)(pc - (uintptr_t)info.dli_fbase),
                        info.dli_sname, (unsigned long long)(pc - (uintptr_t)info.dli_saddr));
    return snprintf(out, size, "%.28s+0x%llx", base, (unsigned long long)(pc - (uintptr_t)info.dli_fbase));
}

/* Two log lines: where the thread is (pc and frame chain) and what the stack top holds that resolves to code. */
static void gss_format(const struct gss_request *r, char *head, size_t head_size, char *scan, size_t scan_size)
{
    size_t n = (size_t)snprintf(head, head_size, "rip=");
    n += (size_t)gss_resolve(head + n, head_size - n, r->rip);
    for (sig_atomic_t i = 0; i < r->nframes && n + 80 < head_size; i++) {
        n += (size_t)snprintf(head + n, head_size - n, " f%d=", (int)i);
        n += (size_t)gss_resolve(head + n, head_size - n, r->frames[i]);
    }
    if (n < head_size)
        (void)snprintf(head + n, head_size - n, " rdi=0x%llx rsi=0x%llx rdx=0x%llx", (unsigned long long)r->rdi, (unsigned long long)r->rsi,
                       (unsigned long long)r->rdx);
    size_t m = (size_t)snprintf(scan, scan_size, "stack-scan");
    unsigned hits = 0;
    for (sig_atomic_t i = 0; i < r->nwords && hits < 14 && m + 100 < scan_size; i++) {
        Dl_info info;
        const uintptr_t word = r->words[i];
        if (word < 0x10000 || !dladdr((void *)word, &info) || !info.dli_fname) continue;
        if (!info.dli_sname && word - (uintptr_t)info.dli_fbase > (1ull << 32)) continue;
        m += (size_t)snprintf(scan + m, scan_size - m, " w%d=", (int)i);
        m += (size_t)gss_resolve(scan + m, scan_size - m, word);
        hits++;
    }
}

/* Follow a blocked thread to the owner of the mutex it waits on, and sample that one thread (rate-limited per tid; never a sweep).  If the owner is
 * itself blocked in the same wait stub, follow its wait too, up to GSS_OWNER_DEPTH owners (a chain, or a loop: reported once).  `obj` and `op` are
 * the waiter's _umtx_op arguments (rdi, rsi) and `rip` its pc: an owner whose sampled pc is outside the waiter's module is running, so its
 * registers are not a wait object and the chain stops there.  `quiet`: log only when an owner is found.  One caller at a time (try-lock). */
#define GSS_OWNER_DEPTH 4u
#define GSS_OWNER_RATE_MS 5000u
typedef void (*gss_emit_fn)(const char *line);
/* The registered name of a thread by kernel thread id (gpud_thread_register), "?" for one that never registered: the log names the owner, not only its id. */
static const char *(*gss_thread_name_fn)(long tid);
static const char *gss_name_of(long tid)
{
    const char *name = gss_thread_name_fn && tid > 0 ? gss_thread_name_fn(tid) : NULL;
    return name && *name ? name : "?";
}
static pthread_mutex_t gss_follow_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gss_request gss_owner_request;
static struct { long tid; uint64_t ms; } gss_owner_seen[8];
static unsigned gss_owner_seen_next;

static uint64_t gss_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void gss_follow_owners(const char *who, uintptr_t obj, uintptr_t op, uintptr_t rip, bool quiet, gss_emit_fn emit)
{
    if (pthread_mutex_trylock(&gss_follow_lock)) return;
    Dl_info ref;
    const bool have_ref = rip && dladdr((void *)rip, &ref) && ref.dli_fbase;
    long visited[GSS_OWNER_DEPTH + 1];
    unsigned nvisited = 0;
    char line[1024], head[720], scan[900], word[24];
    for (unsigned depth = 0; depth <= GSS_OWNER_DEPTH; depth++) {
        struct gss_wait w;
        gss_wait_decode(obj, op, &w);
        if (w.word_ok) snprintf(word, sizeof(word), "0x%x", (unsigned)w.word);
        else snprintf(word, sizeof(word), "unreadable");
        if (!quiet || w.owner) {
            snprintf(line, sizeof(line), "stall-wait %s depth=%u kind=%s obj=0x%llx op=%u word=%s owner_tid=%ld owner_name=%s%s", who, depth, w.kind,
                     (unsigned long long)w.obj, w.op, word, w.owner, gss_name_of(w.owner),
                     w.kind && !strcmp(w.kind, "futex-word") ? " (futex word: no owner field)" : "");
            emit(line);
        }
        if (!w.owner) break;
        bool looped = w.owner == gss_self_tid();
        for (unsigned i = 0; i < nvisited && !looped; i++) looped = visited[i] == w.owner;
        if (looped) {
            snprintf(line, sizeof(line), "stall-owner %s depth=%u tid=%ld: owner is the waiter or already followed (lock loop)", who, depth, w.owner);
            emit(line);
            break;
        }
        visited[nvisited++] = w.owner;
        const uint64_t now = gss_now_ms();
        bool recent = false;
        for (unsigned i = 0; i < sizeof(gss_owner_seen) / sizeof(gss_owner_seen[0]); i++)
            if (gss_owner_seen[i].tid == w.owner && now - gss_owner_seen[i].ms < GSS_OWNER_RATE_MS) recent = true;
        if (recent) break;
        gss_owner_seen[gss_owner_seen_next++ % (sizeof(gss_owner_seen) / sizeof(gss_owner_seen[0]))] = (typeof(gss_owner_seen[0])){ w.owner, now };
        if (!gss_sample_tid(w.owner, &gss_owner_request, 200)) {
            snprintf(line, sizeof(line), "stall-owner %s depth=%u tid=%ld: no registers (gone, or the signal was not handled within 200 ms)", who, depth, w.owner);
            emit(line);
            break;
        }
        gss_format(&gss_owner_request, head, sizeof(head), scan, sizeof(scan));
        snprintf(line, sizeof(line), "stall-owner %s depth=%u tid=%ld name=%s %s", who, depth, w.owner, gss_name_of(w.owner), head);
        emit(line);
        snprintf(line, sizeof(line), "stall-owner %s depth=%u tid=%ld name=%s %s", who, depth, w.owner, gss_name_of(w.owner), scan);
        emit(line);
        Dl_info here;
        if (have_ref && (!dladdr((void *)gss_owner_request.rip, &here) || here.dli_fbase != ref.dli_fbase)) {
            snprintf(line, sizeof(line), "stall-owner %s depth=%u tid=%ld: running (pc outside the wait stub's module); chain ends", who, depth, w.owner);
            emit(line);
            break;
        }
        obj = gss_owner_request.rdi;
        op = gss_owner_request.rsi;
    }
    pthread_mutex_unlock(&gss_follow_lock);
}

/* The fatal-signal report: for one registered thread, the registers of a thread blocked in _umtx_op (rdi the wait object, rsi the operation, rdx the
 * expected value) and the word at the wait object, written with the caller's raw emitter.  Runs in the fatal handler of the crashing thread, so
 * everything here is async-signal-safe: syscalls (thr_kill/tgkill, nanosleep, clock_gettime, the peek pipe's write and read) and stores into static
 * and stack buffers; no stdio, no dladdr, no lock, no allocation.  The threads are named by kernel thread id (thr_kill takes no libthr lock; pthread_kill
 * locks the thread list, which the crashing thread may hold).  The point is to pair the address of a corrupted word with a thread blocked on it. */
typedef void (*gss_raw_emit_fn)(const char *text, size_t length);
typedef int (*gss_pc_fn)(uintptr_t pc, const char **module, uintptr_t *offset);
struct gss_text {
    char *at, *end;
};
static void gss_text_str(struct gss_text *t, const char *s)
{
    while (*s && t->at < t->end) *t->at++ = *s++;
}
static void gss_text_hex(struct gss_text *t, uintptr_t value)
{
    static const char digits[] = "0123456789abcdef";
    unsigned shift = (unsigned)sizeof(value) * 8u - 4u;
    while (shift && !((value >> shift) & 15u)) shift -= 4u;
    for (;; shift -= 4u) {
        if (t->at < t->end) *t->at++ = digits[(value >> shift) & 15u];
        if (!shift) break;
    }
}
static void gss_text_dec(struct gss_text *t, unsigned long value)
{
    char tmp[24];
    unsigned n = 0;
    do tmp[n++] = (char)('0' + value % 10u); while ((value /= 10u) && n < sizeof(tmp));
    while (n && t->at < t->end) *t->at++ = tmp[--n];
}
static void gss_text_pc(struct gss_text *t, uintptr_t pc, gss_pc_fn module_of)
{
    const char *module = NULL;
    uintptr_t offset = 0;
    if (module_of && module_of(pc, &module, &offset) && module) {
        for (unsigned i = 0; module[i] && i < 40; i++)
            if (t->at < t->end) *t->at++ = module[i];
        gss_text_str(t, "+0x");
        gss_text_hex(t, offset);
    } else {
        gss_text_str(t, "0x");
        gss_text_hex(t, pc);
    }
}

static struct gss_request gss_fatal_request;
static int gss_fatal_pipe[2] = { -1, -1 };
#define GSS_FATAL_FRAMES 3u

/* One line for the thread `tid`; false when it did not answer within wait_ms (the line says so). */
static bool gss_fatal_one(const char *name, long tid, uintptr_t entry, gss_raw_emit_fn emit, gss_pc_fn module_of, unsigned wait_ms)
{
    char line[640];
    struct gss_text t = { line, line + sizeof(line) - 2 };
    gss_text_str(&t, "ps5wl FATAL wait ");
    gss_text_str(&t, name ? name : "?");
    gss_text_str(&t, " tid=");
    gss_text_dec(&t, (unsigned long)tid);
    if (entry) {
        gss_text_str(&t, " entry=");
        gss_text_pc(&t, entry, module_of);
    }
    const bool ok = tid > 0 && gss_sample_target((pthread_t)0, tid, &gss_fatal_request, wait_ms);
    if (!ok) {
        gss_text_str(&t, " no registers\n");
        emit(line, (size_t)(t.at - line));
        return false;
    }
    const struct gss_request *r = &gss_fatal_request;
    gss_text_str(&t, " rip=");
    gss_text_pc(&t, r->rip, module_of);
    gss_text_str(&t, " rdi=0x");
    gss_text_hex(&t, r->rdi);
    gss_text_str(&t, " rsi=0x");
    gss_text_hex(&t, r->rsi);
    gss_text_str(&t, " rdx=0x");
    gss_text_hex(&t, r->rdx);
    const char *kind = NULL;
    bool umutex = false;
    switch ((unsigned)r->rsi) {
    case GSS_UMTX_OP_MUTEX_LOCK:
    case GSS_UMTX_OP_MUTEX_TRYLOCK:
    case GSS_UMTX_OP_MUTEX_WAIT:
        kind = " umutex";
        umutex = true;
        break;
    case GSS_UMTX_OP_WAIT:
    case GSS_UMTX_OP_WAIT_UINT:
    case GSS_UMTX_OP_WAIT_UINT_PRIVATE:
        kind = " futex-word";
        break;
    default:
        break;
    }
    if (kind) gss_text_str(&t, kind);
    uint32_t word;
    if (gss_peek32_on(gss_fatal_pipe, r->rdi, &word)) {
        gss_text_str(&t, " word=0x");
        gss_text_hex(&t, word);
        if (umutex && (word & ~GSS_UMUTEX_CONTESTED) > GSS_UMUTEX_MARKER_MAX) {
            gss_text_str(&t, " owner_tid=");
            gss_text_dec(&t, (unsigned long)(word & ~GSS_UMUTEX_CONTESTED));
        }
    } else {
        gss_text_str(&t, " word=unreadable");
    }
    for (sig_atomic_t i = 0; i < r->nframes && i < (sig_atomic_t)GSS_FATAL_FRAMES; i++) {
        gss_text_str(&t, " f");
        gss_text_dec(&t, (unsigned long)i);
        gss_text_str(&t, "=");
        gss_text_pc(&t, r->frames[i], module_of);
    }
    *t.at++ = '\n';
    emit(line, (size_t)(t.at - line));
    return true;
}
#endif
