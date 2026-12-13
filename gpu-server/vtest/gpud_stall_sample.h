/* Names where a stalled gpud thread is blocked (compile with PS5WL_GPUD_STALL_SAMPLE=1; default off, no handler or thread otherwise).
 *
 * The watchdog (1 Hz) calls gss_sample() for a worker that has been inside one request for seconds and for whichever thread holds a
 * global lock for seconds.  A signal (GSS_SIGNAL) makes the target thread copy its registers and the top of its stack; the watchdog thread then
 * resolves the program counter, the rbp frame chain and the words found on the stack with dladdr (module + offset + exported symbol) and
 * logs one line.  The handler allocates nothing and takes no lock (the resolution is done by the caller afterwards).  A library built
 * without frame pointers gives a short chain, so the stack words are scanned as well: a return address of the blocked call shows among them.
 * Host test: tests/gpud-stall-sample.c (decodes a Linux ucontext); production decodes the firmware-measured PS5 native context. */
#ifndef PS5WL_GPUD_STALL_SAMPLE_H
#define PS5WL_GPUD_STALL_SAMPLE_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#ifndef PS5WL_GPUD_STALL_SAMPLE_TEST
#include <sys/thr.h>      /* thr_self / thr_kill: any thread of the process can be sampled by its kernel thread id */
#endif

#define GPUD_STALL_SAMPLE_MS 3000u    /* blocked this long: sample; and again at most every 5 s */
#define GSS_FRAMES 10u
#define GSS_WORDS 160u
/* SIGUSR1 is the compositor's HALT request and is blocked in every thread (ps5wl.c main), so a SIGUSR1 sample was never delivered
 * ("signal not handled"); SIGUSR2 is the compositor watchdog, SIGRTMAX the LKL bridge kick, SIGRTMIN+8 the Venus PC profiler. */
#define GSS_SIGNAL (SIGRTMIN + 9)

struct gss_request {
    pthread_t target;
    long tid;                 /* when use_tid: the kernel thread id to sample instead of `target` */
    bool use_tid;
    uintptr_t rip, rsp, rbp;
    uintptr_t frames[GSS_FRAMES];
    uintptr_t words[GSS_WORDS];
    volatile sig_atomic_t nframes, nwords, done, invalid;
};

static _Atomic(struct gss_request *) gss_current;
static bool gss_installed;

static void gss_handler(int signal_number, siginfo_t *info, void *context)
{
    (void)signal_number;
    (void)info;
    struct gss_request *r = atomic_load_explicit(&gss_current, memory_order_acquire);
    if (!r || !context) return;
#ifndef PS5WL_GPUD_STALL_SAMPLE_TEST
    if (r->use_tid) {
        long me = 0;
        if (thr_self(&me) || me != r->tid) return;
    } else
#endif
    if (!pthread_equal(pthread_self(), r->target)) return;
    uintptr_t rip = 0, rsp = 0, rbp = 0;
#ifdef PS5WL_GPUD_STALL_SAMPLE_TEST
    const ucontext_t *uc = context;
    rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    rbp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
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
#endif
    r->rip = rip;
    r->rsp = rsp;
    r->rbp = rbp;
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

/* Interrupts `target`, waits at most wait_ms (1 ms naps) for the handler.  True when registers were captured. */
static bool gss_sample(pthread_t target, struct gss_request *r, unsigned wait_ms)
{
    if (!gss_installed) return false;
    memset(r, 0, sizeof(*r));
    r->target = target;
    atomic_store_explicit(&gss_current, r, memory_order_release);
    bool ok = !pthread_kill(target, GSS_SIGNAL);
    for (unsigned waited = 0; ok && !r->done && waited < wait_ms; waited++) {
        struct timespec nap = { .tv_nsec = 1000000 };
        nanosleep(&nap, NULL);
    }
    atomic_store_explicit(&gss_current, NULL, memory_order_release);
    /* A signal still pending would reach the next sample's request: the pthread_equal test in the handler rejects another thread's, and
     * the next sample waits for its own `done`. */
    return ok && r->done && !r->invalid;
}

#ifndef PS5WL_GPUD_STALL_SAMPLE_TEST
/* Same as gss_sample for a thread known only by its kernel thread id (a thread nobody registered: an allocator or compositor thread). */
static bool gss_sample_tid(long tid, struct gss_request *r, unsigned wait_ms)
{
    if (!gss_installed) return false;
    memset(r, 0, sizeof(*r));
    r->tid = tid;
    r->use_tid = true;
    atomic_store_explicit(&gss_current, r, memory_order_release);
    bool ok = !thr_kill(tid, GSS_SIGNAL);
    for (unsigned waited = 0; ok && !r->done && waited < wait_ms; waited++) {
        struct timespec nap = { .tv_nsec = 1000000 };
        nanosleep(&nap, NULL);
    }
    atomic_store_explicit(&gss_current, NULL, memory_order_release);
    return ok && r->done && !r->invalid;
}
#endif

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
#endif
