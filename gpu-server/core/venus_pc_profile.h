/* Included by venus_metrics.c; the profile is configured before renderer startup. */
#include <dlfcn.h>
#include <signal.h>
#include <stdlib.h>
#include <ucontext.h>

#include "ps5_sampler_signal.h"

#if defined(PS5WL_PS5) || (defined(__linux__) && defined(__x86_64__))
/* The signal number is ps5_sampler_signal.h's, which the Mesa winsys shares to shield the console calls that sleep in the kernel.  The handler calls nothing of libc, so
 * errno is never touched; the handler is installed with SA_RESTART (venus_pc_start). */
#define VENUS_PC_SIGNAL_OFFSET PS5_SAMPLER_SIGNAL_OFFSET
/* Every ring registers (the compile rings are the 16 KiB ones), not only the main one. */
#define VENUS_PC_TARGETS 96
#define VENUS_PC_BINS 2048
#define VENUS_PC_REPORT 24
/* Frames walked from the interrupted PC (frame pointers): a sample in libkernel's lock or wait code has two libkernel frames before the caller of the lock. */
#define VENUS_PC_DEPTH 8
/* One report per window, so the profile is always-on: about 2 log lines a second. */
#define VENUS_PC_REPORT_NS UINT64_C(10000000000)

/* Each registered target owns its slot until it leaves the ring thread.
 * A request can be delivered late; the handler never writes through a
 * stack pointer published by the sampling pthread. */
enum venus_pc_state { VENUS_PC_IDLE, VENUS_PC_ARMED, VENUS_PC_READY };
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_BOOL_LOCK_FREE == 2 && ATOMIC_POINTER_LOCK_FREE == 2,
               "signal sampling requires lock-free atomics");

/* A sampled thread asleep in _umtx_op on one object for this long is reported once per VENUS_PC_OWNER_RATE_NS (ps5wl_gpud_stall_ring_waiter, vtest.c: the owner of a
 * libthr mutex is the first word of the object; the owner's registers and stack are taken there, for any thread, not only a ring).  A ring that sits in a command for
 * seconds on the SDK allocator's mutex (BL4, 2026-12-19: 61 % of the main ring's samples for 240 s) is the case this was made for. */
#define VENUS_PC_OWNER_NS UINT64_C(1000000000)
#define VENUS_PC_OWNER_RATE_NS UINT64_C(5000000000)
struct venus_pc_wait {
    uintptr_t obj;
    uint64_t since_ns, reported_ns;
};

extern void ps5wl_gpud_stall_ring_waiter(const char *who, uintptr_t rip, uintptr_t rdi, uintptr_t rsi) __attribute__((weak));

/* The _umtx_op operations a thread sleeps in (sys/umtx.h): WAIT 2, MUTEX_LOCK 5, WAIT_UINT 11, WAIT_UINT_PRIVATE 15, MUTEX_WAIT 17; rdi is the object, rsi the operation. */
static bool venus_pc_umtx_op(uintptr_t op)
{
    return op == 2 || op == 5 || op == 11 || op == 15 || op == 17;
}

/* One sample of a thread: true when it completes VENUS_PC_OWNER_NS of consecutive samples that all sleep on the same object and none was reported lately. */
static bool venus_pc_wait_note(struct venus_pc_wait *w, bool kernel_leaf, uintptr_t obj, uintptr_t op, uint64_t now_ns)
{
    if (!kernel_leaf || !obj || !venus_pc_umtx_op(op)) {
        w->obj = 0;
        return false;
    }
    if (w->obj != obj) {
        w->obj = obj;
        w->since_ns = now_ns;
        return false;
    }
    if (now_ns - w->since_ns < VENUS_PC_OWNER_NS || (w->reported_ns && now_ns - w->reported_ns < VENUS_PC_OWNER_RATE_NS))
        return false;
    w->reported_ns = now_ns;
    return true;
}

struct venus_pc_target {
    pthread_t thread;
    bool live;
    bool signal_was_blocked;
    _Atomic bool in_batch;
    _Atomic int state;
    uint32_t ctx, tid;
    /* The command the ring thread is dispatching (its first dword, VK_COMMAND_TYPE_*), stored by the ring thread before each command;
     * the handler copies it into op_at with the PC, so every sample says which Vulkan command it was in. */
    _Atomic uint32_t op;
    uint32_t op_at;
    uint64_t ring;
    uintptr_t pc[VENUS_PC_DEPTH];
    uintptr_t stack_top;
    uintptr_t rdi, rsi;   /* the syscall arguments at the sample (a thread asleep in _umtx_op: the object and the operation) */
    struct venus_pc_wait wait;   /* the sampler thread's */
};

struct venus_pc_bin {
    uintptr_t pc[3];
    uintptr_t outer;      /* a sample in libkernel (a wait): the first frame of the walk outside libkernel, the code that called the lock or wait */
    uint64_t ring;
    uintptr_t stack_candidate;
    uint32_t ctx, tid, count, op;
};

static struct venus_pc_target pc_targets[VENUS_PC_TARGETS];
static _Thread_local _Atomic(struct venus_pc_target *) pc_self;
static pthread_mutex_t pc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t pc_thread;
static struct sigaction pc_old_signal;
static _Atomic bool pc_stop;
static bool pc_started;
static int pc_signal;
static unsigned pc_context;

static const char *venus_pc_module(const Dl_info *info)
{
    if (!info->dli_fname) return NULL;
    const char *base = strrchr(info->dli_fname, '/');
    return base ? base + 1 : info->dli_fname;
}

static bool venus_pc_kernel_leaf(uintptr_t ip)
{
#ifdef PS5WL_PS5
    Dl_info info;
    if (dladdr((const void *)ip, &info)) {
        const char *name = venus_pc_module(&info);
        return name && !strncmp(name, "libkernel", sizeof("libkernel") - 1);
    }
#else
    (void)ip;
#endif
    return false;
}

static void venus_pc_report_exports(void)
{
    static const char *const exports[] = {
        "pthread_mutex_lock", "pthread_mutex_trylock", "pthread_mutex_unlock",
        "pthread_cond_wait", "pthread_cond_timedwait", "pthread_cond_signal", "pthread_cond_broadcast",
        "pthread_rwlock_rdlock", "pthread_rwlock_wrlock", "pthread_rwlock_unlock",
        "pthread_self", "pthread_getthreadid_np", "pthread_kill", "getrusage",
        "_umtx_op", "clock_gettime", "clock_nanosleep", "sceKernelGetProcessTime",
        "sceKernelGetProcessTimeCounter", "sceKernelGetTscFrequency", "sceKernelClockGettime",
        "sched_yield", "nanosleep", "usleep", "sceKernelUsleep", "sigreturn", "sigsuspend",
        "getcontext", "setcontext",
        "read", "write", "pread", "pwrite", "readv", "writev", "preadv", "pwritev",
        "ioctl", "poll", "ppoll", "select", "pselect", "kevent", "kqueue",
        "sceKernelWaitEqueue", "sceKernelTriggerUserEvent",
    };
    void *kernel = NULL;
#if defined(PS5WL_PS5) && defined(RTLD_NOLOAD)
    kernel = dlopen("libkernel_sys.sprx", RTLD_LAZY | RTLD_NOLOAD);
#endif
    for (size_t i = 0; i < sizeof(exports) / sizeof(exports[0]); i++) {
        void *addr = dlsym(kernel ? kernel : RTLD_DEFAULT, exports[i]);
        if (!addr && kernel)
            addr = dlsym(RTLD_DEFAULT, exports[i]);
        Dl_info info;
        if (!addr || !dladdr(addr, &info) || !info.dli_fbase) continue;
        const char *module = venus_pc_module(&info);
        if (module)
            ps5log("gpud venus pc export symbol=%s pc=%.32s+0x%" PRIxPTR,
                   exports[i], module, (uintptr_t)addr - (uintptr_t)info.dli_fbase);
    }
    if (kernel) dlclose(kernel);
}

static void venus_pc_handler(int signo, siginfo_t *info, void *context)
{
    (void)signo;
    (void)info;
    struct venus_pc_target *t = atomic_load_explicit(&pc_self, memory_order_relaxed);
    if (!t || atomic_load_explicit(&t->state, memory_order_acquire) != VENUS_PC_ARMED) return;

    uintptr_t ip = 0, sp = 0, fp = 0;
    t->rdi = t->rsi = 0;
    t->stack_top = 0;
    if (context && atomic_load_explicit(&t->in_batch, memory_order_relaxed)) {
/* PS5WL_HOST_PS5_VKR: the host build of the PS5 variant of the renderer (tests/venus-context-teardown.c) decodes the Linux ucontext */
#if defined(PS5WL_PS5) && !defined(PS5WL_HOST_PS5_VKR)
        /* Firmware sigaction prefix also used by gpud_stall_sample.h. */
        const mcontext_t *mc = &((const struct {
            unsigned char native_prefix[64]; mcontext_t machine;
        } *)context)->machine;
        if (mc->mc_len >= 256 && mc->mc_len <= 2048) {
            ip = mc->mc_rip;
            sp = mc->mc_rsp;
            fp = mc->mc_rbp;
            t->rdi = mc->mc_rdi;
            t->rsi = mc->mc_rsi;
        }
        const uintptr_t page_mask = 0x3fff;
#else
        const ucontext_t *uc = context;
        ip = uc->uc_mcontext.gregs[REG_RIP];
        sp = uc->uc_mcontext.gregs[REG_RSP];
        fp = uc->uc_mcontext.gregs[REG_RBP];
        t->rdi = uc->uc_mcontext.gregs[REG_RDI];
        t->rsi = uc->uc_mcontext.gregs[REG_RSI];
        const uintptr_t page_mask = 0xfff;
#endif
        /* The interrupted SP proves only the current page is accessible. */
        const uintptr_t end = (sp | page_mask) + 1;
        if (sp && !(sp & (sizeof(uintptr_t) - 1)) && end > sp)
            t->stack_top = *(const uintptr_t *)sp;
        for (unsigned i = 1; i < VENUS_PC_DEPTH; i++) {
            t->pc[i] = 0;
            if (!sp || (fp & 7) || fp < sp || end < 16 || fp > end - 16) {
                fp = 0;
                continue;
            }
            const uintptr_t *frame = (const uintptr_t *)fp;
            t->pc[i] = frame[1];
            fp = frame[0] > fp ? frame[0] : 0;
        }
    }
    t->op_at = atomic_load_explicit(&t->op, memory_order_relaxed);
    t->pc[0] = ip;
    atomic_store_explicit(&t->state, VENUS_PC_READY, memory_order_release);
}

/* A frameless native leaf can leave its immediate return here. A stack
 * value in a loaded image is only a candidate, not an unwind. */
static uintptr_t venus_pc_stack_candidate(uintptr_t top)
{
    Dl_info info;
    if (!top || !dladdr((const void *)(top - 1), &info)) return 0;
    const char *module = venus_pc_module(&info);
    if (!module || !strncmp(module, "libkernel", sizeof("libkernel") - 1)) return 0;
    return top;
}

/* The first frame of a walk that is outside libkernel: a ring asleep in libkernel's mutex code shows two libkernel frames and then the caller, which names the lock. */
static uintptr_t venus_pc_outer(const uintptr_t *pc)
{
    for (unsigned i = 1; i < VENUS_PC_DEPTH; i++) {
        Dl_info info;
        if (!pc[i]) break;
        if (!dladdr((const void *)(pc[i] - 1), &info)) continue;
        const char *module = venus_pc_module(&info);
        if (module && strncmp(module, "libkernel", sizeof("libkernel") - 1))
            return pc[i];
    }
    return 0;
}

static bool venus_pc_add(struct venus_pc_bin *bins, const struct venus_pc_target *t)
{
    const uintptr_t leaf = t->pc[0];
    const bool split_caller = venus_pc_kernel_leaf(leaf);
    const uintptr_t candidate = split_caller ? venus_pc_stack_candidate(t->stack_top) : 0;
    const uintptr_t site = split_caller ? t->pc[1] : 0;
    const uintptr_t outer = split_caller ? venus_pc_outer(t->pc) : 0;
    const size_t start = ((leaf >> 2) ^ (leaf >> 12) ^ (site >> 4) ^ (outer >> 6) ^
                          (candidate >> 4) ^ t->tid ^ ((size_t)t->op_at << 7)) % VENUS_PC_BINS;
    for (size_t i = 0; i < VENUS_PC_BINS; i++) {
        struct venus_pc_bin *b = &bins[(start + i) % VENUS_PC_BINS];
        if (!b->count) {
            *b = (struct venus_pc_bin){ .pc = {leaf, t->pc[1], t->pc[2]}, .outer = outer,
                                      .stack_candidate = candidate, .op = t->op_at,
                                      .ring = t->ring, .ctx = t->ctx, .tid = t->tid, .count = 1 };
            return true;
        }
        if (b->tid == t->tid && b->ring == t->ring && b->op == t->op_at && b->pc[0] == leaf &&
            (!split_caller || (b->pc[1] == site && b->outer == outer && b->stack_candidate == candidate))) {
            b->count++;
            return true;
        }
    }
    return false;
}

static int venus_pc_order(const void *a, const void *b)
{
    uint32_t x = ((const struct venus_pc_bin *)a)->count;
    uint32_t y = ((const struct venus_pc_bin *)b)->count;
    return (x < y) - (x > y);
}

static void venus_pc_label(char *out, size_t size, uintptr_t pc, char *symbol, size_t symbol_size)
{
    Dl_info info;
    if (pc && dladdr((const void *)pc, &info) && info.dli_fbase && venus_pc_module(&info)) {
        snprintf(out, size, "%.32s+0x%" PRIxPTR, venus_pc_module(&info),
                 pc - (uintptr_t)info.dli_fbase);
        if (symbol && info.dli_sname && info.dli_saddr && pc >= (uintptr_t)info.dli_saddr)
            snprintf(symbol, symbol_size, "%.48s+0x%" PRIxPTR, info.dli_sname,
                     pc - (uintptr_t)info.dli_saddr);
    } else {
        snprintf(out, size, "0x%" PRIxPTR, pc);
    }
}

#if defined(PS5WL_PS5) || defined(VENUS_PC_TEST_CALIBRATION)
/* Validate the firmware's delivered ucontext against code deliberately free
 * of native calls; a second control exercises only native mutex calls. */
struct venus_pc_calibration {
    struct venus_pc_target target;
    _Atomic bool ready, stop;
    bool mutex;
};

extern const char venus_pc_probe_begin[], venus_pc_probe_end[];
_Static_assert(sizeof(_Atomic bool) == 1, "probe spin loop reads one byte");

static void *venus_pc_calibration_target(void *arg)
{
    struct venus_pc_calibration *c = arg;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, pc_signal);
    if (pthread_sigmask(SIG_UNBLOCK, &mask, NULL)) return NULL;
    atomic_store_explicit(&pc_self, &c->target, memory_order_relaxed);
    atomic_store_explicit(&c->ready, true, memory_order_release);
    if (c->mutex) {
        pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
            pthread_mutex_lock(&lock);
            pthread_mutex_unlock(&lock);
        }
        pthread_mutex_destroy(&lock);
    } else {
        __asm__ volatile(
            ".globl venus_pc_probe_begin, venus_pc_probe_end\n"
            "venus_pc_probe_begin:\n"
            "1: pause\n"
            "cmpb $0, (%0)\n"
            "je 1b\n"
            "venus_pc_probe_end:\n"
            : : "r" (&c->stop) : "memory", "cc");
    }
    atomic_store_explicit(&pc_self, NULL, memory_order_relaxed);
    return NULL;
}

static bool venus_pc_is_getcontext(uintptr_t pc)
{
    Dl_info info;
    if (!pc || !dladdr((void *)pc, &info) || !info.dli_sname) return false;
    return !strcmp(info.dli_sname, "getcontext") ||
           !strncmp(info.dli_sname, "dar03AOn+nM#", sizeof("dar03AOn+nM#") - 1);
}

static void venus_pc_calibrate(bool mutex, unsigned rounds, uintptr_t artifact[3])
{
    struct venus_pc_calibration c = { .target.in_batch = true, .mutex = mutex };
    pthread_t thread;
    const int rc = pthread_create(&thread, NULL, venus_pc_calibration_target, &c);
    if (rc) {
        ps5log("gpud venus pc calibration mode=%s create_rc=%d", mutex ? "mutex" : "spin", rc);
        return;
    }
    unsigned requests = 0, valid = 0, expected = 0, ctx_hits = 0, repeated = 0;
    uintptr_t signature[3] = {0};
    const struct timespec pause = { .tv_nsec = 5000000 };
    for (unsigned i = 0; i <= rounds && !atomic_load_explicit(&pc_stop, memory_order_relaxed); i++) {
        if (atomic_load_explicit(&c.target.state, memory_order_acquire) == VENUS_PC_READY) {
            const uintptr_t ip = c.target.pc[0];
            if (ip) valid++;
            if (ip >= (uintptr_t)venus_pc_probe_begin && ip < (uintptr_t)venus_pc_probe_end)
                expected++;
            if (venus_pc_is_getcontext(ip)) {
                if (!ctx_hits)
                    memcpy(signature, c.target.pc, sizeof(signature));
                if (!memcmp(signature, c.target.pc, sizeof(signature)))
                    repeated++;
                ctx_hits++;
            }
            atomic_store_explicit(&c.target.state, VENUS_PC_IDLE, memory_order_relaxed);
        }
        if (i == rounds) break;
        if (atomic_load_explicit(&c.ready, memory_order_acquire) &&
            atomic_load_explicit(&c.target.state, memory_order_relaxed) == VENUS_PC_IDLE) {
            atomic_store_explicit(&c.target.state, VENUS_PC_ARMED, memory_order_release);
            if (!pthread_kill(thread, pc_signal))
                requests++;
            else
                atomic_store_explicit(&c.target.state, VENUS_PC_IDLE, memory_order_relaxed);
        }
        nanosleep(&pause, NULL);
    }
    atomic_store_explicit(&c.stop, true, memory_order_relaxed);
    pthread_join(thread, NULL);
    if (!mutex && repeated >= 2)
        memcpy(artifact, signature, sizeof(signature));
    char leaf[64], frame[64], parent[64];
    venus_pc_label(leaf, sizeof(leaf), signature[0], NULL, 0);
    venus_pc_label(frame, sizeof(frame), signature[1], NULL, 0);
    venus_pc_label(parent, sizeof(parent), signature[2], NULL, 0);
    ps5log("gpud venus pc calibration mode=%s requests=%u valid=%u spin=%u getcontext=%u repeated=%u "
           "signature=%s,%s,%s", mutex ? "mutex" : "spin", requests, valid, expected,
           ctx_hits, repeated, leaf, frame, parent);
}
#endif

static void venus_pc_report(struct venus_pc_bin *bins, unsigned sent, unsigned received,
                            unsigned outside, unsigned overflow, unsigned artifacts)
{
    if (!sent && !received && !outside) return;
    qsort(bins, VENUS_PC_BINS, sizeof(*bins), venus_pc_order);
    unsigned shown = 0;
    for (unsigned i = 0; i < VENUS_PC_REPORT && bins[i].count; i++) {
        const struct venus_pc_bin *b = &bins[i];
        char leaf[64], caller[64], parent[64], candidate[64], symbol[64] = "-";
        char frame_sym[64] = "-", parent_sym[64] = "-", outer[64] = "-", outer_sym[64] = "-";
        venus_pc_label(leaf, sizeof(leaf), b->pc[0], symbol, sizeof(symbol));
        venus_pc_label(caller, sizeof(caller), b->pc[1], NULL, 0);
        venus_pc_label(parent, sizeof(parent), b->pc[2], NULL, 0);
        if (venus_pc_kernel_leaf(b->pc[0])) {
            char ignored[64];
            if (b->pc[1])
                venus_pc_label(ignored, sizeof(ignored), b->pc[1] - 1, frame_sym, sizeof(frame_sym));
            if (b->pc[2])
                venus_pc_label(ignored, sizeof(ignored), b->pc[2] - 1, parent_sym, sizeof(parent_sym));
        }
        venus_pc_label(candidate, sizeof(candidate), b->stack_candidate, NULL, 0);
        if (b->outer) {
            char ignored[64];
            venus_pc_label(outer, sizeof(outer), b->outer, NULL, 0);
            venus_pc_label(ignored, sizeof(ignored), b->outer - 1, outer_sym, sizeof(outer_sym));
        }
        shown += b->count;
        ps5log("gpud venus pc tid=%u ctx=%u ring=%" PRIx64 " op=%u n=%u pc=%s sym=%s"
               " example_frames=%s,%s stack_top_candidate=%s frame_syms=%s,%s outer=%s outer_sym=%s",
               b->tid, b->ctx, b->ring, b->op, b->count, leaf, symbol, caller, parent, candidate,
               frame_sym, parent_sym, outer, outer_sym);
    }
    ps5log("gpud venus pc window requests=%u valid=%u outside_or_invalid=%u overflow=%u shown=%u"
           " signal_artifacts=%u", sent, received, outside, overflow, shown, artifacts);
    memset(bins, 0, VENUS_PC_BINS * sizeof(*bins));
}

static void *venus_pc_main(void *unused)
{
    (void)unused;
    uintptr_t artifact[3] = {0};
#ifdef PS5WL_PS5
    venus_pc_calibrate(false, 160, artifact);
    venus_pc_calibrate(true, 160, artifact);
#endif
    static struct venus_pc_bin bins[VENUS_PC_BINS];   /* static: 2048 bins are too much for a thread's stack */
    unsigned sent = 0, received = 0, outside = 0, overflow = 0, artifacts = 0, next = 0;
    struct { bool set; char who[160]; uintptr_t rip, rdi, rsi; } waiter;
    uint32_t random = UINT32_C(0x8257946d);
    uint64_t report_at = venus_mono_ns() + VENUS_PC_REPORT_NS;
    while (!atomic_load_explicit(&pc_stop, memory_order_relaxed)) {
        waiter.set = false;
        pthread_mutex_lock(&pc_lock);
        for (unsigned i = 0; i < VENUS_PC_TARGETS; i++) {
            struct venus_pc_target *t = &pc_targets[i];
            if (!t->live || atomic_load_explicit(&t->state, memory_order_acquire) != VENUS_PC_READY) continue;
            if (!t->pc[0]) outside++;
            else if (artifact[0] && !memcmp(artifact, t->pc, sizeof(artifact))) artifacts++;
            else {
                received++;
                if (!venus_pc_add(bins, t)) overflow++;
                const uint64_t sample_ns = venus_mono_ns();
                if (venus_pc_wait_note(&t->wait, venus_pc_kernel_leaf(t->pc[0]), t->rdi, t->rsi, sample_ns) && !waiter.set) {
                    waiter.set = true;
                    snprintf(waiter.who, sizeof(waiter.who), "ring ctx=%u ring=%" PRIx64 " tid=%u op=%u waited_ms=%" PRIu64, t->ctx, t->ring, t->tid,
                             t->op_at, (sample_ns - t->wait.since_ns) / UINT64_C(1000000));
                    waiter.rip = t->pc[0];
                    waiter.rdi = t->rdi;
                    waiter.rsi = t->rsi;
                }
            }
            atomic_store_explicit(&t->state, VENUS_PC_IDLE, memory_order_relaxed);
        }
        for (unsigned off = 0; off < VENUS_PC_TARGETS; off++) {
            unsigned i = (next + off) % VENUS_PC_TARGETS;
            struct venus_pc_target *t = &pc_targets[i];
            if (!t->live || !atomic_load_explicit(&t->in_batch, memory_order_relaxed) ||
                atomic_load_explicit(&t->state, memory_order_relaxed) != VENUS_PC_IDLE) continue;
            next = (i + 1) % VENUS_PC_TARGETS;
            atomic_store_explicit(&t->state, VENUS_PC_ARMED, memory_order_release);
            if (!pthread_kill(t->thread, pc_signal)) sent++;
            else atomic_store_explicit(&t->state, VENUS_PC_IDLE, memory_order_relaxed);
            break;
        }
        pthread_mutex_unlock(&pc_lock);
        /* outside the lock: the owner's sample takes up to 200 ms a thread */
        if (waiter.set && ps5wl_gpud_stall_ring_waiter)
            ps5wl_gpud_stall_ring_waiter(waiter.who, waiter.rip, waiter.rdi, waiter.rsi);

        const uint64_t now = venus_mono_ns();
        if (now >= report_at) {
            venus_pc_report(bins, sent, received, outside, overflow, artifacts);
            sent = received = outside = overflow = artifacts = 0;
            report_at = now + VENUS_PC_REPORT_NS;
        }
        /* Jitter avoids a fixed phase relative to Present or ring batches. */
        random = random * UINT32_C(1664525) + UINT32_C(1013904223);
        const struct timespec nap = { .tv_nsec = 4000000 + ((random >> 16) % 8000) * 1000L };
        nanosleep(&nap, NULL);
    }
    venus_pc_report(bins, sent, received, outside, overflow, artifacts);
    return NULL;
}

static void venus_pc_start(unsigned context)
{
    pc_signal = SIGRTMIN + VENUS_PC_SIGNAL_OFFSET;
    if (pc_signal >= SIGRTMAX || sigaction(pc_signal, NULL, &pc_old_signal) ||
        pc_old_signal.sa_handler != SIG_DFL) {
        ps5log("gpud venus pc disabled: diagnostic signal %d unavailable", pc_signal);
        return;
    }
    struct sigaction action = { .sa_sigaction = venus_pc_handler, .sa_flags = SA_SIGINFO | SA_RESTART };
    sigemptyset(&action.sa_mask);
    if (sigaction(pc_signal, &action, NULL)) {
        ps5log("gpud venus pc disabled: cannot install diagnostic signal %d handler", pc_signal);
        return;
    }
    pc_context = context;
    atomic_store_explicit(&pc_stop, false, memory_order_relaxed);
    const int rc = pthread_create(&pc_thread, NULL, venus_pc_main, NULL);
    if (rc) {
        sigaction(pc_signal, &pc_old_signal, NULL);
        ps5log("gpud venus pc disabled: pthread_create rc=%d", rc);
        return;
    }
    pc_started = true;
    ps5log("gpud venus pc enabled ctx=%u signal=%d report_s=%u targets=%u", context, pc_signal,
           (unsigned)(VENUS_PC_REPORT_NS / UINT64_C(1000000000)), VENUS_PC_TARGETS);
    venus_pc_report_exports();
}

static void venus_pc_stop(void)
{
    if (!pc_started) return;
    atomic_store_explicit(&pc_stop, true, memory_order_relaxed);
    pthread_join(pc_thread, NULL);
    struct sigaction current;
    if (!sigaction(pc_signal, NULL, &current) &&
        (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == venus_pc_handler)
        sigaction(pc_signal, &pc_old_signal, NULL);
    pc_started = false;
}

static void venus_pc_register(struct venus_metrics *m)
{
    if (!pc_started || (pc_context && pc_context != m->ctx_id)) return;
    sigset_t signal, previous;
    sigemptyset(&signal);
    sigaddset(&signal, pc_signal);
    bool mask_error = false;
    pthread_mutex_lock(&pc_lock);
    for (unsigned i = 0; i < VENUS_PC_TARGETS; i++) {
        struct venus_pc_target *t = &pc_targets[i];
        if (t->live) continue;
        int rc = pthread_sigmask(SIG_UNBLOCK, &signal, &previous);
        if (rc) {
            mask_error = true;
            break;
        }
        t->signal_was_blocked = sigismember(&previous, pc_signal) == 1;
        t->thread = pthread_self();
#ifdef PS5WL_PS5
        t->tid = pthread_getthreadid_np();
#else
        t->tid = gettid();
#endif
        t->ctx = m->ctx_id;
        t->ring = m->ring_id;
        memset(&t->wait, 0, sizeof(t->wait));
        atomic_store_explicit(&t->op, VENUS_PC_OP_BETWEEN, memory_order_relaxed);
        atomic_store_explicit(&t->in_batch, false, memory_order_relaxed);
        atomic_store_explicit(&t->state, VENUS_PC_IDLE, memory_order_relaxed);
        atomic_store_explicit(&pc_self, t, memory_order_relaxed);
        m->pc_in_batch = &t->in_batch;
        m->pc_op = &t->op;
        t->live = true;
        break;
    }
    pthread_mutex_unlock(&pc_lock);
    if (mask_error)
        ps5log("gpud venus pc skipped ctx=%u: cannot unblock diagnostic signal %d", m->ctx_id, pc_signal);
    else if (!m->pc_in_batch)
        ps5log("gpud venus pc skipped ctx=%u: all sampler slots in use", m->ctx_id);
}

static void venus_pc_unregister(void)
{
    struct venus_pc_target *t = atomic_load_explicit(&pc_self, memory_order_relaxed);
    if (!t) return;
    pthread_mutex_lock(&pc_lock);
    /* No sender can target this slot after live is cleared. Ring teardown
     * joins the thread before gpud restores the process-wide disposition. */
    const bool restore_mask = t->signal_was_blocked;
    t->live = false;
    atomic_store_explicit(&pc_self, NULL, memory_order_relaxed);
    pthread_mutex_unlock(&pc_lock);
    if (restore_mask) {
        sigset_t signal;
        sigemptyset(&signal);
        sigaddset(&signal, pc_signal);
        pthread_sigmask(SIG_BLOCK, &signal, NULL);
    }
}
#else
static void venus_pc_start(unsigned context) { (void)context; }
static void venus_pc_stop(void) {}
static void venus_pc_register(struct venus_metrics *m) { (void)m; }
static void venus_pc_unregister(void) {}
#endif
