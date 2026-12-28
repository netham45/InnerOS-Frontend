#ifdef PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#define PS5WL_GPUD_SUBMIT_PC_PROFILE 1
#else
#define _GNU_SOURCE
#include "vtest.h"
#include "ps5wl_gpud.h"
#include <assert.h>
#include <stdarg.h>
#include "thread_profile.h"
#include "gpud_core.h"
#include "gpud_guest.h"
#include "ps5wl_gpu_guest.h"
#include "gpud_limits.h"
#include "venus_metrics.h"
#ifdef PS5WL_PS5
#include "ps5log.h"
#include "venus/vkr_renderer.h"
#elif !(defined(PS5WL_GPUD_LOG_FWD) && PS5WL_GPUD_LOG_FWD) && !defined(PS5WL_GPUD_INPLACE_TEST)
#include <stdio.h>
#include <stdarg.h>
static void ps5log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ps5log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
#endif
#include "gpud_worker_watch.h"
#include <sys/ioctl.h>
#include "ps5wl_gpu_trace_writer.h"
#include "unix_listener.h"
#include "vtest_protocol.h"
#include "gpud_fair_lock.h"
#include "gpud_query_retry.h"
#include "gpud_renderer_wait.h"
#include "gpud_dispatch_trace.h"
#include "gpud_submit_diag.h"
#include "gpud_res_trace.h"
#include "gpud_res_watch.h"
#ifdef PS5WL_GPU_TIMELINE
#include "gpu_timeline.h"
#endif
#include "ps5wl_fpmode.h"
#ifdef PS5WL_GPUD
#include "virglrenderer.h"
#include "virgl_hw.h"
#include "virgl_resource.h"
#include "virgl_protocol.h"
#include "vrend/vrend_winsys.h"
#include "pipe/p_state.h"
#include "util/u_format.h"
#include "util/u_hash_table.h"
#include "util/u_math.h"
#include "util/anon_file.h"
#include "util/u_pointer.h"
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
#include <EGL/egl.h>
#include <GL/gl.h>
#include <vulkan/vulkan.h>
#include <GL/mesa_glinterop.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/mman.h>
#ifdef PS5WL_GPUD_INPLACE_TEST
#include <semaphore.h>
#endif
#if PS5WL_GPUD_SLOW_REQUEST && !defined(PS5WL_PS5)
#include <sys/resource.h>
#endif
/* In-place guest backing (RAMMAP windows lent to vrend as borrowed iovs) is
 * the PS5 route; the host test build (-DPS5WL_GPUD_INPLACE_TEST) compiles the
 * identical code against a fake core so its wire and vrend behavior are
 * tested natively. */
#if defined(PS5WL_PS5) || defined(PS5WL_GPUD_INPLACE_TEST)
#define PS5WL_GPUD_INPLACE 1
#define PS5WL_GPUD_SCANOUT_REG 1 /* scanout handle registry (3D images on PS5, dumb windows on both) */
#include "ps5_attach_runs_wire.h"
#include "ps5_dumb_scanout_wire.h"
#endif
/* The RAMMAP HALT quiesce tick (and the post-core-release forget path) is the PS5 watchdog's job; the
 * host in-place test build compiles the same code and its harness drives it. */
#if defined(PS5WL_GPUD) && (defined(PS5WL_PS5) || defined(PS5WL_GPUD_INPLACE_TEST))
#define PS5WL_GPUD_QUIESCE 1
#endif
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
#include <stdarg.h>
static void ps5log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ps5log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
#endif
#if !defined(PS5WL_PS5) && defined(PS5WL_GPUD_INPLACE_TEST) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* RTLD_DEFAULT for the winsys retire-state lookup (host in-place test build) */
#endif
#if !defined(PS5WL_PS5)
#include <dlfcn.h>
#endif
#ifdef PS5WL_PS5
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/thr.h>      /* thr_self / thr_kill: the thread count in the phase-hist host line */
#include <dlfcn.h>
#include <ucontext.h>
#include "ps5log.h"
#endif

/* Advertise persistent GL buffers only when the real HOST3D SHM bridge is
 * included. The console-proven virgl path stays at GL 4.3 by default. */
#ifndef PS5WL_GPUD_HOST3D
#define PS5WL_GPUD_HOST3D 0
#endif
/* A diagnostic-only five-second idle snapshot of the last Venus vtest command.
 * Disabled in production so ordinary idle clients keep their infinite poll. */
/* Per-section timing of every vrend draw (patch 0058): off unless the build asks for it (gpu-server/build.py --draw-sections). */
#ifndef PS5WL_GPUD_DRAW_SECTIONS
#define PS5WL_GPUD_DRAW_SECTIONS 0
#endif
#ifndef PS5WL_GPUD_VTEST_TRACE
#define PS5WL_GPUD_VTEST_TRACE 0
#endif
/* PS5 production trace; native tests may opt in without enabling the watchdog. */
#ifndef PS5WL_GPUD_SLOW_REQUEST
#ifdef PS5WL_PS5
#define PS5WL_GPUD_SLOW_REQUEST 1
#else
#define PS5WL_GPUD_SLOW_REQUEST 0
#endif
#endif
#endif /* PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST */
/* All-request phase histograms (vtest/gpud_phase_hist.h; on in the CI frontend workflow, off for a bare build.py call): per
 * command wall time and per-stage time, vrend fence submit-to-retire latency
 * and what woke the fence poll. Built with gpu-server/build.py ps5 --phase-hist
 * (or -Dphase_hist=true on the host). It rides on the slow-request stage clock,
 * which it therefore requires. */
#ifndef PS5WL_GPUD_LOG_FWD
#define PS5WL_GPUD_LOG_FWD 0
#endif
/* The guest-resource census (`gpud res-shape`, `gpud guest-res`): what the guest's virgl resources need by creating context and shape, against created and destroyed counts.  The desktop's GPU
 * memory is made here (kwin and the Steam web helper draw with virgl GL), and the census was compiled in only with the stderr forwarder (LOG_FWD), so no release ever printed it.  On in every
 * build; PS5WL_GPUD_RES_CENSUS=0 turns it off. */
#ifndef PS5WL_GPUD_RES_CENSUS
#define PS5WL_GPUD_RES_CENSUS 1
#endif
/* The per-resource lifetime lines (`gpud res create|attach|unref|xfer`, gpud_res_trace.h): bounded per connection, on with the census they join; PS5WL_GPUD_RES_TRACE=0 turns them off. */
#ifndef PS5WL_GPUD_RES_TRACE
#define PS5WL_GPUD_RES_TRACE PS5WL_GPUD_RES_CENSUS
#endif
#if PS5WL_GPUD_LOG_FWD
#include "gpud_tsprobe.h"
#if !defined(PS5WL_PS5) && !defined(PS5WL_GPUD_INPLACE_TEST) /* the in-place test build defines ps5log above */
#include <stdarg.h>
/* Native hosts have no ps5log: the log-forwarding diagnostics (refusal / transfer / post-mortem lines) print to stderr. */
__attribute__((weak)) void ps5log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
#endif
#endif
#ifndef PS5WL_GPUD_CAPTURE_DEFAULT
#define PS5WL_GPUD_CAPTURE_DEFAULT 0
#endif
#ifndef PS5WL_GPUD_PHASE_HIST
#define PS5WL_GPUD_PHASE_HIST 0
#endif
#if PS5WL_GPUD_PHASE_HIST
#if !PS5WL_GPUD_SLOW_REQUEST
#error PS5WL_GPUD_PHASE_HIST needs PS5WL_GPUD_SLOW_REQUEST=1
#endif
#include "gpud_phase_hist.h"
#if defined(PS5WL_PS5)
#include "gpud_submit_trace.h"
#endif
#endif

/* Diagnostic opt-in: no signal handler, TLS, or sampling in ordinary builds.
 * The host fixture includes this exact sampler with Linux's ucontext decoder;
 * production decodes only the firmware-measured PS5 native context. */
#ifndef PS5WL_GPUD_SUBMIT_PC_PROFILE
#define PS5WL_GPUD_SUBMIT_PC_PROFILE 0
#endif
/* The stall sampler is always built (it costs nothing until a worker sits in one request for GPUD_STALL_SAMPLE_MS): it names where a worker
 * stalled in one request, and the holder of a global lock, are blocked (rip, frames, stack scan resolved with dladdr): gpud_stall_sample.h.
 * The bare PC histogram (GPU_SUBMIT_PC_PROFILE=1) replaces it; only one of the two is installed. */
#ifndef PS5WL_GPUD_STALL_SAMPLE
#define PS5WL_GPUD_STALL_SAMPLE (!PS5WL_GPUD_SUBMIT_PC_PROFILE)
#endif
#if PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
#include "gpud_stall_sample.h"
#include "gpud_stall_kproc.h"
#endif
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && ((defined(PS5WL_PS5) && defined(PS5WL_GPUD)) || defined(PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST))
#define GPUD_SUBMIT_PC_CAP 32u
struct gpud_submit_pc_request {
    uintptr_t pcs[GPUD_SUBMIT_PC_CAP];
    volatile sig_atomic_t valid, invalid;
    unsigned attempts, send_failed;
    uint64_t started_ms;
    pthread_t thread;
};
struct gpud_submit_pc_slot {
    struct gpud_submit_pc_request *request; /* guarded by gpud_submit_pc_lock */
};
static pthread_mutex_t gpud_submit_pc_lock = PTHREAD_MUTEX_INITIALIZER;
_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "submit-PC handler needs lock-free TLS");
static _Thread_local _Atomic(struct gpud_submit_pc_request *) gpud_submit_pc_current;
static bool gpud_submit_pc_enabled;

static uint64_t gpud_submit_pc_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static void gpud_submit_pc_handler(int signal_number, siginfo_t *info, void *context)
{
    (void)signal_number;
    (void)info;
    struct gpud_submit_pc_request *r =
        atomic_load_explicit(&gpud_submit_pc_current, memory_order_relaxed);
    if (!r) return;
    uintptr_t pc = 0;
    bool valid = false;
#ifdef PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST
    if (context) {
        pc = (uintptr_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
        valid = pc != 0;
    }
#else
    if (context) {
        /* PS5 signal ucontext's measured native prefix is 64 bytes.
         * Validate mc_len before accessing mc_rip; never follow stack/PC. */
        const mcontext_t *mc = &((const struct {
            unsigned char native_prefix[64]; mcontext_t machine;
        } *)context)->machine;
        if (mc->mc_len >= 256 && mc->mc_len <= 2048) {
            pc = (uintptr_t)mc->mc_rip;
            valid = pc != 0;
        }
    }
#endif
    if (!valid) {
        r->invalid++;
    } else if (r->valid < (sig_atomic_t)GPUD_SUBMIT_PC_CAP) {
        r->pcs[r->valid++] = pc;
    }
}
/* Install before workers start, and only when neither another consumer nor
 * the caller's blocked signal mask would make SIGUSR1 unsafe to use. */
static bool gpud_submit_pc_install(void)
{
    struct sigaction previous;
    sigset_t mask;
    if (sigaction(SIGUSR1, NULL, &previous) ||
        previous.sa_handler != SIG_DFL ||
        pthread_sigmask(SIG_SETMASK, NULL, &mask) ||
        sigismember(&mask, SIGUSR1) != 0)
        return false;
    struct sigaction action = { .sa_sigaction = gpud_submit_pc_handler,
                                .sa_flags = SA_SIGINFO };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) return false;
    gpud_submit_pc_enabled = true;
    return true;
}
static void gpud_submit_pc_uninstall(void)
{
    if (!gpud_submit_pc_enabled) return;
    struct sigaction current;
    if (!sigaction(SIGUSR1, NULL, &current) &&
        (current.sa_flags & SA_SIGINFO) &&
        current.sa_sigaction == gpud_submit_pc_handler) {
        struct sigaction restore = {.sa_handler = SIG_DFL};
        sigemptyset(&restore.sa_mask);
        sigaction(SIGUSR1, &restore, NULL);
    }
    gpud_submit_pc_enabled = false;
}
/* Worker-only. A preexisting per-worker mask disables this request. */
static bool gpud_submit_pc_begin(struct gpud_submit_pc_slot *slot,
                                 struct gpud_submit_pc_request *r)
{
    sigset_t mask;
    if (!gpud_submit_pc_enabled ||
        pthread_sigmask(SIG_SETMASK, NULL, &mask) ||
        sigismember(&mask, SIGUSR1) != 0)
        return false;
    memset(r, 0, sizeof(*r));
    r->thread = pthread_self();
    r->started_ms = gpud_submit_pc_now();
    atomic_store_explicit(&gpud_submit_pc_current, r, memory_order_relaxed);
    pthread_mutex_lock(&gpud_submit_pc_lock);
    slot->request = r;
    pthread_mutex_unlock(&gpud_submit_pc_lock);
    return true;
}
/* Called by the existing 1 Hz watchdog; never waits for the target worker. */
static void gpud_submit_pc_tick(struct gpud_submit_pc_slot *slot, uint64_t now)
{
    pthread_mutex_lock(&gpud_submit_pc_lock);
    struct gpud_submit_pc_request *r = slot->request;
    if (r && now >= r->started_ms && now - r->started_ms >= 1000 &&
        r->attempts < GPUD_SUBMIT_PC_CAP) {
        r->attempts++;
        if (pthread_kill(r->thread, SIGUSR1)) r->send_failed++;
    }
    pthread_mutex_unlock(&gpud_submit_pc_lock);
}
/* Mask before unpublishing: a signal sent on the prior watchdog tick cannot
 * arrive in the next request (even when pthread IDs/watch slots get reused).
 * Zero-timeout sigtimedwait drains only already-pending signals for this
 * thread; no polling thread and no waiting for delivery. */
static void gpud_submit_pc_end(struct gpud_submit_pc_slot *slot,
                               struct gpud_submit_pc_request *r,
                               unsigned ctx, uint32_t command)
{
    sigset_t blocked, old;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    int masked = pthread_sigmask(SIG_BLOCK, &blocked, &old);
    pthread_mutex_lock(&gpud_submit_pc_lock);
    slot->request = NULL;
    pthread_mutex_unlock(&gpud_submit_pc_lock);
    if (!masked) {
        struct timespec zero = {0, 0};
        while (sigtimedwait(&blocked, NULL, &zero) == SIGUSR1) {}
    }
    atomic_store_explicit(&gpud_submit_pc_current, NULL, memory_order_relaxed);
    if (!masked) pthread_sigmask(SIG_SETMASK, &old, NULL);
    uint64_t elapsed = gpud_submit_pc_now() - r->started_ms;
    if (elapsed <= 1000) return;
    char line[896]; /* ps5log's 1024-byte physical line includes its prefix. */
    int n = snprintf(line, sizeof(line),
                     "gpud submit-pc ctx=%u cmd=%u elapsed_ms=%llu attempts=%u valid=%d invalid=%d send_failed=%u missed=%u histogram=",
                     ctx, command, (unsigned long long)elapsed, r->attempts,
                     (int)r->valid, (int)r->invalid, r->send_failed,
                     r->attempts >= (unsigned)(r->valid + r->invalid + r->send_failed) ?
                         r->attempts - (unsigned)(r->valid + r->invalid + r->send_failed) : 0);
    for (sig_atomic_t i = 0; i < r->valid && n > 0 && n < (int)sizeof(line); i++) {
        unsigned count = 1;
        bool duplicate = false;
        for (sig_atomic_t j = 0; j < i; j++) if (r->pcs[j] == r->pcs[i]) duplicate = true;
        if (duplicate) continue;
        for (sig_atomic_t j = i + 1; j < r->valid; j++)
            if (r->pcs[j] == r->pcs[i]) count++;
        n += snprintf(line + n, sizeof(line) - (size_t)n, " 0x%llx:%u",
                      (unsigned long long)r->pcs[i], count);
    }
#ifdef PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST
    extern void gpud_submit_pc_test_log(const char *);
    gpud_submit_pc_test_log(line);
#else
    ps5log("%s", line);
#endif
}
#endif

#ifndef PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST

#define LIMIT 4096u
/* An unsignalled SYNC_WAIT past its deadline keeps its pipe (never written) until its points are reached; only while more than
 * EXPIRED_WAIT_KEEP such entries exist are those older than EXPIRED_WAIT_GRACE_MS past their deadline closed (check_waits): the guest
 * polls its copy for the same timeout and must see "not readable", never a hang-up, even if its thread starts that poll late. */
#define EXPIRED_WAIT_KEEP 256u
#define EXPIRED_WAIT_GRACE_MS 30000u
/* Live resources of one connection. NOT tied to LIMIT (sync slots, pending fences): g44's Superposition keeps ~4000 live backed
 * resources and more; a resource is a hash entry plus a struct, no array is sized by this. */
#define RESOURCE_LIMIT 65536u
#define BLOB_TICKETS 64u          /* blobs a connection may announce ahead of the server's answers (VCMD_RESOURCE_CREATE_BLOB_TICKET) */
#define MAX_CLIENTS 64u /* Includes the guest's anchor socket and transient GL probes. */
#define MAX_WORDS (4u * 1024u * 1024u)
struct sync { uint64_t value; bool live; };
struct point { uint32_t id; uint64_t value; };
struct pending { struct pending *next, *newer; uint64_t fence, submitted_ms;
#if PS5WL_GPUD_PHASE_HIST
    uint64_t submitted_ns;
#endif
    uint32_t ring; unsigned count; struct point points[]; };
struct waiting { struct waiting *next; int readfd, writefd; uint64_t deadline, capture_slot;
#if PS5WL_PF
    uint64_t pf_request, pf_start;
#endif
    bool any; unsigned count; struct point points[]; };
/* The shared-memory object behind a resource of this connection (an own blob or an import), by identity: the compositor resolves a linux-dmabuf descriptor with it (S2). */
/* A game holds thousands of Venus blobs on one connection, and every UNREF looks one up.  Their ids come in sequence. */
#define OWNED_BUCKETS 256u
struct owned {
    struct owned *next, *indexed_next, **indexed_link;
    struct client *client;
    uint32_t id;
    dev_t dev;
    ino_t ino;
};
/* The identity of a guest-page Venus blob in the owned index and the alias registry: no file, its id. */
#define GPUD_GUEST_DEV ((dev_t)-2)
static inline struct stat guest_identity(uint32_t id)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_dev = GPUD_GUEST_DEV;
    st.st_ino = id;
    return st;
}

static int wait_resource_idle_key(const struct stat *key, unsigned timeout_ms, bool require_owner, bool untimed);
#ifdef PS5WL_GPUD
struct virgl_resource_waiter {
    struct virgl_resource_waiter *next;
    pthread_cond_t ready;
    bool complete;
};
/* A waiter is linked under virgl_lock. The wait lock covers only the
 * condition handoff to waiters on that resource, never a native call. */
static pthread_mutex_t virgl_resource_wait_lock = PTHREAD_MUTEX_INITIALIZER;
/* Distinct VirGL IDs can import the same live Venus file. Its renderer
 * wrappers and inherited native bindings share one access lane. */
struct virgl_venus_alias {
    struct virgl_venus_alias *next, **link;
    dev_t dev;
    ino_t ino;
    unsigned references;             /* alias lifetime lock, not renderer lock */
    struct client *owner;             /* renderer registry lock */
    struct virgl_resource_waiter *waiters;
};
static pthread_mutex_t virgl_venus_alias_lock = PTHREAD_MUTEX_INITIALIZER;
static struct virgl_venus_alias *virgl_venus_aliases[256];

struct gpud_virgl_resource {
    uint32_t id, target, format, width, height, depth, array_size, last_level;
    struct gpud_guest_map *storage; /* guest pages bound as the texture/buffer storage (CREATE_GLOBAL_STORAGE); unmapped with the last reference */
    uint32_t bind, flags, samples; /* the guest's creation arguments (diagnostics) */
    bool watch;                    /* a texture of the shape whose command sequence is followed (res_watch_shape, gpud_res_watch.h) */
#if PS5WL_GPUD_RES_CENSUS
    uint64_t created_ms;           /* post-mortem of a context error naming this resource */
    bool guest_res_counted;        /* in guest_res_live_bytes (LOG_FWD census) */
    uint32_t creator_ctx;
    char creator_name[24];
#endif
    uint64_t serial;       /* creation order, never reused: a guest resource id is (the kernel recycles the lowest free one) */
    unsigned references;
    unsigned scanout_exports_inflight;
    bool publicly_shared; /* index every live attachment in its owner's access set */
    bool native_access;
    bool external_alias, retained_bindings; /* use the audited narrow renderer path */
    struct client *submit_owner; /* decoder's conservative attached access set */
    struct virgl_resource_waiter *access_waiters;
    struct client *private_owner; /* borrowed while this connection holds an attachment */
    /* Used only once a modeled native texture/buffer outlives UNREF. */
    struct virgl_ref *binding_refs;
    atomic_uint binding_references; /* registry + native release callback + retained attachments */
    atomic_bool binding_dead;
    bool binding_watched;
    bool preparing;       /* registry reservation, with no attached references yet */
    bool retiring, unproved_writer;    /* no further use once release or an unresolved EOF is observed */
    struct iovec staging;
    /* Host3d storage is a separate SHM object. vrend owns the live
     * mapping, even if an object binding outlives this ID. */
    size_t blob_size;
#ifdef PS5WL_GPUD_INPLACE
    /* The renderer iovs point directly at donated guest pages.
     * The RAMMAP token remains live through DETACH, UNREF and peer EOF until
     * every underlying window has actually been unmapped. */
    struct ps5wl_gpud_rammap_run *inplace_runs;
    struct iovec *inplace_iovs;
    void *inplace_token;
    uint32_t inplace_total, inplace_received, inplace_owner;
    uint64_t inplace_bytes;
    struct gpud_virgl_resource *inplace_next, *inplace_prev;
    bool inplace_linked;
    bool inplace_renderer_attached, inplace_orphaned;
#endif
    bool backing_attached, backing_busy;
    bool storage_listed;    /* `storage` is on virgl_released already */
    /* A high-bit Venus resource imported into vrend owns its own SHM fd;
     * these fields are separate from the host3d blob's blob_size. */
    struct virgl_venus_alias *venus_import;
    uint64_t venus_size;
    bool venus_guest;              /* venus_import over guest pages (RESOURCE_IMPORT [id, size, 1]) */
};
#if PS5WL_GPUD_RES_CENSUS
static void guest_res_account(const struct gpud_virgl_resource *r, bool add);
#endif

/* A connection's reference to a resource; doubly linked and found by id through the connection's hash (virgl_owned), so UNREF and
 * teardown cost the same with one resource or thirty thousand. */
struct virgl_ref {
    struct virgl_ref *next, *prev;
    struct virgl_ref *shared_next, **shared_link;
    bool may_have_bindings;
    struct gpud_virgl_resource *resource;
    struct client *binding_owner; /* non-NULL: prev/next are in resource->binding_refs */
};
#endif
#ifdef PS5WL_PS5
struct gpud_worker_watch {
    atomic_bool active;
    atomic_int fd;
    atomic_uint phase, cmd, ctx;
    atomic_uint_fast64_t phase_ms, reported_ms;
    struct gpud_pending_watch pending;           /* watchdog thread only */
#if PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_GPUD)
    pthread_t thread;                            /* the worker, valid while thread_set */
    atomic_bool thread_set;
    long tid;                                    /* its kernel thread id (the fatal report signals by id), valid while thread_set */
    uint64_t sampled_ms;                         /* watchdog thread only: last stall sample of this worker */
#endif
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && defined(PS5WL_GPUD)
    struct gpud_submit_pc_slot submit_pc;
#endif
};
#endif
#define VIRGL_RETIRE_LIST_MAX 64u    /* entries of a RETIRE_LIST */
#define VIRGL_RLIST_SEQS 64u
struct client {
    struct client *next;
    int fd;
    uint32_t ctx, resources, sync_count;       /* resources: live resources of this connection (own blobs + imports), bounded by LIMIT */
    uint64_t fence;
    /* GL (virgl) connections: the highest fence id whose vrend fence (and the glFlush it implies) has not been issued yet because the next request is
     * already queued and is another SUBMIT_CMD2: that submit's fence retires this one too (retire completes every pending fence <= its id).
     * defer_next: set by the dispatcher for the request being executed. See virgl_fence_flush_deferred. */
    _Atomic uint64_t deferred_fence;      /* atomic: another context's creation flushes it (virgl_flush_all_deferred_locked) */
    bool defer_next;
    uint64_t capture_id;
    uint64_t next_wait_slot;
    char name[256];
    const char *fail_why;                     /* why the last command handler returned false (a string literal): the closing line names it, the core sees only EOF */
    bool created, version;
    struct gpud_guest_runs runs_rx;           /* the run chunks of the guest-page command in progress */
    uint32_t runs_cmd, runs_args[11];         /* that command and its leading words */
    uint32_t tickets[BLOB_TICKETS], ntickets; /* BLOB_TICKETS: resource ids promised to blobs to come */
    uint64_t ticket_bytes;                    /* what those blobs may take in all (gpud_guest_promise) */
    pthread_mutex_t mutex;
    struct sync syncs[LIMIT];
    struct pending *pending;
    struct pending *venus_oldest;             /* guarded by c->mutex */
    uint64_t idle_oldest, idle_newest;         /* guarded by idle_lock */
    struct idle_dep *idle_watches;            /* only watchers of this producer */
    bool idle_lost;                         /* reject new watches on unresolved loss */
    struct waiting *waiting;
    struct owned *owned[OWNED_BUCKETS];                       /* guarded by c->mutex */
#ifdef PS5WL_GPUD
    _Atomic uint32_t virgl_ctx;
    void *virgl_gl;               /* vrend's handle of this connection's GL context (virgl_renderer_context_gl_handle); set at CONTEXT_INIT under virgl_lock, bound by the owner thread off the lock (virgl_owner_enter) */
    /* Connection dispatch and its asynchronous retirement worker are
     * alternate owners of this connection's resource table. */
    pthread_mutex_t virgl_owner_lock;
    atomic_bool virgl_trim_wanted;     /* its contexts were busy when they were to let go of deleted textures: its owner does it (virgl_owner_leave) */
    int virgl_query_wake[2];
    uint32_t virgl_capset, last_submit_status;
    bool transfer_status_enabled; /* opt-in: a status word before each GET/PUT result */
    uint32_t last_submit_words, last_submit_command, submit_status_errors;
    int last_submit_renderer_rc;
    struct gpud_submit_hist submit_hist;   /* the last SUBMIT_CMD2 batches of this connection: the pieces the core's split sent (gpud_submit_diag.h) */
#if PS5WL_GPUD_RES_TRACE
    struct gpud_res_trace res_trace[GPUD_RES_KINDS]; /* the token buckets of this connection's `gpud res` lines, one per kind (gpud_res_trace.h) */
    struct gpud_watch res_watch;                     /* the views, framebuffer and token bucket of this connection's `gpud res watch` lines (gpud_res_watch.h) */
#endif
    uint64_t submits_ok, prior_vrend_at;   /* accepted batches; the submits_ok at which prior_vrend was written */
    unsigned reject_diag;                  /* rejected batches whose stream was dumped (the first eight and then powers of two) */
    char prior_vrend[3 * GPUD_DIAG_MSG + 16]; /* vrend's words of the newest ACCEPTED batch that logged any: a latched context error shows up one batch late */
    struct util_hash_table *virgl_owned;
    struct virgl_ref *virgl_refs;
    bool virgl_submitting, virgl_native_dirty;
    struct virgl_ref *virgl_shared_refs;
    /* Detached resources of this connection that may still be referenced by renderer state (virgl_drop_ref could not model them): the connection's streams stay under the lock until
     * every one of them has resolved (virgl_retained_prune).  A full table keeps the connection under the lock for good. */
    struct virgl_retained_node *virgl_retained;
    unsigned virgl_retained_n, virgl_retained_tick;
    bool virgl_retained_overflow;
    struct virgl_resource_waiter *virgl_submit_waiters;
    uint64_t virgl_proof_fence;        /* protected by virgl_lock; distinct from guest sync points */
    atomic_uint_fast64_t virgl_proof_signaled;
    /* Snapshot proofs (virgl_native_ready_snap): virgl_work_seq counts the native work this stream has started (a submit, a transfer: each sets
     * virgl_native_dirty); virgl_proof_fence_seq is the count the outstanding proof marker covers (every earlier span ran before it was created);
     * virgl_covered_seq is the count a retired marker covered.  All three change under virgl_lock. */
    uint64_t virgl_work_seq, virgl_proof_fence_seq, virgl_covered_seq;
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
    uint64_t virgl_test_hold_until;    /* native host test: the proof marker of the "slow-fence" client reads as unretired for 2 s (the GPU is still busy with the span it follows) */
#endif
    bool virgl_retire_enabled;
    struct {
        uint64_t nonce, serial, snap;      /* snap: virgl_work_seq when the request arrived (stream order: every earlier span has run) */
        uint32_t kind, id, status;
    } virgl_retire;                    /* one active proof per ordered client stream */
    /* RETIRE_LIST: the REF or OWNER proofs the core asks for together, each with its own snapshot and answer.  Under virgl_proof_lock, like virgl_retire. */
    struct virgl_rlist_entry {
        uint32_t kind, id, number, status;
        uint64_t snap;                 /* virgl_work_seq when the entry first arrived */
    } virgl_rlist[VIRGL_RETIRE_LIST_MAX];
    unsigned virgl_rlist_n;
    /* virgl_work_seq when a RETIRE_LIST frame arrived, one entry per change of it: entry i % VIRGL_RLIST_SEQS, the newest virgl_rlist_seqs - 1 */
    struct { uint32_t frame; uint64_t seq; } virgl_rlist_seq[VIRGL_RLIST_SEQS];
    unsigned virgl_rlist_seqs;
    struct client *virgl_proof_next;
    bool virgl_proof_queued, virgl_proof_running;
#endif
    unsigned pending_count, waiting_count;
    /* the read end of a pipe nobody ever writes and whose write end stays open: the answer to a zero-timeout SYNC_WAIT that is not
     * ready (a guest's vkGetFenceStatus/vkWaitSemaphores poll), so polls cost no pipe and no waiting entry */
    int never_fds[2];
    bool never_open;
#ifdef PS5WL_PS5
    struct gpud_worker_watch *watch;
#endif
};
#if PS5WL_PF
static uint64_t gpud_pf_vctx(const struct client *c)
{
#ifdef PS5WL_GPUD
    return gpud_pf_pair(c->virgl_ctx, c->ctx);
#else
    return c->ctx;
#endif
}

static void gpud_pf_submit_batch(struct client *c, const uint32_t *b, const uint32_t *p,
                                 uint32_t ring, uint64_t fence)
{
    GPUD_PF_START(at);
    if (!at) return;
    GPUD_PF_MARK(GPUD_SUBMIT_BATCH, at, gpud_pf_request(), gpud_pf_pair(ring, b[2] * 4), fence);
    if (fence)
        for (uint32_t i = 0; i < b[4]; i++) {
            const uint32_t *s = p + b[3] + i * 3;
            GPUD_PF_MARK(GPUD_SUBMIT_POINT, at, gpud_pf_pair((uint32_t)c->capture_id, s[0]),
                         fence, s[1] | ((uint64_t)s[2] << 32));
        }
}
#endif
#define CLIENT_LOCK(c) GPUD_PF_LOCK(&(c)->mutex, GPUD_LOCK_CLIENT, (uint32_t)(c)->capture_id)
#define CLIENT_UNLOCK(c) GPUD_PF_UNLOCK(&(c)->mutex, GPUD_LOCK_CLIENT)
#define OWNER_LOCK(c) GPUD_PF_LOCK(&(c)->virgl_owner_lock, GPUD_LOCK_OWNER, (uint32_t)(c)->capture_id)
#define OWNER_UNLOCK(c) GPUD_PF_UNLOCK(&(c)->virgl_owner_lock, GPUD_LOCK_OWNER)
static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;
/* Backing identity, producer watermarks and only the actively armed waits.
 * Called below a client mutex, never takes one, and covers no rendering or I/O. */
static pthread_mutex_t idle_lock = PTHREAD_MUTEX_INITIALIZER;
static struct owned *idle_index[256];
struct idle_dep {
    struct idle_dep *next, **link;
    struct client *client;
    struct ps5wl_gpud_idle_watch *watch;
    uint64_t through;
};
struct ps5wl_gpud_idle_watch {
    int tx;
    unsigned slots, remaining;
    struct idle_dep deps[MAX_CLIENTS];
};
struct idle_notice { int fd; bool ready; };
static unsigned idle_watch_count;

static unsigned backing_bucket(dev_t dev, ino_t ino)
{
    uint64_t key = (uint64_t)dev ^ (uint64_t)ino;
    key = (key ^ (key >> 32)) * UINT64_C(0x9e3779b97f4a7c15);
    return key >> 56;
}

static struct owned **idle_bucket(dev_t dev, ino_t ino)
{
    return &idle_index[backing_bucket(dev, ino)];
}

/* Called with idle_lock; the watch's owner may cancel as soon as we unlock. */
static void idle_unlink(struct idle_dep *dep)
{
    if (!dep->link) return;
    *dep->link = dep->next;
    if (dep->next) dep->next->link = dep->link;
    dep->link = NULL;
    dep->watch->remaining--;
}

static void idle_unlink_all(struct ps5wl_gpud_idle_watch *w)
{
    for (unsigned i = 0; w->remaining && i < w->slots; i++)
        idle_unlink(&w->deps[i]);
}

/* A detached watch transfers its socket to the notifier. The compositor can
 * cancel and free the watch immediately without racing the notification. */
static unsigned idle_update(struct client *c, bool closing, struct idle_notice *notify)
{
    unsigned n = 0;
    GPUD_PF_LOCK(&idle_lock, GPUD_LOCK_IDLE, (uint32_t)c->capture_id);
    c->idle_oldest = c->venus_oldest ? c->venus_oldest->fence : 0;
    c->idle_newest = c->pending ? c->pending->fence : 0;
    if (closing) c->idle_lost = true;
    for (struct idle_dep *dep = c->idle_watches, *next; dep; dep = next) {
        next = dep->next;
        bool ready = !c->idle_oldest || c->idle_oldest > dep->through;
        if (!ready && !closing) continue;
        struct ps5wl_gpud_idle_watch *w = dep->watch;
        if (ready) idle_unlink(dep);
        else idle_unlink_all(w);
        if (!w->remaining) {
            notify[n++] = (struct idle_notice){w->tx, ready};
            w->tx = -1;
        }
    }
    GPUD_PF_UNLOCK(&idle_lock, GPUD_LOCK_IDLE);
    return n;
}

static void idle_notify(const struct idle_notice *notices, unsigned n,
                        const struct client *c, uint64_t fence)
{
    (void)c; (void)fence;
    for (unsigned i = 0; i < n; i++) {
        int fd = notices[i].fd;
        if (notices[i].ready) {
            const char ready = 1;
            ssize_t written;
            GPUD_PF_START(at);
            do { written = send(fd, &ready, 1, MSG_DONTWAIT | MSG_NOSIGNAL); }
            while (written < 0 && errno == EINTR);
            GPUD_PF_END(GPUD_IDLE_SIGNAL, at, gpud_pf_vctx(c), fence, written == 1);
        }
        close(fd); /* EOF without the ready byte means failure. */
    }
}
static pthread_cond_t clients_cond = PTHREAD_COND_INITIALIZER;
static struct client *clients;
static int listener = -1;
static int listener_wake[2] = {-1, -1};
static pthread_t accept_thread;
static bool accepting;
static bool accept_done; /* protected by clients_lock; shutdown waits, never spins */
#ifdef PS5WL_GPUD
static pthread_t fence_thread;
static bool fence_started, fence_done = true; /* fence_done: protected by clients_lock */
#endif
static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
#if defined(PS5WL_PS5) || PS5WL_PF || (defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING)
static uint64_t next_capture_id;
#endif
#if defined(PS5WL_PS5) || (defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING)
static uint64_t capture_ns(clockid_t clock)
{
    struct timespec ts;
    return clock_gettime(clock, &ts) ? 0 :
        (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#endif
#if defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING
static ps5wl_gpu_replay_timing_cb replay_timing_callback;
static void *replay_timing_opaque;
/* Register before gpud_vtest_start and unregister only after drain. */
void gpud_vtest_set_replay_timing_callback(ps5wl_gpu_replay_timing_cb callback,
                                           void *opaque)
{
    replay_timing_opaque = opaque;
    replay_timing_callback = callback;
}
#endif
#ifdef PS5WL_PS5
static struct ps5wl_gpu_trace_writer *capture;
/* The replay-only callback and capture both use IDs assigned at accept. */
static void capture_notice(void *opaque, const char *message)
{
    (void)opaque;
    ps5log("%s", message);
}
/* Explicit native launcher variables, never inherited guest configuration.
 * No implicit size/hash defaults: an empty or incomplete receipt is refused. */
static int capture_initialize(void)
{
    const char *path = getenv("PS5WL_GPUD_TRACE_PATH");
#if PS5WL_GPUD_CAPTURE_DEFAULT
    /* Diagnostic build (make GPU_CAPTURE=1): keep the capture name only
     * as metadata; PS5 capture data goes to TCP, never the filesystem. */
    static char default_path[sizeof(PS5WL_DATA_ROOT "/captures/gpud-.p5g") + 20];
    if (!path) {
        snprintf(default_path, sizeof(default_path), PS5WL_DATA_ROOT "/captures/gpud-%lld.p5g", (long long)time(NULL));
        path = default_path;
        setenv("PS5WL_GPUD_TRACE_LIMIT_BYTES", "3221225472", 0);
        setenv("PS5WL_GPUD_TRACE_SOURCE_SHA256", "1111111111111111111111111111111111111111111111111111111111111111", 0);
        setenv("PS5WL_GPUD_TRACE_RADV_SHA256", "1111111111111111111111111111111111111111111111111111111111111111", 0);
    }
#endif
    if (!path) return 0;
    static const char prefix[] = PS5WL_DATA_ROOT "/captures/";
    if (strncmp(path, prefix, sizeof(prefix) - 1)) return -EINVAL;
    const char *name = path + sizeof(prefix) - 1;
    const char *size = getenv("PS5WL_GPUD_TRACE_LIMIT_BYTES");
    const char *source = getenv("PS5WL_GPUD_TRACE_SOURCE_SHA256");
    const char *mesa = getenv("PS5WL_GPUD_TRACE_RADV_SHA256");
    if (!*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..") ||
        !size || !*size || *size == '-' || *size == '+' || !source || !mesa)
        return -EINVAL;
    errno = 0;
    char *end;
    unsigned long long limit = strtoull(size, &end, 10);
    if (errno || !*size || *end) return -EINVAL;
    capture = ps5wl_gpu_trace_start_tcp(7727, (uint64_t)limit, source, mesa,
                                        capture_notice, NULL);
    if (!capture) return -errno;
    ps5log("gpud wire capture TCP port=7727 name=%s limit=%llu", path, limit);
    return 0;
}
/* A GPUD worker never performs file IO; all capture bytes enter the bounded
 * native writer. Only exact, complete replies are eligible for END. */
static void capture_reply(struct client *c, uint32_t cmd, const void *head,
                          size_t head_bytes, const void *body, size_t body_bytes)
{
    if (capture)
        ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_RESPONSE,
                             cmd, PS5WL_GPU_TRACE_TO_CLIENT, 0, 0,
                             head, head_bytes, body, body_bytes);
}
#endif
#ifdef PS5WL_PS5
static struct gpud_worker_watch worker_watch[MAX_CLIENTS];
/* FN1 connection ledger (fe: vtest line): relaxed counters, cumulative since start. */
static atomic_uint_fast64_t fe_accepted, fe_rejected, fe_closed;
static pthread_mutex_t watchdog_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t watchdog_cond = PTHREAD_COND_INITIALIZER;
static pthread_t watchdog_thread;
static bool watchdog_started, watchdog_stop, watchdog_done;
#endif
#ifdef PS5WL_GPUD
/* Owns ctx0, the renderer handle tables, and unconverted decoder/backing
 * operations. A worker's native helper and the sync lane do not need it.
 * Keep the audited native draw/compiler spans and query guard for now. */
static struct gpud_fair_lock virgl_lock = GPUD_FAIR_LOCK_INIT;   /* FIFO: see gpud_fair_lock.h */

#if PS5WL_PF
static inline void virgl_registry_lock(void)
{
    struct gpud_pf_lock_span *span = gpud_pf_lock_prepare(GPUD_LOCK_VIRGL, 0, gpud_pf_begin());
    gpud_fair_lock(&virgl_lock);
    gpud_pf_lock_acquired(span);
}

static inline int virgl_registry_trylock(void)
{
    GPUD_PF_START(at);
    const int rc = gpud_fair_trylock(&virgl_lock);
    if (!rc) gpud_pf_lock_acquired(gpud_pf_lock_prepare(GPUD_LOCK_VIRGL, 0, at));
    return rc;
}

/* ETIMEDOUT when the lock was not ours within `ms` of joining the queue for it. */
static inline int virgl_registry_timedlock(unsigned ms)
{
    GPUD_PF_START(at);
    const int rc = gpud_fair_timedlock(&virgl_lock, ms);
    if (!rc) gpud_pf_lock_acquired(gpud_pf_lock_prepare(GPUD_LOCK_VIRGL, 0, at));
    return rc;
}

static inline void virgl_registry_unlock(void)
{
    struct gpud_pf_lock_span *span = gpud_pf_lock_held(GPUD_LOCK_VIRGL);
    const uint64_t end = span ? ps5pf_now_ns() : 0;
    gpud_fair_unlock(&virgl_lock);
    gpud_pf_lock_record(span, end);
}
#else
#define virgl_registry_lock() gpud_fair_lock(&virgl_lock)
#define virgl_registry_trylock() gpud_fair_trylock(&virgl_lock)
#define virgl_registry_timedlock(ms) gpud_fair_timedlock(&virgl_lock, (ms))
#define virgl_registry_unlock() gpud_fair_unlock(&virgl_lock)
#endif
/* The vrend completion thread can invoke fence callbacks while another
 * vtest client creates/destroys a resource under virgl_lock.  Hold this
 * second lock for list mutation and the blob accounting. */
static pthread_mutex_t virgl_blob_lock = PTHREAD_MUTEX_INITIALIZER;
static struct util_hash_table *virgl_resources;
static uint32_t virgl_next_ctx = 1;
/* Contexts are short-lived for scanout readback. The core's ctx_destroyed
 * counter describes guest contexts, not these vtest/vrend GL contexts. */
static uint64_t virgl_contexts_created, virgl_contexts_destroyed;
/* Init publishes immutable caps and the poll FD as a unit. Bootstrap and
 * cleanup still own ctx0 exclusively; existing requests don't join that lane. */
enum virgl_init_phase { VIRGL_UNINITIALIZED, VIRGL_UNAVAILABLE, VIRGL_AVAILABLE };
static _Atomic enum virgl_init_phase virgl_init_phase;
/* fill_caps mutates the current GL framebuffer binding in vrend 1.2. Build
 * both immutable replies before any guest context exists; never call it from
 * a client's GET_CAPSET (or preflight) while another context is drawing. */
static struct {
    uint32_t *reply;
    uint32_t words;
    uint32_t version;
} virgl_caps[2];
static atomic_int virgl_poll_fd = -1;
static atomic_uint virgl_pending_fences;
/* VRend keeps each iov until DETACH; PS5 iovs borrow donated guest pages,
 * while native VM fixtures still use explicitly allocated staging. */
#define VIRGL_BACKING_RESOURCE_MAX (1ull << 30)
#define VIRGL_BACKING_TOTAL_MAX (4ull << 30)
#define VIRGL_STAGING_MAX (64u * 1024u * 1024u)
#define VIRGL_BLOB_GRANULE 16384u   /* PS5 page size; also a safe multiple of every host pointer import alignment */
#define VIRGL_BLOB_MAX (256u * 1024u * 1024u)
#define VIRGL_BLOB_TOTAL_MAX (1024u * 1024u * 1024u)
static size_t virgl_blob_bytes;
#if PS5WL_GPUD_HOST3D
/* In-progress mappings count toward the existing blob limit. */
static size_t virgl_blob_preparing;
#endif
#ifdef PS5WL_GPUD_INPLACE
/* Installed only after the sealed self-test and QUIESCE_ARM. Run tables and
 * quarantine are serialized by virgl_lock; readiness uses acquire/release. */
static struct ps5wl_gpud_rammap_ops virgl_rammap_ops;
static void *virgl_rammap_opaque;
static uint64_t virgl_rammap_guest_bytes;
static atomic_bool virgl_rammap_ready;
static atomic_bool virgl_rammap_quiescing;
static struct gpud_virgl_resource *virgl_inplace_head;
static size_t virgl_inplace_partial_bytes;
static unsigned virgl_rammap_inflight; /* admitted provider calls; HALT must drain them */
static unsigned virgl_decodes_inflight; /* includes producer fence spans while the registry is lent */
#define VIRGL_INPLACE_MAX_RUNS (VIRGL_BACKING_RESOURCE_MAX / 4096u) /* one descriptor per 4 KiB guest page */
#define VIRGL_INPLACE_PARTIAL_MAX (16u * 1024u * 1024u)
#endif
static size_t virgl_backing_bytes;
static uint64_t virgl_resource_serial;           /* under virgl_lock */
enum { VR_PROOF_REF = 1, VR_PROOF_BACKING, VR_PROOF_OWNER, VR_PROOF_CLOSE, VR_PROOF_DUMB, VR_PROOF_GUEST_BLOB, VR_PROOF_PAGES, VR_PROOF_LOST };
enum { VR_PROOF_DONE = 0, VR_PROOF_PENDING, VR_PROOF_REFUSED };
static pthread_mutex_t virgl_proof_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t virgl_proof_cond = PTHREAD_COND_INITIALIZER;
#define VIRGL_PROOF_WORKERS 2
/* Pages of freed textures (virgl_released): looked at this often while there are any; the contexts are asked to let go of one that is
 * still mapped after the first time (an active context has let go of it by itself long before), then after twice as long, up to the last. */
#define VIRGL_RELEASED_TICK_MS 50u
#define VIRGL_TRIM_FIRST_MS 100u
#define VIRGL_TRIM_MAX_MS 2000u
static bool virgl_released_watch;      /* under virgl_proof_lock: virgl_released may have something to look at */
static pthread_t virgl_proof_workers[VIRGL_PROOF_WORKERS];
static unsigned virgl_proof_started, virgl_proof_done;
static bool virgl_proof_stop;
static struct client *virgl_proof_head, **virgl_proof_tail = &virgl_proof_head;

/* vrend may join its sync worker during cleanup. Run it off the compositor's
 * thread; an expired shutdown retains all GPU state until native app exit. */
static pthread_mutex_t virgl_cleanup_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t virgl_cleanup_cond = PTHREAD_COND_INITIALIZER;
static pthread_t virgl_cleanup_thread;
static bool virgl_cleanup_started, virgl_cleanup_done;
/* Guest storage of resources released without a proof that the GPU finished with them (legacy UNREF, a peer that closed busy): mapped
 * until the renderer is torn down (GUEST_PAGES_RELEASE, gpud stop), so the GPU never reads unmapped pages. */
struct virgl_parked_storage {
    uint32_t id;
    struct gpud_guest_map *map;
    struct virgl_parked_storage *next;
};
static pthread_mutex_t virgl_parked_lock = PTHREAD_MUTEX_INITIALIZER;
static struct virgl_parked_storage *virgl_parked;
static atomic_bool virgl_storage_unlisted;    /* no memory for a record of either list: LOST can prove no id any more */
/* Guest storage of resources whose last reference is gone (OWNER, CLOSE, a connection that closed), by resource id: listed (and observed) until
 * its pages are unmapped, for good when they cannot be.  PAGES and LOST ask for one id, so one that something still uses keeps no other waiting. */
struct virgl_released_pages {
    struct gpud_guest_map *map;
    struct virgl_released_pages *next;
    uint32_t id;
    unsigned trims;                    /* how often the contexts were asked to let go of it (virgl_released_tick) */
    uint64_t trim_at;                  /* now_ms() of the next time */
};
static pthread_mutex_t virgl_released_lock = PTHREAD_MUTEX_INITIALIZER;   /* a leaf for this file: only the driver's reap and gpud_guest.c run under it */
static struct virgl_released_pages *virgl_released;
static atomic_bool virgl_released_held;       /* some of virgl_released was still mapped at the last look (virgl_released_tick) */
static void (*_Atomic virgl_gl_trim)(void);   /* Mesa: the current context lets go of deleted textures and finished batches (ps5wl_gl_trim_register) */
#ifdef PS5WL_GPUD_SCANOUT_REG
#define PS5WL_SCANOUT_DESC_WORDS 23u
#define PS5WL_SCANOUT_MAX 4096u
/* Descriptor word 22 of an image on guest storage that is not one physical extent: words 0..3 are gpud's mapping of it (address, bytes),
 * not a physical range (Mesa patch 0205, compositor zc_desc.h). */
#define PS5WL_SCANOUT_STORAGE_WINDOW 8u
#ifdef PS5WL_PS5
struct ps5wl_mesa_scanout_export {
    uint32_t words[PS5WL_SCANOUT_DESC_WORDS];
    void *ticket;
};
#endif
/* Dumb (2D) scanouts: the guest CPU's pixels in guest RAM, shown without a
 * copy, through the guest-page mapping backend (gpud_guest.h). */
struct scanout_dumb_pending {
    struct scanout_dumb_pending *next;
    struct client *owner;
    uint64_t handle;
    uint32_t resource_id;   /* nonzero on negotiated core connections */
    struct ps5wl_dumb_begin begin;
    uint64_t *offset;
    uint32_t *length;
    uint32_t received;
};
static struct scanout_dumb_pending *scanout_dumb_pending_head;
static unsigned scanout_dumb_pending_count, scanout_dumb_stuck;
struct ps5wl_scanout_export {
    struct ps5wl_scanout_export *next;
    struct ps5wl_scanout_export *reap_next;
    struct client *owner;
    uint64_t handle;
    uint32_t resource_id;
    uint32_t owner_ctx;     /* valid even after the owning socket closes */
    uint64_t resource_serial; /* the exact resource this export was made from */
    uint32_t desc[PS5WL_SCANOUT_DESC_WORDS];
    void *mesa_ticket;
    unsigned compositor_refs;
    bool core_ref;
    bool dumb;
    void *dumb_va;
    struct gpud_guest_map *dumb_map;
    bool blob;
    void *blob_va;
    struct gpud_guest_map *blob_guest; /* a guest-page Venus blob: blob_va is its mapping, held */
    size_t blob_bytes;
    size_t dumb_bytes;
    void *storage_va;       /* the image's guest storage, exported by address: mapped while mesa_ticket is held */
    size_t storage_bytes;
};
struct ps5wl_gpud_scanout_ticket {
    struct ps5wl_scanout_export *image;
};
/* The compositor only takes this short registry mutex, NEVER virgl_lock.
 * The reaper performs Vulkan destruction on its own worker, not Wayland. */
static pthread_mutex_t scanout_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t scanout_cond = PTHREAD_COND_INITIALIZER;
static struct ps5wl_scanout_export *scanout_live, *scanout_reap;
static uint64_t scanout_generation;
static struct ps5wl_scanout_export *scanout_reaping_image, *scanout_quarantine;
static unsigned scanout_count, scanout_reaping;
static bool scanout_worker_started, scanout_worker_stop, scanout_worker_done;
static pthread_t scanout_worker;
#ifdef PS5WL_PS5
static void (*scanout_mesa_release)(void *);
#endif

static void scanout_schedule_locked(struct ps5wl_scanout_export *image)
{
    struct ps5wl_scanout_export **at = &scanout_live;
    while (*at && *at != image) at = &(*at)->next;
    if (!*at) return;
    *at = image->next;
    scanout_count--;
    image->reap_next = scanout_reap;
    scanout_reap = image;
    scanout_reaping++;
    pthread_cond_broadcast(&scanout_cond);
}

static void *scanout_reap_main(void *unused)
{
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    (void)unused;
    pthread_mutex_lock(&scanout_lock);
    for (;;) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("gpud-scanout");
#endif
        while (!scanout_reap && !scanout_worker_stop)
            pthread_cond_wait(&scanout_cond, &scanout_lock);
        if (!scanout_reap && scanout_worker_stop) break;
        struct ps5wl_scanout_export *image = scanout_reap;
        scanout_reap = image->reap_next;
        scanout_reaping_image = image;
        pthread_mutex_unlock(&scanout_lock);
        bool retained = false;
        if (image->blob) {
            if (image->blob_guest) {
                if (gpud_guest_map_drop(image->blob_guest)) {
                    ps5log("gpud blob scanout guest pages unmap failed handle=%llu; pin retained",
                           (unsigned long long)image->handle);
                    retained = true;
                }
            } else if (munmap(image->blob_va, image->blob_bytes)) {
                ps5log("gpud blob scanout unmap failed handle=%llu errno=%d; pin retained",
                       (unsigned long long)image->handle, errno);
                retained = true;
            }
        } else if (image->dumb) {
            /* The compositor freed its VkImage/VkMemory import of the window
             * (its ticket was the last reference); the driver keeps it until
             * the GPU passed the frames that read it. A window that stays
             * mapped keeps its guest-page view pinned: never free/return RAM. */
            int rc = gpud_core_release_pages(image->dumb_map);
            if (rc) {
                ps5log("gpud dumb scanout unmap failed handle=%llu rc=%d; window retained",
                       (unsigned long long)image->handle, rc);
                retained = true;
            }
        } else if (image->mesa_ticket) {
#ifdef PS5WL_PS5
            scanout_mesa_release(image->mesa_ticket);
#else
            retained = true; /* host cannot release a PS5-only Mesa ticket */
#endif
        }
        pthread_mutex_lock(&scanout_lock);
        scanout_reaping_image = NULL;
        if (retained) {
            image->reap_next = scanout_quarantine;
            scanout_quarantine = image;
            scanout_dumb_stuck++;
        } else {
            free(image);
        }
        scanout_reaping--;
        pthread_cond_broadcast(&scanout_cond);
    }
    scanout_worker_done = true;
    pthread_cond_broadcast(&scanout_cond);
    pthread_mutex_unlock(&scanout_lock);
    return NULL;
}

int ps5wl_gpud_scanout_acquire(uint64_t handle, const uint32_t *desc,
                              size_t words, struct ps5wl_gpud_scanout_ticket **out)
{
    if (!out || !desc || words != PS5WL_SCANOUT_DESC_WORDS || !handle)
        return EINVAL;
    *out = NULL;
    /* A blocking lock, not a trylock: every holder of scanout_lock keeps it for
     * a few instructions and none takes another lock or waits for the
     * compositor while holding it, so this cannot stall the Wayland thread. A
     * trylock turned any momentary contention (kwin recreates a scanout image
     * ~30 times a second at session start while gpud registers and reaps
     * others) into EAGAIN (35 on FreeBSD), which failed the image for good,
     * answered the guest's flush with ERR_UNSPEC and showed up as
     * `scanout import refused ... (reason 35)`, guest 0x1200 on RESOURCE_FLUSH
     * and io_err (g43, g44). */
    pthread_mutex_lock(&scanout_lock);
    int status = ENOENT;
    for (struct ps5wl_scanout_export *image = scanout_live; image; image = image->next) {
        if (image->handle != handle) continue;
        if (!image->core_ref || memcmp(image->desc, desc, sizeof(image->desc))) {
            status = EACCES;
            break;
        }
        struct ps5wl_gpud_scanout_ticket *ticket = malloc(sizeof(*ticket));
        if (!ticket) {
            status = ENOMEM;
            break;
        }
        ticket->image = image;
        image->compositor_refs++;
        *out = ticket;
        status = 0;
        break;
    }
    pthread_mutex_unlock(&scanout_lock);
    return status;
}

void ps5wl_gpud_scanout_release(struct ps5wl_gpud_scanout_ticket *ticket)
{
    if (!ticket) return;
    pthread_mutex_lock(&scanout_lock);
    struct ps5wl_scanout_export *image = ticket->image;
    if (!--image->compositor_refs && !image->core_ref)
        scanout_schedule_locked(image);
    pthread_mutex_unlock(&scanout_lock);
    free(ticket);
}

/* The peer can drop its socket without SCANOUT_RELEASE. The compositor's
 * independent reference still prevents pool reuse; teardown never calls
 * Vulkan from the client/socket or Wayland thread. */
static void scanout_disown(struct client *owner)
{
    pthread_mutex_lock(&scanout_lock);
    struct ps5wl_scanout_export *image = scanout_live;
    while (image) {
        struct ps5wl_scanout_export *next = image->next;
        if (image->owner == owner) {
            image->owner = NULL;
            image->core_ref = false;
            if (!image->compositor_refs) scanout_schedule_locked(image);
        }
        image = next;
    }
    /* A half-announced dumb scanout of a dropped peer owns nothing yet. */
    struct scanout_dumb_pending **at = &scanout_dumb_pending_head;
    while (*at) {
        struct scanout_dumb_pending *pd = *at;
        if (pd->owner != owner) { at = &pd->next; continue; }
        *at = pd->next;
        scanout_dumb_pending_count--;
        pthread_cond_broadcast(&scanout_cond);
        free(pd->offset); free(pd->length); free(pd);
    }
    pthread_mutex_unlock(&scanout_lock);
}

/* The resource an export was made from is gone (last reference dropped): the export keeps its memory
 * alive for whoever still holds it (core / compositor reference), but it must never again be handed out
 * for a NEW resource that the guest creates under the same recycled id. */
static void scanout_forget_resource(uint64_t serial)
{
    if (!serial) return;
    pthread_mutex_lock(&scanout_lock);
    for (struct ps5wl_scanout_export *image = scanout_live; image; image = image->next)
        if (image->resource_serial == serial) image->resource_serial = 0;
    pthread_mutex_unlock(&scanout_lock);
}

static bool scanout_uses(const struct ps5wl_scanout_export *p, uint32_t ctx, uint32_t id, uint64_t serial)
{
    return serial ? p->resource_serial == serial :
                    p->dumb && p->owner_ctx == ctx && p->resource_id == id;
}

/* Called after the core has removed the presenter's alias. Drop the
 * core's hold here, then independently observe the reaper and UNMAP. */
static uint32_t scanout_retire_aliases(struct client *c, uint32_t id, uint64_t serial)
{
    if (pthread_mutex_trylock(&scanout_lock))
        return VR_PROOF_PENDING;
    uint32_t status = VR_PROOF_DONE;
    struct ps5wl_scanout_export *p = scanout_live;
    while (p) {
        struct ps5wl_scanout_export *next = p->next;
        if (scanout_uses(p, c->virgl_ctx, id, serial)) {
            p->core_ref = false;
            if (!p->compositor_refs) scanout_schedule_locked(p);
            status = VR_PROOF_PENDING;
        }
        p = next;
    }
    p = scanout_reaping_image;
    if (p && scanout_uses(p, c->virgl_ctx, id, serial))
        status = VR_PROOF_PENDING;
    for (p = scanout_reap; p && status == VR_PROOF_DONE; p = p->reap_next)
        if (scanout_uses(p, c->virgl_ctx, id, serial))
            status = VR_PROOF_PENDING;
    for (p = scanout_quarantine; p; p = p->reap_next)
        if (scanout_uses(p, c->virgl_ctx, id, serial))
            status = VR_PROOF_REFUSED; /* the export's window is still mapped */
    pthread_mutex_unlock(&scanout_lock);
    return status;
}

/* The window of a dumb scanout, a blob or a 3D image on scattered guest
 * storage (gpud mapped the guest pages; the compositor shares the process).
 * NULL for a 3D image exported by its physical extent. */
const void *ps5wl_gpud_scanout_window(const struct ps5wl_gpud_scanout_ticket *ticket, size_t *bytes)
{
    if (!ticket) return NULL;
    const struct ps5wl_scanout_export *image = ticket->image;
    if (bytes) *bytes = image->blob ? image->blob_bytes : image->dumb ? image->dumb_bytes : image->storage_bytes;
    return image->blob ? image->blob_va : image->dumb ? image->dumb_va : image->storage_va;
}

#ifdef PS5WL_GPUD_INPLACE_TEST
/* Host test hook: another thread holds the registry lock for `ms`, returning
 * only once it holds it, so a following acquire demonstrably contends. */
struct scanout_hold { unsigned ms; sem_t locked; };
static void *scanout_hold_main(void *opaque)
{
    struct scanout_hold *h = opaque;
    pthread_mutex_lock(&scanout_lock);
    sem_post(&h->locked);
    const struct timespec nap = {h->ms / 1000, (long)(h->ms % 1000) * 1000000L};
    nanosleep(&nap, NULL);
    pthread_mutex_unlock(&scanout_lock);
    return NULL;
}
int ps5wl_gpud_test_hold_scanout_lock(unsigned ms)
{
    static struct scanout_hold hold;
    pthread_t t;
    hold.ms = ms;
    if (sem_init(&hold.locked, 0, 0)) return -errno;
    int rc = pthread_create(&t, NULL, scanout_hold_main, &hold);
    if (rc) return -rc;
    pthread_detach(t);
    while (sem_wait(&hold.locked) && errno == EINTR) {}
    return 0;
}
#endif

/* Caller holds scanout_lock. */
static uint32_t scanout_worker_ensure_locked(void)
{
    if (scanout_worker_stop && scanout_worker_started) return EBUSY;
    if (!scanout_worker_started) {
        int err = pthread_create(&scanout_worker, NULL, scanout_reap_main, NULL);
        if (err) return (uint32_t)err;
        scanout_worker_started = true;
    }
    return 0;
}

/* SCANOUT_DUMB_BEGIN: the BO's shape is fixed here, the runs follow. */
static uint32_t scanout_dumb_begin(struct client *c, const uint32_t *p, unsigned n, uint32_t reply[3])
{
    struct ps5wl_dumb_begin b;
    if (c->virgl_retire_enabled ? n != 6 || !p[5] : n != 5) return EINVAL;
    if (!ps5wl_dumb_begin_decode(p, 5, &b)) return EINVAL;
    if (!gpud_guest_backend_ready() || atomic_load(&virgl_rammap_quiescing)) return ENODEV;
    struct scanout_dumb_pending *pd = calloc(1, sizeof(*pd));
    if (!pd) return ENOMEM;
    pd->offset = calloc(b.total, sizeof(*pd->offset));
    pd->length = calloc(b.total, sizeof(*pd->length));
    if (!pd->offset || !pd->length) {
        free(pd->offset); free(pd->length); free(pd);
        return ENOMEM;
    }
    pd->owner = c;
    pd->begin = b;
    pd->resource_id = n == 6 ? p[5] : 0;
    uint32_t status = 0;
    pthread_mutex_lock(&scanout_lock);
    if (scanout_dumb_pending_count >= 8 ||
        scanout_count + scanout_reaping + scanout_dumb_stuck + scanout_dumb_pending_count >= PS5WL_SCANOUT_MAX ||
        scanout_generation == UINT64_MAX >> 16 || (scanout_worker_stop && scanout_worker_started)) {
        status = EBUSY;
    } else {
        pd->handle = (++scanout_generation << 16) | 2u;
        pd->next = scanout_dumb_pending_head;
        scanout_dumb_pending_head = pd;
        scanout_dumb_pending_count++;
        reply[0] = 0;
        reply[1] = (uint32_t)pd->handle;
        reply[2] = (uint32_t)(pd->handle >> 32);
    }
    pthread_mutex_unlock(&scanout_lock);
    if (status) { free(pd->offset); free(pd->length); free(pd); }
    return status;
}

/* SCANOUT_DUMB_RUNS: out[] is the final chunk's [errno, N, handle lo, hi, desc...].
 * Any failure drops the half-built scanout (the core then fails the bind). */
static uint32_t scanout_dumb_runs(struct client *c, const uint32_t *p, unsigned n,
                                  uint32_t out[4 + PS5WL_SCANOUT_DESC_WORDS], bool *last)
{
    struct ps5wl_dumb_runs_req rq;
    *last = false;
    if (!ps5wl_dumb_runs_decode(p, n, &rq)) return EINVAL;
    pthread_mutex_lock(&scanout_lock);
    struct scanout_dumb_pending **at = &scanout_dumb_pending_head, *pd;
    while (*at && ((*at)->handle != rq.handle || (*at)->owner != c)) at = &(*at)->next;
    pd = *at;
    if (!pd) { pthread_mutex_unlock(&scanout_lock); return ENOENT; }
    uint32_t status = 0;
    if (rq.start != pd->received || rq.count > pd->begin.total - pd->received) status = EINVAL;
    else {
        for (unsigned i = 0; i < rq.count; i++) {
            pd->offset[rq.start + i] = rq.runs[i * 3u] | ((uint64_t)rq.runs[i * 3u + 1] << 32);
            pd->length[rq.start + i] = rq.runs[i * 3u + 2];
        }
        pd->received += rq.count;
        *last = pd->received == pd->begin.total;
    }
    if (status || !*last) {
        if (status) {
            *at = pd->next;
            scanout_dumb_pending_count--;
            pthread_cond_broadcast(&scanout_cond);
            free(pd->offset); free(pd->length); free(pd);
        }
        pthread_mutex_unlock(&scanout_lock);
        return status;
    }
    *at = pd->next; /* complete: leaves the pending list, owned here now */
    scanout_dumb_pending_count--;
    pthread_cond_broadcast(&scanout_cond);
    pthread_mutex_unlock(&scanout_lock);

    uint64_t total_bytes = 0;
    bool opaque;
    unsigned cls = ps5wl_dumb_format_class(pd->begin.format, &opaque);
    status = ps5wl_dumb_runs_check(&pd->begin, pd->offset, pd->length, pd->begin.total,
                                   UINT64_MAX, &total_bytes);   /* the mapping backend checks the runs against guest RAM */
    struct gpud_guest_run *runs = status ? NULL : calloc(pd->begin.total, sizeof(*runs));
    struct ps5wl_scanout_export *image = status ? NULL : calloc(1, sizeof(*image));
    if (!status && (!runs || !image)) status = ENOMEM;
    if (!status) {
        for (unsigned i = 0; i < pd->begin.total; i++)
            runs[i] = (struct gpud_guest_run){.addr = pd->offset[i],
                                              .length = (pd->length[i] + GPUD_GUEST_PAGE - 1) & ~(GPUD_GUEST_PAGE - 1)};
        struct gpud_guest_map *map = NULL;
        image->handle = pd->handle;
        image->dumb = true;
        image->resource_id = pd->resource_id;
        image->owner_ctx = c->virgl_ctx;
        int rc = gpud_guest_map_create(runs, pd->begin.total, false, &map);   /* a window: the guest keeps its dumb pages */
        void *base = map ? gpud_guest_map_va(map) : NULL;
        if (rc) {
            status = (uint32_t)rc;
            ps5log("gpud dumb scanout map refused handle=%llu %ux%u stride=%u runs=%u status=%u (never copied)",
                   (unsigned long long)pd->handle, pd->begin.width, pd->begin.height,
                   pd->begin.stride, pd->begin.total, status);
        } else {
            const uint64_t window = (total_bytes + PS5WL_DUMB_GROUP - 1) & ~(uint64_t)(PS5WL_DUMB_GROUP - 1);
            ps5wl_dumb_desc_fill(image->desc, (uint64_t)(uintptr_t)base, window, pd->begin.width,
                                 pd->begin.height, pd->begin.stride, cls);
            image->owner = c;
            image->core_ref = true;
            image->dumb_va = base;
            image->dumb_map = map;
            image->dumb_bytes = (size_t)window;
            pthread_mutex_lock(&scanout_lock);
            status = scanout_worker_ensure_locked();
            if (!status) {
                image->next = scanout_live;
                scanout_live = image;
                scanout_count++;
                out[0] = 0;
                out[1] = PS5WL_SCANOUT_DESC_WORDS + 2;
                out[2] = (uint32_t)image->handle;
                out[3] = (uint32_t)(image->handle >> 32);
                memcpy(out + 4, image->desc, sizeof(image->desc));
            }
            pthread_mutex_unlock(&scanout_lock);
            if (status) {
                if (gpud_guest_map_drop(map)) {
                    image->owner = NULL;
                    pthread_mutex_lock(&scanout_lock);
                    image->reap_next = scanout_quarantine;
                    scanout_quarantine = image;
                    scanout_dumb_stuck++;
                    pthread_mutex_unlock(&scanout_lock);
                    image = NULL;
                }
            } else {
                image = NULL; /* registered */
                ps5log("gpud dumb scanout exported handle=%llu %ux%u stride=%u virtio_format=%u runs=%u bytes=%llu window=%p (zero copy)",
                       (unsigned long long)pd->handle, pd->begin.width, pd->begin.height, pd->begin.stride,
                       pd->begin.format, pd->begin.total, (unsigned long long)total_bytes, base);
            }
        }
    }
    free(runs);
    free(image);
    free(pd->offset); free(pd->length); free(pd);
    return status;
}

static uint32_t scanout_release_handle(struct client *c, uint64_t handle)
{
    if (!handle) return EINVAL;
    pthread_mutex_lock(&scanout_lock);
    uint32_t status = ENOENT;
    for (struct ps5wl_scanout_export *image = scanout_live; image; image = image->next) {
        if (image->handle != handle || image->owner != c || !image->core_ref) continue;
        image->core_ref = false;
        if (!image->compositor_refs) scanout_schedule_locked(image);
        status = 0;
        break;
    }
    pthread_mutex_unlock(&scanout_lock);
    return status;
}
#ifdef PS5WL_PS5
/* The Venus owner socket, not the independent VirGL anchor, proves the
 * context generation. The duplicated fd is mapped once; the registry ticket
 * keeps the mapping alive through the compositor's render and last release. */
static uint32_t scanout_blob_export(struct client *c, const uint32_t *p,
                                   uint32_t out[4 + PS5WL_SCANOUT_DESC_WORDS])
{
    if (!c->ctx || c->virgl_ctx) return ENODEV;
    const uint32_t id = p[0], width = p[1], height = p[2], stride = p[3];
    const uint32_t offset = p[4], format = p[5], x = p[6], y = p[7];
    const uint32_t view_w = p[8], view_h = p[9];
    if (!id || !width || !height || width > 8192 || height > 8192 ||
        !view_w || !view_h || x >= width || y >= height ||
        view_w > width - x || view_h > height - y ||
        (format != 1 && format != 2) || width > UINT32_MAX / 4 ||
        stride < width * 4 || (stride & 3) || (offset & 3))
        return EINVAL;
    struct gpud_scanout_blob backing;
    int status = gpud_core_scanout_blob(c->ctx, id, &backing);
    if (status) return status;
    const uint64_t first = (uint64_t)offset + (uint64_t)y * stride + (uint64_t)x * 4;
    const uint64_t last = first + (uint64_t)(view_h - 1) * stride + (uint64_t)view_w * 4;
    struct stat st;
    const bool guest = backing.guest != NULL;   /* guest pages: already mapped by gpud, held for us */
    /* The image is in the display's tiled layout and stride and offset are what the guest was told (vkr_linear_tiled): only all of it can
     * be shown. The guest kernel takes no part of a blob on the display (virtio_gpu_plane_atomic_check). */
    struct gpud_guest_image image_note;
    const bool tiled = guest && gpud_guest_map_image(backing.guest, &image_note);
    if (tiled && (image_note.width != width || image_note.height != height || offset || view_w != width || view_h != height)) {
        ps5log("gpud blob scanout id=%u refused: %ux%u+%u+%u of %ux%u asked of a tiled %ux%u image", id, view_w, view_h, x, y, width, height,
               image_note.width, image_note.height);
        gpud_guest_map_drop(backing.guest);
        return EINVAL;
    }
    if (backing.bytes > SIZE_MAX - (GPUD_GUEST_PAGE - 1) ||
        last > backing.bytes || first > UINT32_MAX ||
        (!guest && (fstat(backing.fd, &st) || st.st_size < 0 || (uint64_t)st.st_size < backing.bytes))) {
        if (guest) gpud_guest_map_drop(backing.guest);
        else close(backing.fd);
        return EINVAL;
    }
    pthread_mutex_lock(&scanout_lock);
    for (struct ps5wl_scanout_export *it = scanout_live; it; it = it->next) {
        if (it->owner == c && it->blob && it->resource_id == id &&
            it->resource_serial == backing.serial && it->core_ref &&
            it->desc[5] == view_w && it->desc[6] == view_h &&
            (tiled || (it->desc[18] == stride && it->desc[19] == first)) &&
            it->desc[11] == VK_FORMAT_B8G8R8A8_UNORM) {
            out[0] = 0; out[1] = PS5WL_SCANOUT_DESC_WORDS + 2;
            out[2] = (uint32_t)it->handle; out[3] = (uint32_t)(it->handle >> 32);
            memcpy(out + 4, it->desc, sizeof(it->desc));
            pthread_mutex_unlock(&scanout_lock);
            if (guest) gpud_guest_map_drop(backing.guest);
            else close(backing.fd);
            return 0;
        }
    }
    pthread_mutex_unlock(&scanout_lock);
    struct ps5wl_scanout_export *image = calloc(1, sizeof(*image));
    if (!image) {
        if (guest) gpud_guest_map_drop(backing.guest);
        else close(backing.fd);
        return ENOMEM;
    }
    const size_t bytes = (size_t)backing.bytes;
    void *map = guest ? gpud_guest_map_va(backing.guest) : MAP_FAILED;
    int map_error = 0;
    if (!guest) {
        /* mmap's ordinary page alignment is not necessarily the 16 KiB alignment
         * required for Vulkan host-memory import. Reserve enough VA for a
         * 16 KiB-aligned subrange, then replace only that reservation with the
         * SHM mapping. MAP_FIXED never touches an unreserved address. */
        const size_t reserved_bytes = bytes + GPUD_GUEST_PAGE - 1;
        void *reservation = mmap(NULL, reserved_bytes, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        map_error = errno;
        if (reservation != MAP_FAILED) {
            uintptr_t base = (uintptr_t)reservation;
            uintptr_t aligned = (base + GPUD_GUEST_PAGE - 1) &
                                ~(uintptr_t)(GPUD_GUEST_PAGE - 1);
            size_t prefix = aligned - base;
            map = mmap((void *)aligned, bytes, PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_FIXED, backing.fd, 0);
            map_error = errno;
            if (map == MAP_FAILED) {
                munmap(reservation, reserved_bytes);
            } else {
                if (prefix) munmap(reservation, prefix);
                size_t suffix = reserved_bytes - prefix - bytes;
                if (suffix) munmap((void *)(aligned + bytes), suffix);
            }
        }
    }
    if (!guest) close(backing.fd);
    if (map == MAP_FAILED) {
        free(image);
        return map_error;
    }
    uint32_t *d = image->desc;
    const uint64_t va = (uint64_t)(uintptr_t)map;
    d[0] = (uint32_t)va; d[1] = (uint32_t)(va >> 32);
    d[2] = (uint32_t)bytes; d[3] = (uint32_t)((uint64_t)bytes >> 32);
    d[4] = GPUD_GUEST_PAGE; d[5] = view_w; d[6] = view_h;
    d[7] = d[8] = d[9] = d[10] = 1;
    d[11] = VK_FORMAT_B8G8R8A8_UNORM;
    d[12] = VK_IMAGE_USAGE_SAMPLED_BIT;
    d[14] = VK_IMAGE_TILING_LINEAR;
    d[15] = UINT32_MAX; d[16] = 0x00ffffffu; /* DRM_FORMAT_MOD_INVALID */
    d[17] = 1; d[18] = stride; d[19] = (uint32_t)first;
    d[22] = 4; /* gpud-owned Venus blob host-memory window */
    if (tiled) {   /* as Zink exports a screen buffer (Mesa 0014, 0205): one extent the compositor may give to VideoOut, or the mapping */
        const bool one = image_note.extent != 0;
        if (one) {
            d[0] = (uint32_t)image_note.physical; d[1] = (uint32_t)(image_note.physical >> 32);
            d[2] = (uint32_t)image_note.extent; d[3] = (uint32_t)(image_note.extent >> 32);
        }
        d[4] = 65536;
        d[12] = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        d[13] = VK_IMAGE_CREATE_ALIAS_BIT;
        d[14] = VK_IMAGE_TILING_OPTIMAL;
        d[18] = d[19] = 0;
        d[22] = one ? 1 : PS5WL_SCANOUT_STORAGE_WINDOW;
    }
    image->owner = c; image->owner_ctx = c->ctx;
    image->resource_id = id; image->resource_serial = backing.serial;
    image->blob = true; image->blob_va = map; image->blob_bytes = bytes;
    image->blob_guest = backing.guest;
    image->core_ref = true;
    pthread_mutex_lock(&scanout_lock);
    status = scanout_count == PS5WL_SCANOUT_MAX ||
             scanout_generation == UINT64_MAX >> 16 ? EBUSY :
             scanout_worker_ensure_locked();
    if (!status) {
        image->handle = (++scanout_generation << 16) | 1u;
        image->next = scanout_live; scanout_live = image; scanout_count++;
        out[0] = 0; out[1] = PS5WL_SCANOUT_DESC_WORDS + 2;
        out[2] = (uint32_t)image->handle; out[3] = (uint32_t)(image->handle >> 32);
        memcpy(out + 4, d, sizeof(image->desc));
    }
    pthread_mutex_unlock(&scanout_lock);
    if (status) {
        if (guest) gpud_guest_map_drop(backing.guest);
        else munmap(map, bytes);
        free(image);
    }
    return status;
}
#endif
#endif
#ifdef PS5WL_PS5
static bool virgl_census_enabled;
static uint64_t virgl_census_last_ns; /* protected by virgl_lock */
/* Snapshot only while idle; the vrend fence callback acquires clients_lock
 * under virgl_lock, so keep that same order and never wait on either lock. */
int gpud_vtest_virgl_context_census(char *out, size_t capacity)
{
    if (!out || !capacity) return -EINVAL;
    out[0] = '\0';
    if (!virgl_census_enabled) return -ENODEV;
    if (virgl_registry_trylock()) return -EBUSY;
    uint64_t now = capture_ns(CLOCK_MONOTONIC);
    if (!now || (virgl_census_last_ns && now - virgl_census_last_ns < 15000000000ull)) {
        virgl_registry_unlock();
        return -EAGAIN;
    }
    if (pthread_mutex_trylock(&clients_lock)) {
        virgl_registry_unlock();
        return -EBUSY;
    }
    size_t used = 0;
    unsigned count = 0;
    uint64_t backing_refs = 0;
    int n = snprintf(out, capacity, "zink_per_context_device_bytes=unavailable\n");
    if (n < 0 || (size_t)n >= capacity) goto no_space;
    used = (size_t)n;
    for (struct client *c = clients; c; c = c->next) {
        if (!c->virgl_ctx) continue;
        char name[sizeof(c->name)];
        size_t len = strnlen(c->name, sizeof(c->name) - 1);
        for (size_t i = 0; i < len; i++) {
            unsigned char ch = (unsigned char)c->name[i];
            name[i] = ch >= 32 && ch <= 126 ? (char)ch : '?';
        }
        name[len] = '\0';
        uint64_t bytes = 0;
        for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
            if (ref->resource->backing_attached)
                bytes += ref->resource->inplace_bytes;
        backing_refs += bytes;
        count++;
        n = snprintf(out + used, capacity - used,
                     "ctx=%u name=\"%s\" capset=%u backing_ref_bytes=%llu\n",
                     c->virgl_ctx, name, c->virgl_capset,
                     (unsigned long long)bytes);
        if (n < 0 || (size_t)n >= capacity - used) goto no_space;
        used += (size_t)n;
    }
    n = snprintf(out + used, capacity - used,
                 "live_contexts=%u attached_backing_ref_bytes=%llu\n",
                 count, (unsigned long long)backing_refs);
    if (n < 0 || (size_t)n >= capacity - used) goto no_space;
    virgl_census_last_ns = now;
    pthread_mutex_unlock(&clients_lock);
    virgl_registry_unlock();
    return 0;
no_space:
    out[0] = '\0';
    pthread_mutex_unlock(&clients_lock);
    virgl_registry_unlock();
    return -ENOSPC;
}
#endif
#ifdef PS5WL_GPUD_INPLACE
int ps5wl_gpud_rammap_enable(const struct ps5wl_gpud_rammap_ops *ops,
                             void *opaque, uint64_t guest_ram_bytes)
{
    if (!ops || !ops->attach || !ops->detach || !ops->query ||
        !ops->done || !ops->fail || !ops->live ||
        !guest_ram_bytes || (guest_ram_bytes & 0x3fffu))
        return -EINVAL;
    virgl_registry_lock();
    int rc = atomic_load(&virgl_rammap_ready) ? -EALREADY :
             virgl_contexts_created || virgl_backing_bytes ? -EBUSY : 0;
    if (!rc) {
        virgl_rammap_ops = *ops;
        virgl_rammap_opaque = opaque;
        virgl_rammap_guest_bytes = guest_ram_bytes;
        atomic_store(&virgl_rammap_quiescing, false);
        atomic_store_explicit(&virgl_rammap_ready, true, memory_order_release);
    }
    virgl_registry_unlock();
    return rc;
}
#endif
/* PS5 hardware GL is a real Zink-over-RADV renderer. A capset is published
 * only after virgl_initialize verifies vrend and its completion poll fd.
 * Native host builds retain an opt-in for isolated test environments. */
static bool virgl_exposed(void)
{
#ifdef PS5WL_PS5
    return true;
#else
    return getenv("PS5WL_GPUD_TEST_VIRGL") != NULL;
#endif
}
#endif
void ps5wl_gpud_set_guest_clock(uint64_t (*now_ns)(void))
{
#ifdef PS5WL_GPUD
    virgl_renderer_set_guest_clock(now_ns);
#else
    (void)now_ns;
#endif
}

int ps5wl_gpud_memory_try_snapshot(struct ps5wl_gpud_memory_usage *out)
{
    if (!out) return -EINVAL;
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    int rc = virgl_registry_trylock();
    if (rc) return -rc;
    rc = pthread_mutex_trylock(&virgl_blob_lock);
    if (rc) {
        virgl_registry_unlock();
        return -rc;
    }
    struct ps5wl_gpud_memory_usage usage = {
        .backing_live = virgl_backing_bytes,
        .blob_shm_live = virgl_blob_bytes,
        .virgl_contexts_created = virgl_contexts_created,
        .virgl_contexts_destroyed = virgl_contexts_destroyed,
        .virgl_contexts_live = virgl_contexts_created - virgl_contexts_destroyed,
    };
    pthread_mutex_unlock(&virgl_blob_lock);
    virgl_registry_unlock();
    *out = usage;
    return 0;
#else
    return -ENODEV;
#endif
}
static void sync_trace(const char *format, ...)
{
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
#ifdef PS5WL_PS5
    ps5log("vtest sync-trace %s", message);
#else
    fprintf(stderr, "vtest sync-trace %s\n", message);
#endif
}
/* Frame-by-frame wire traces are useful in a deliberately verbose diagnostic
 * build, but not in a production PS5 session: they can outrun ps5log and
 * delay the GPU worker.  Keep rejection/error and periodic summary lines. */
#if defined(PS5WL_PS5) && !PS5WL_GPUD_VTEST_TRACE
#define sync_trace_verbose(...) ((void)0)
#else
#define sync_trace_verbose sync_trace
#endif
#ifdef PS5WL_GPUD
/* vrend's words on the submitting thread (virgl_renderer_submit_cmd decodes on its caller's thread): the reason a SUBMIT_CMD2 comes back EINVAL is in the lines it logged during that call.  This
 * replaces virgl_default_logger (stderr, ERROR and above) and keeps that behaviour. */
static _Thread_local struct gpud_msgs gpud_vrend_msgs;
static void gpud_virgl_log(enum virgl_log_level_flags level, const char *message, void *user)
{
    (void)user;
    /* The Venus renderer's own periodic counters and device lines ("vkr: venus pipelines ...", "vkr: venus pipeline-caches ...", the guest's device extensions: gpu-server patch 0169)
     * are INFO: they were dropped here, so the log never carried them.  Only that prefix is forwarded; the rest of INFO stays quiet. */
    if (level == VIRGL_LOG_LEVEL_INFO && (!strncmp(message, "vkr: venus ", 11) || !strncmp(message, "vrend: guest timestamp", 22)))
        ps5log("gpud %s", message);
    /* The collector gets ps5log, not the process's stderr (that is forwarded only by --log-fwd builds): the Venus linear alias's refusals (patch 0175/0176, already rate limited) say why a guest window was skipped. */
    if (level == VIRGL_LOG_LEVEL_ERROR && !strncmp(message, "venus linear alias refused", 26))
        ps5log("gpud %s", message);
    if (level >= VIRGL_LOG_LEVEL_WARNING)
        gpud_msgs_add(&gpud_vrend_msgs, message);
    if (level >= VIRGL_LOG_LEVEL_ERROR) {
        fputs(message, stderr);
        fflush(stderr);
    }
}
#endif

static uint64_t now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
#if PS5WL_GPUD_RES_TRACE
/* One `gpud res <event>` line, printed only while the connection's bucket of that kind has a token; the arguments are not evaluated otherwise (gpud_res_trace.h). */
#define RES_TRACE(c, kind, fmt, ...)                                                                                                                     \
    do {                                                                                                                                             \
        const uint32_t skipped_ = gpud_res_trace_take(&(c)->res_trace[kind], now_ms());                                                                    \
        if (skipped_ != UINT32_MAX)                                                                                                                  \
            ps5log("gpud res " fmt " ctx=%u name=%.24s skipped=%u", __VA_ARGS__, (c)->virgl_ctx, (c)->name, skipped_);                              \
    } while (0)
/* The bytes of in-place guest backing a resource holds: only the console build (and the in-place host test) has any. */
#ifdef PS5WL_GPUD_INPLACE
#define RES_INPLACE_BYTES(r) ((unsigned long long)(r)->inplace_bytes)
#else
#define RES_INPLACE_BYTES(r) 0ull
#endif
/* As RES_TRACE; the lines of a watched texture (res_watch_shape) are charged to the connection's watch bucket instead, which is large enough for the first seconds of a video. */
#define RES_TRACE_W(c, watched, kind, fmt, ...)                                                                                                          \
    do {                                                                                                                                             \
        const uint32_t skipped_ = (watched) ? gpud_watch_take(&(c)->res_watch, now_ms()) : gpud_res_trace_take(&(c)->res_trace[kind], now_ms());         \
        if (skipped_ != UINT32_MAX)                                                                                                                  \
            ps5log("gpud res " fmt " ctx=%u name=%.24s skipped=%u%s", __VA_ARGS__, (c)->virgl_ctx, (c)->name, skipped_, (watched) ? " watch=1" : "");    \
    } while (0)
/* The textures whose command sequence is followed (gpud_res_watch.h): the R10G10B10A2 2-D textures created with the SCANOUT bind, Spotify's video frames and their 1x1 probes.  Their ids live in a
 * small table indexed by id, so that the lookup per command of a submit stream takes no lock; a collision only costs the older watched texture its lines. */
#define RES_WATCH_SLOTS 4096u
static atomic_uint res_watch_ids[RES_WATCH_SLOTS];
static atomic_uint res_watch_live;
static bool res_watch_shape(const struct virgl_renderer_resource_create_args *a)
{
    return a->target == PIPE_TEXTURE_2D && a->format == VIRGL_FORMAT_R10G10B10A2_UNORM && (a->bind & VIRGL_BIND_SCANOUT);
}
static void res_watch_add(uint32_t id)
{
    atomic_store(&res_watch_ids[id % RES_WATCH_SLOTS], id);
    atomic_fetch_add(&res_watch_live, 1u);
}
static void res_watch_remove(uint32_t id)
{
    unsigned expected = id;

    atomic_compare_exchange_strong(&res_watch_ids[id % RES_WATCH_SLOTS], &expected, 0u);
    atomic_fetch_sub(&res_watch_live, 1u);
}
static bool res_watch_is(void *ctx, uint32_t id)
{
    (void)ctx;
    return id != 0 && atomic_load(&res_watch_ids[id % RES_WATCH_SLOTS]) == id;
}
#endif
#if PS5WL_GPUD_SLOW_REQUEST
enum slow_stage {
    SLOW_RECV, SLOW_SOCKET_WAIT, SLOW_DISPATCH, SLOW_VIRGL_LOCK,
    SLOW_VREND_BIND, SLOW_VREND, SLOW_VREND_SUBMIT, SLOW_VREND_FENCE,
    SLOW_VREND_UNBIND, SLOW_CORE_SUBMIT, SLOW_CORE_FENCE, SLOW_STAGE_COUNT
};
static const char *const slow_stage_name[] = {
    "recv", "partial-request-socket-wait", "dispatch/unknown",
    "virgl-lock-queue-wait", "vrend-context-bind",
    "vrend/Zink-or-RADV-unknown", "vrend-submit/Zink-or-RADV-unknown",
    "vrend-fence/Zink-or-RADV-unknown", "vrend-context-unbind",
    "venus-core-submit/unknown", "venus-core-fence/unknown"
};
struct slow_request {
    uint64_t start_ns, stage_ns, cpu_ns;
    uint64_t spent[SLOW_STAGE_COUNT];
    long nvcsw, nivcsw;
    enum slow_stage stage, deepest;
    bool active, rusage_valid;
};
/* Worker-local, not a global counter: no additional lock or allocation. */
static _Thread_local struct slow_request *slow_current;
static uint64_t slow_clock(clockid_t clock)
{
    struct timespec ts;
    if (clock_gettime(clock, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
static void slow_stage_set(enum slow_stage stage)
{
    struct slow_request *s = slow_current;
    if (!s || !s->active) return;
    uint64_t now = slow_clock(CLOCK_MONOTONIC);
    s->spent[s->stage] += now - s->stage_ns;
    s->stage = stage;
    s->stage_ns = now;
    if (stage > s->deepest) s->deepest = stage;
}
static bool slow_thread_switches(long *voluntary, long *involuntary)
{
#ifdef RUSAGE_THREAD
    struct rusage usage;
    if (getrusage(RUSAGE_THREAD, &usage)) return false;
    *voluntary = usage.ru_nvcsw;
    *involuntary = usage.ru_nivcsw;
    return true;
#else
    (void)voluntary;
    (void)involuntary;
    return false;
#endif
}
static void slow_start(struct slow_request *s)
{
    memset(s, 0, sizeof(*s));
    s->start_ns = s->stage_ns = slow_clock(CLOCK_MONOTONIC);
    s->cpu_ns = slow_clock(CLOCK_THREAD_CPUTIME_ID);
    s->rusage_valid = slow_thread_switches(&s->nvcsw, &s->nivcsw);
    s->active = true;
}
static const char *slow_command_name(uint32_t cmd);
static bool request_resource_id(uint32_t cmd, const uint32_t *p, uint32_t n,
                                uint32_t *resource);
#if PS5WL_GPUD_PHASE_HIST
/* One row per command class; unknown commands share the last row. */
enum ph_cmd {
    PH_SUBMIT_CMD2, PH_SUBMIT_CMD, PH_TRANSFER_GET, PH_TRANSFER_PUT, PH_BUSY_WAIT,
    PH_RESOURCE_UNREF, PH_CREATE_GLOBAL, PH_ATTACH_GLOBAL, PH_ATTACH_RUNS,
    PH_TRANSFER_LAYOUT, PH_SUBMIT_STATUS, PH_SYNC_WAIT, PH_SYNC_OTHER, PH_CONTEXT_INIT,
    PH_BLOB, PH_SCANOUT, PH_OTHER, PH_CMD_COUNT
};
static const char *const ph_cmd_name[PH_CMD_COUNT] = {
    "SUBMIT_CMD2", "SUBMIT_CMD", "TRANSFER_GET", "TRANSFER_PUT", "RESOURCE_BUSY_WAIT",
    "RESOURCE_UNREF", "RESOURCE_CREATE_GLOBAL", "RESOURCE_ATTACH_GLOBAL", "RESOURCE_ATTACH_RUNS",
    "RESOURCE_TRANSFER_LAYOUT", "GET_LAST_SUBMIT_STATUS", "SYNC_WAIT", "SYNC_OTHER", "CONTEXT_INIT",
    "RESOURCE_CREATE_BLOB", "SCANOUT", "other"
};
static const char *const ph_stage_short[SLOW_STAGE_COUNT] = {
    "recv", "sockwait", "dispatch", "lockq", "bind", "vrend", "submit", "fence",
    "unbind", "coresubmit", "corefence"
};
static struct ph_hist ph_wall[PH_CMD_COUNT];
static struct ph_hist ph_stage[PH_CMD_COUNT][SLOW_STAGE_COUNT];
static struct ph_hist ph_fence_latency;                 /* vrend fence: submitted -> retired callback */
static struct ph_hist ph_lock_wait;                     /* virgl_lock: every acquisition's wait (the lock queue), incl. the retire poll and the reacquire after a GLSL compile */
static struct ph_hist ph_lock_hold;                     /* virgl_lock: every hold segment (acquire -> release; a compile release ends a segment) */
static struct ph_hist ph_poll_rt;                       /* accept thread: fence queue dispatch and any ctx0 query work */
static atomic_uint_fast64_t ph_poll_pipe, ph_poll_timeout_pending, ph_poll_timeout_idle, ph_poll_other;
static atomic_uint_fast64_t ph_qpoll_ok, ph_qpoll_busy, ph_qpoll_peer, ph_qpoll_blocked;   /* an owner's poll of its query-gated fences: retired / the renderer lock was not free / a peer's submit holds a resource the context shares / a query had no result yet */
static struct ph_hist ph_qpoll_wait;                    /* owner: the first poll that retired nothing -> the poll that retired the fences (query-gated fences only) */
static atomic_uint_fast64_t ph_fences_retired, ph_retire_callbacks;
static atomic_uint_fast64_t ph_gl_sec_ns[6];   /* vrend_draw_vbo_impl sections, see patch 0058 */
static atomic_uint_fast64_t ph_gl_submits, ph_gl_submit_ns, ph_gl_draw_n, ph_gl_draw_ns, ph_gl_gldraw_ns, ph_gl_shader_n, ph_gl_shader_ns, ph_gl_link_n, ph_gl_link_ns;
#if defined(PS5WL_PS5)
/* Matches RADV's PS5-only profiling ABI: count and ns per class. */
static void (*radv_profile_submit)(uint64_t *);
static const char *const ph_pipeline_name[] = {"hit", "miss", "bypass"};
static struct ph_hist ph_pipeline_submit[3];
static atomic_uint_fast64_t ph_pipeline_calls[3], ph_pipeline_submits;
static void (*zink_profile_submit)(gst_sink, void *);
static _Thread_local struct gst_local ph_trace_local;
static pthread_mutex_t ph_trace_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gst_window ph_trace_window;

#ifdef PS5WL_GPU_TIMELINE
static void gst_native_timeline(void *opaque, unsigned id, const char *name, unsigned arg, uint64_t start, uint64_t end)
{
    struct gst_local *local = opaque;
    gst_native(opaque, id, name, arg, start, end);
    ps5wl_gpu_timeline_record('V', name, local->batch.ctx, arg, start, end);
}
#endif
static void ph_trace_begin(unsigned ctx, unsigned wire_ctx, unsigned op, unsigned words)
{
    virgl_renderer_submit_trace(gst_ccmd, &ph_trace_local);
    if (zink_profile_submit)
#ifdef PS5WL_GPU_TIMELINE
        zink_profile_submit(gst_native_timeline, &ph_trace_local);
#else
        zink_profile_submit(gst_native, &ph_trace_local);
#endif
    gst_begin(&ph_trace_local, ctx, wire_ctx, op, words, __builtin_ia32_rdtsc());
}

static uint64_t ph_trace_close(void)
{
    uint64_t end = __builtin_ia32_rdtsc();
    if (zink_profile_submit)
        zink_profile_submit(NULL, NULL);
    virgl_renderer_submit_trace(NULL, NULL);
    return end;
}

static void ph_trace_commit(const char *name, uint64_t end)
{
    pthread_mutex_lock(&ph_trace_lock);
    gst_merge(&ph_trace_window, &ph_trace_local, name, end);
    pthread_mutex_unlock(&ph_trace_lock);
}

static void ph_pipeline_record(const uint64_t stats[6])
{
    atomic_fetch_add_explicit(&ph_pipeline_submits, 1, memory_order_relaxed);
    for (unsigned i = 0; i < 3; i++) {
        if (!stats[2 * i])
            continue;
        atomic_fetch_add_explicit(&ph_pipeline_calls[i], stats[2 * i], memory_order_relaxed);
        ph_record(&ph_pipeline_submit[i], stats[2 * i + 1]);
    }
}
#endif
static atomic_uint_fast64_t ph_fence_deferred, ph_fence_issued, ph_fence_idle_flush;   /* GL fence deferral: see virgl_submit */
static unsigned ph_cmd_slot(uint32_t cmd);
/* The finished request's wall time and every stage it actually spent time in. */
static void ph_request(uint32_t cmd, uint64_t wall_ns, const uint64_t *spent)
{
    unsigned slot = ph_cmd_slot(cmd);
    ph_record(&ph_wall[slot], wall_ns);
    for (unsigned i = 0; i < SLOW_STAGE_COUNT; i++)
        if (spent[i]) ph_record(&ph_stage[slot][i], spent[i]);
}
#endif
static void slow_finish(struct slow_request *s, struct client *c, uint32_t cmd,
                        const uint32_t *p, uint32_t n)
{
    if (!s->active) return;
    uint64_t end = slow_clock(CLOCK_MONOTONIC);
    s->spent[s->stage] += end - s->stage_ns;
    s->active = false;
    uint64_t wall = end - s->start_ns;
#if PS5WL_GPUD_PHASE_HIST
    ph_request(cmd, wall, s->spent);
#endif
    if (wall <= 1000000000ull) return;
    uint64_t cpu_end = slow_clock(CLOCK_THREAD_CPUTIME_ID);
    bool cpu_valid = s->cpu_ns && cpu_end >= s->cpu_ns;
    uint64_t cpu = cpu_valid ? cpu_end - s->cpu_ns : 0;
    long nvcsw = 0, nivcsw = 0;
    bool switches_valid = s->rusage_valid &&
                          slow_thread_switches(&nvcsw, &nivcsw) &&
                          nvcsw >= s->nvcsw && nivcsw >= s->nivcsw;
    if (switches_valid) {
        nvcsw -= s->nvcsw;
        nivcsw -= s->nivcsw;
    }
    enum slow_stage longest = SLOW_DISPATCH;
    for (unsigned i = 0; i < SLOW_STAGE_COUNT; i++)
        if (s->spent[i] > s->spent[longest]) longest = i;
    uint32_t resource = 0;
    char resource_name[32];
    if (request_resource_id(cmd, p, n, &resource))
        snprintf(resource_name, sizeof(resource_name), "%u", resource);
    else
        strcpy(resource_name, "unknown");
    uint32_t ctx = c->ctx;
#ifdef PS5WL_GPUD
    if (c->virgl_ctx) ctx = c->virgl_ctx;
#endif
#ifdef PS5WL_PS5
#define SLOW_LOG(...) ps5log(__VA_ARGS__)
#else
#define SLOW_LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif
    SLOW_LOG("gpud vtest slow-request cmd=%u/%s ctx=%u resource=%s wall_ns=%llu cpu_ns=%llu cpu_clock=%s thread_nvcsw=%ld thread_nivcsw=%ld thread_switches=%s phase=%s phase_ns=%llu deepest=%s recv_ns=%llu socket_wait_ns=%llu queue_ns=%llu bind_ns=%llu vrend_ns=%llu submit_ns=%llu fence_ns=%llu unbind_ns=%llu core_submit_ns=%llu core_fence_ns=%llu radv_submit_fence=unknown",
             cmd, slow_command_name(cmd), ctx, resource_name,
             (unsigned long long)wall, (unsigned long long)cpu,
             cpu_valid ? "ok" : "unavailable", nvcsw, nivcsw,
             switches_valid ? "ok" : "unavailable",
             slow_stage_name[longest], (unsigned long long)s->spent[longest],
             slow_stage_name[s->deepest],
             (unsigned long long)s->spent[SLOW_RECV],
             (unsigned long long)s->spent[SLOW_SOCKET_WAIT],
             (unsigned long long)s->spent[SLOW_VIRGL_LOCK],
             (unsigned long long)s->spent[SLOW_VREND_BIND],
             (unsigned long long)s->spent[SLOW_VREND],
             (unsigned long long)s->spent[SLOW_VREND_SUBMIT],
             (unsigned long long)s->spent[SLOW_VREND_FENCE],
             (unsigned long long)s->spent[SLOW_VREND_UNBIND],
             (unsigned long long)s->spent[SLOW_CORE_SUBMIT],
             (unsigned long long)s->spent[SLOW_CORE_FENCE]);
#undef SLOW_LOG
}
#endif
#ifdef PS5WL_GPUD
#define VCMD_RESOURCE_ATTACH_GLOBAL 0x101u
#define VCMD_RESOURCE_CREATE_GLOBAL 0x102u
#define VCMD_RESOURCE_TRANSFER_LAYOUT 0x103u
#define VCMD_RESOURCE_ATTACH_BACKING 0x104u
#define VCMD_RESOURCE_DETACH_BACKING 0x105u
#define VCMD_RESOURCE_STAGING_PUSH 0x106u
#define VCMD_RESOURCE_STAGING_PULL 0x107u
#define VCMD_RESOURCE_STAGING_RELEASE 0x108u
#define VCMD_GET_LAST_SUBMIT_STATUS 0x109u
#define VCMD_RESOURCE_ATTACH_RUNS 0x10au
#define VCMD_PARAM_ATTACH_RUNS 0x10a1u
#define VCMD_PARAM_SUBMIT_STATUS 0x10a2u
#define VCMD_PARAM_SCANOUT_EXPORT 0x10a4u
#define VCMD_SCANOUT_EXPORT 0x10bu
#define VCMD_SCANOUT_RELEASE 0x10cu
#define VCMD_SCANOUT_DUMB_BEGIN 0x10eu
#define VCMD_SCANOUT_DUMB_RUNS 0x10fu
#define VCMD_PARAM_RETIRE_PROOF 0x10a5u
#define VCMD_RETIRE_PROOF_VERSION 3u
#define VCMD_PARAM_TRANSFER_STATUS 0x10a6u
#define VCMD_SCANOUT_BLOB_EXPORT 0x111u
#endif
#define VCMD_RESOURCE_RETIRE 0x110u
/* Up to VIRGL_RETIRE_LIST_MAX proofs of one kind (REF, OWNER, GUEST_BLOB, PAGES) in one exchange, [n, frame, kind, (id, number, after) * n] -> [n, frame, done lo/hi, refused lo/hi]: bit i answers entry i,
 * neither bit = pending.  Offered by GET_PARAM(VCMD_PARAM_RETIRE_LIST) = [1, VIRGL_RETIRE_LIST_MAX]. */
#define VCMD_PARAM_RETIRE_LIST 0x10a8u
#define VCMD_RETIRE_LIST 0x129u
/* [1, 1]: the proof kind LOST (virgl_lost_status), by itself or in a RETIRE_LIST. */
#define VCMD_PARAM_RETIRE_LOST 0x10a9u
/* Guest pages for the GPU (gpud_guest.h). */
#define VCMD_PARAM_GUEST_GPU 0x10a7u
#define VCMD_SET_LIMITS 0x120u
#define VCMD_SIZE_3D 0x121u
#define VCMD_CREATE_GLOBAL_STORAGE 0x122u
#define VCMD_RESOURCE_CREATE_BLOB_PAGES 0x123u
#define VCMD_POOL_GIVE 0x124u
#define VCMD_POOL_TAKE 0x125u
#define VCMD_POOL_SUBSCRIBE 0x126u
#define VCMD_GUEST_PAGES_RELEASE 0x127u
#define VCMD_CONTEXT_CLOSING 0x128u
/* Tickets, offered by [1, BLOB_TICKETS]: RESOURCE_CREATE_BLOB_PAGES with a seventh leading word, a ticket or 0, whose last answer is [errno, resource
 * id, n, first, units]: n new tickets, first .. first + n - 1, and units * 64 KiB more of blobs that tickets may pay for.  A ticket is the resource id
 * of one blob to come on this connection.  Room for it is promised (gpud_guest_promise), so the guest's program goes on without the answer. */
#define VCMD_PARAM_BLOB_TICKETS 0x10aau
/* [1, 1]: a Venus CONTEXT_INIT may be [4, program lo, hi], the guest process the context is for: the contexts of one program share a memory budget. */
#define VCMD_PARAM_PROGRAM 0x10abu
#define VCMD_RESOURCE_CREATE_BLOB_TICKET 0x12au
#define BLOB_TICKET_UNIT (UINT64_C(64) << 10)
#define BLOB_TICKET_BYTES GPUD_GUEST_PROMISE_MAX
#if PS5WL_GPUD_PHASE_HIST
static unsigned ph_cmd_slot(uint32_t cmd)
{
    switch (cmd) {
    case VCMD_SUBMIT_CMD2: return PH_SUBMIT_CMD2;
    case VCMD_SUBMIT_CMD: return PH_SUBMIT_CMD;
    case VCMD_TRANSFER_GET: return PH_TRANSFER_GET;
    case VCMD_TRANSFER_PUT: return PH_TRANSFER_PUT;
    case VCMD_RESOURCE_BUSY_WAIT: return PH_BUSY_WAIT;
    case VCMD_RESOURCE_UNREF: return PH_RESOURCE_UNREF;
    case VCMD_SYNC_WAIT: return PH_SYNC_WAIT;
    case VCMD_SYNC_CREATE: case VCMD_SYNC_UNREF: case VCMD_SYNC_READ: case VCMD_SYNC_WRITE:
        return PH_SYNC_OTHER;
    case VCMD_CONTEXT_INIT: return PH_CONTEXT_INIT;
    case VCMD_RESOURCE_CREATE_BLOB: return PH_BLOB;
#ifdef PS5WL_GPUD
    case VCMD_RESOURCE_CREATE_GLOBAL: return PH_CREATE_GLOBAL;
    case VCMD_RESOURCE_ATTACH_GLOBAL: return PH_ATTACH_GLOBAL;
    case VCMD_RESOURCE_ATTACH_RUNS: return PH_ATTACH_RUNS;
    case VCMD_RESOURCE_TRANSFER_LAYOUT: return PH_TRANSFER_LAYOUT;
    case VCMD_GET_LAST_SUBMIT_STATUS: return PH_SUBMIT_STATUS;
    case VCMD_SCANOUT_EXPORT: case VCMD_SCANOUT_RELEASE:
    case VCMD_SCANOUT_DUMB_BEGIN: case VCMD_SCANOUT_DUMB_RUNS:
    case VCMD_SCANOUT_BLOB_EXPORT: return PH_SCANOUT;
#endif
    default: return PH_OTHER;
    }
}
#endif
#if PS5WL_GPUD_SLOW_REQUEST
static const char *slow_command_name(uint32_t cmd)
{
    switch (cmd) {
    case VCMD_RESOURCE_UNREF: return "RESOURCE_UNREF";
    case VCMD_TRANSFER_GET: return "TRANSFER_GET";
    case VCMD_TRANSFER_PUT: return "TRANSFER_PUT";
    case VCMD_SUBMIT_CMD: return "SUBMIT_CMD";
    case VCMD_RESOURCE_BUSY_WAIT: return "RESOURCE_BUSY_WAIT";
    case VCMD_CREATE_RENDERER: return "CREATE_RENDERER";
    case VCMD_PING_PROTOCOL_VERSION: return "PING_PROTOCOL_VERSION";
    case VCMD_PROTOCOL_VERSION: return "PROTOCOL_VERSION";
    case VCMD_GET_PARAM: return "GET_PARAM";
    case VCMD_GET_CAPSET: return "GET_CAPSET";
    case VCMD_CONTEXT_INIT: return "CONTEXT_INIT";
    case VCMD_RESOURCE_CREATE_BLOB: return "RESOURCE_CREATE_BLOB";
    case VCMD_SYNC_CREATE: return "SYNC_CREATE";
    case VCMD_SYNC_UNREF: return "SYNC_UNREF";
    case VCMD_SYNC_READ: return "SYNC_READ";
    case VCMD_SYNC_WRITE: return "SYNC_WRITE";
    case VCMD_SYNC_WAIT: return "SYNC_WAIT";
    case VCMD_SUBMIT_CMD2: return "SUBMIT_CMD2";
    case GPUD_VCMD_RESOURCE_IMPORT: return "RESOURCE_IMPORT";
#ifdef PS5WL_GPUD
    case VCMD_RESOURCE_ATTACH_GLOBAL: return "RESOURCE_ATTACH_GLOBAL";
    case VCMD_RESOURCE_CREATE_GLOBAL: return "RESOURCE_CREATE_GLOBAL";
    case VCMD_RESOURCE_TRANSFER_LAYOUT: return "RESOURCE_TRANSFER_LAYOUT";
    case VCMD_RESOURCE_ATTACH_BACKING: return "RESOURCE_ATTACH_BACKING";
    case VCMD_RESOURCE_DETACH_BACKING: return "RESOURCE_DETACH_BACKING";
    case VCMD_RESOURCE_STAGING_PUSH: return "RESOURCE_STAGING_PUSH";
    case VCMD_RESOURCE_STAGING_PULL: return "RESOURCE_STAGING_PULL";
    case VCMD_RESOURCE_STAGING_RELEASE: return "RESOURCE_STAGING_RELEASE";
    case VCMD_GET_LAST_SUBMIT_STATUS: return "GET_LAST_SUBMIT_STATUS";
#ifdef PS5WL_PS5
    case VCMD_SCANOUT_EXPORT: return "SCANOUT_EXPORT";
    case VCMD_SCANOUT_RELEASE: return "SCANOUT_RELEASE";
    case VCMD_SCANOUT_DUMB_BEGIN: return "SCANOUT_DUMB_BEGIN";
    case VCMD_SCANOUT_DUMB_RUNS: return "SCANOUT_DUMB_RUNS";
    case VCMD_SCANOUT_BLOB_EXPORT: return "SCANOUT_BLOB_EXPORT";
#endif
#endif
    default: return "unknown";
    }
}
#endif
#if PS5WL_GPUD_SLOW_REQUEST || PS5WL_PF
static bool request_resource_id(uint32_t cmd, const uint32_t *p, uint32_t n,
                                uint32_t *resource)
{
    if (!n || !p) return false;
    switch (cmd) {
    case VCMD_RESOURCE_CREATE_BLOB:
        /* Host3D request supplies its ID; Venus allocates one in the reply. */
        if (n != 7) return false;
        *resource = p[6];
        return true;
#if PS5WL_PF && defined(PS5WL_GPUD)
    case VCMD_RESOURCE_RETIRE:
        if (n != 4) return false;
        *resource = p[1];
        return true;
#ifdef PS5WL_GPUD_SCANOUT_REG
    case VCMD_SCANOUT_DUMB_BEGIN:
        if (n != 6) return false;
        *resource = p[5];
        return true;
#endif
    case VCMD_RESOURCE_ATTACH_RUNS:
#endif
    case VCMD_RESOURCE_UNREF:
    case VCMD_TRANSFER_GET:
    case VCMD_TRANSFER_PUT:
    case GPUD_VCMD_RESOURCE_IMPORT:
#ifdef PS5WL_GPUD
    case VCMD_RESOURCE_ATTACH_GLOBAL:
    case VCMD_RESOURCE_CREATE_GLOBAL:
    case VCMD_RESOURCE_TRANSFER_LAYOUT:
    case VCMD_RESOURCE_ATTACH_BACKING:
    case VCMD_RESOURCE_DETACH_BACKING:
    case VCMD_RESOURCE_STAGING_PUSH:
    case VCMD_RESOURCE_STAGING_PULL:
    case VCMD_RESOURCE_STAGING_RELEASE:
#ifdef PS5WL_PS5
    case VCMD_SCANOUT_EXPORT:
#endif
#endif
        *resource = p[0];
        return true;
    default: return false;
    }
}
#endif
#if PS5WL_GPUD_PHASE_HIST
#ifdef PS5WL_PS5
#define PH_LOG(...) ps5log(__VA_ARGS__)
#else
#define PH_LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif
#if defined(PS5WL_PS5)
static unsigned long long ph_trace_us(uint64_t ticks)
{
    return ticks * 1000u / 1596300u;          /* invariant PS5 TSC */
}

static void ph_trace_report(void)
{
    static struct gst_window sample;         /* only the phase-hist reporter uses this */
    unsigned i;

    pthread_mutex_lock(&ph_trace_lock);
    sample = ph_trace_window;
    memset(&ph_trace_window, 0, sizeof(ph_trace_window));
    pthread_mutex_unlock(&ph_trace_lock);
    if (!sample.batches)
        return;
    for (i = 0; i < GST_TOP_BATCHES && sample.top[i].ticks; i++) {
        const struct gst_batch *b = &sample.top[i];
        PH_LOG("gpud submit-trace slow rank=%u ctx=%u wire_ctx=%u name=%s vcmd=0x%x words=%u tsc=%llu wall_us=%llu",
               i + 1, b->ctx, b->wire_ctx, b->context, b->op, b->words,
               (unsigned long long)b->start, ph_trace_us(b->ticks));
        for (unsigned layer = 0; layer < 2; layer++) {
            const struct gst_span *span = layer ? b->native : b->ccmd;
            for (unsigned j = 0; j < GST_TOP_SPANS && span[j].ticks; j++)
                PH_LOG("gpud submit-trace top batch=%u ctx=%u layer=%s rank=%u op=%u name=%s arg=%u offset_us=%llu wall_us=%llu",
                       i + 1, b->ctx, layer ? "native" : "virgl", j + 1, span[j].id, span[j].name, span[j].arg,
                       ph_trace_us(span[j].start - b->start), ph_trace_us(span[j].ticks));
        }
    }
    for (i = 0; i < GST_ROWS; i++) {
        const struct gst_count *row = &sample.rows[i];
        if (row->count)
            PH_LOG("gpud submit-trace type layer=%s op=%u name=%s n=%llu avg_us=%llu max_us=%llu total_us=%llu",
                   i < GST_CCMD_N ? "virgl" : "native", i < GST_CCMD_N ? i : i - GST_CCMD_N,
                   row->name, (unsigned long long)row->count, ph_trace_us(row->ticks / row->count),
                   ph_trace_us(row->max), ph_trace_us(row->ticks));
    }
}
#endif
/* One drained interval (deltas): a line per command class that ran, the fence
 * latency, and what woke the fence poll. Stage fields are p50/p95/max in us
 * (bucket upper bounds) and are listed only for stages that ran. */
static void ph_report(uint64_t interval_ms)
{
#if defined(PS5WL_PS5)
    ph_trace_report();
#endif
    for (unsigned c = 0; c < PH_CMD_COUNT; c++) {
        struct ph_snapshot w;
        ph_take(&ph_wall[c], &w);
        struct ph_snapshot st[SLOW_STAGE_COUNT];
        for (unsigned i = 0; i < SLOW_STAGE_COUNT; i++) ph_take(&ph_stage[c][i], &st[i]);
        if (!w.n) continue;
        char line[896];
        int n = snprintf(line, sizeof(line),
                         "gpud phase-hist interval_ms=%llu cmd=%s n=%llu wall_us p50=%llu p95=%llu p99=%llu max=%llu avg=%llu stages(n,p50/p95/max_us):",
                         (unsigned long long)interval_ms, ph_cmd_name[c], (unsigned long long)w.n,
                         (unsigned long long)ph_percentile_us(&w, 50), (unsigned long long)ph_percentile_us(&w, 95),
                         (unsigned long long)ph_percentile_us(&w, 99), (unsigned long long)(w.max_ns / 1000u),
                         (unsigned long long)(w.sum_ns / w.n / 1000u));
        for (unsigned i = 0; i < SLOW_STAGE_COUNT && n > 0 && n < (int)sizeof(line); i++) {
            if (!st[i].n) continue;
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %s=%llu,%llu/%llu/%llu", ph_stage_short[i],
                          (unsigned long long)st[i].n, (unsigned long long)ph_percentile_us(&st[i], 50),
                          (unsigned long long)ph_percentile_us(&st[i], 95), (unsigned long long)(st[i].max_ns / 1000u));
        }
        PH_LOG("%s", line);
    }
    struct ph_snapshot f;
    ph_take(&ph_fence_latency, &f);
    uint64_t pipe = atomic_exchange_explicit(&ph_poll_pipe, 0, memory_order_relaxed);
    uint64_t tmo_pending = atomic_exchange_explicit(&ph_poll_timeout_pending, 0, memory_order_relaxed);
    uint64_t tmo_idle = atomic_exchange_explicit(&ph_poll_timeout_idle, 0, memory_order_relaxed);
    uint64_t other = atomic_exchange_explicit(&ph_poll_other, 0, memory_order_relaxed);
    uint64_t retired = atomic_exchange_explicit(&ph_fences_retired, 0, memory_order_relaxed);
    uint64_t callbacks = atomic_exchange_explicit(&ph_retire_callbacks, 0, memory_order_relaxed);
    if (f.n || pipe || tmo_pending || tmo_idle || other || callbacks)
        PH_LOG("gpud phase-hist interval_ms=%llu fence n=%llu submit_to_retire_us p50=%llu p95=%llu p99=%llu max=%llu | retire_callbacks=%llu retired=%llu | accept-poll wake pipe=%llu timeout_pending=%llu timeout_idle=%llu socket=%llu pending_now=%u",
               (unsigned long long)interval_ms, (unsigned long long)f.n,
               (unsigned long long)ph_percentile_us(&f, 50), (unsigned long long)ph_percentile_us(&f, 95),
               (unsigned long long)ph_percentile_us(&f, 99), (unsigned long long)(f.max_ns / 1000u),
               (unsigned long long)callbacks, (unsigned long long)retired,
               (unsigned long long)pipe, (unsigned long long)tmo_pending, (unsigned long long)tmo_idle,
               (unsigned long long)other, atomic_load(&virgl_pending_fences));
    {   /* the query-gated fences' owner polls (gpud_query_retry.h): how many ran, how many found the renderer lock taken, a peer's submit on a shared resource, or a query without a result, and how long a fence waited for the poll that retired it */
        struct ph_snapshot qw;
        ph_take(&ph_qpoll_wait, &qw);
        const uint64_t qok = atomic_exchange_explicit(&ph_qpoll_ok, 0, memory_order_relaxed);
        const uint64_t qbusy = atomic_exchange_explicit(&ph_qpoll_busy, 0, memory_order_relaxed);
        const uint64_t qpeer = atomic_exchange_explicit(&ph_qpoll_peer, 0, memory_order_relaxed);
        const uint64_t qblocked = atomic_exchange_explicit(&ph_qpoll_blocked, 0, memory_order_relaxed);
        if (qok || qbusy || qpeer || qblocked)
            PH_LOG("gpud phase-hist interval_ms=%llu query-poll retired=%llu lock_busy=%llu peer_submit=%llu blocked=%llu | retry_wait_us n=%llu p50=%llu p95=%llu max=%llu",
                   (unsigned long long)interval_ms, (unsigned long long)qok, (unsigned long long)qbusy, (unsigned long long)qpeer, (unsigned long long)qblocked,
                   (unsigned long long)qw.n, (unsigned long long)ph_percentile_us(&qw, 50), (unsigned long long)ph_percentile_us(&qw, 95),
                   (unsigned long long)(qw.max_ns / 1000u));
    }
    {   /* the renderer lock: its queue, its holders, and what the retire poll pays for it */
        struct ph_snapshot lw, lh, pr;
        ph_take(&ph_lock_wait, &lw);
        ph_take(&ph_lock_hold, &lh);
        ph_take(&ph_poll_rt, &pr);
        if (lw.n)
            PH_LOG("gpud phase-hist interval_ms=%llu virgl-lock acquisitions=%llu wait_us p50=%llu p95=%llu p99=%llu max=%llu | hold_us p50=%llu p95=%llu p99=%llu max=%llu busy_permille=%llu | retire-poll n=%llu rt_us p50=%llu p99=%llu max=%llu",
                   (unsigned long long)interval_ms, (unsigned long long)lw.n,
                   (unsigned long long)ph_percentile_us(&lw, 50), (unsigned long long)ph_percentile_us(&lw, 95), (unsigned long long)ph_percentile_us(&lw, 99), (unsigned long long)(lw.max_ns / 1000u),
                   (unsigned long long)ph_percentile_us(&lh, 50), (unsigned long long)ph_percentile_us(&lh, 95), (unsigned long long)ph_percentile_us(&lh, 99), (unsigned long long)(lh.max_ns / 1000u),
                   (unsigned long long)(interval_ms ? lh.sum_ns / 1000u / interval_ms : 0),
                   (unsigned long long)pr.n, (unsigned long long)ph_percentile_us(&pr, 50), (unsigned long long)ph_percentile_us(&pr, 99), (unsigned long long)(pr.max_ns / 1000u));
    }
    const uint64_t gls = atomic_exchange_explicit(&ph_gl_submits, 0, memory_order_relaxed);
#if defined(PS5WL_PS5)
    if (gls) {
        /* Zink's threaded context / glthread / compile queues only exist when Mesa sees more than one CPU: show what it sees and how many
         * threads the process has (every vrend GL context adds a 'gdrv' driver thread when the threaded context is on). */
        long self = 0;
        unsigned live = 0;
        if (!thr_self(&self))
            for (long tid = self - 4096; tid <= self + 4096; tid++)
                if (tid > 0 && (tid == self || !thr_kill(tid, 0))) live++;
        PH_LOG("gpud phase-hist host: cpus_online=%ld cpus_conf=%ld process_threads=%u", sysconf(_SC_NPROCESSORS_ONLN), sysconf(_SC_NPROCESSORS_CONF), live);
    }
#endif
#if defined(PS5WL_PS5)
    uint64_t native = atomic_exchange_explicit(&ph_pipeline_submits, 0, memory_order_relaxed);
    for (unsigned i = 0; i < 3; i++) {
        struct ph_snapshot p;
        uint64_t calls = atomic_exchange_explicit(&ph_pipeline_calls[i], 0, memory_order_relaxed);
        ph_take(&ph_pipeline_submit[i], &p);
        if (native || p.n)
            PH_LOG("gpud phase-hist radv-pipeline class=%s submits=%llu with_work=%llu pipelines=%llu total_us=%llu avg_us=%llu p50_us<=%llu p99_us<=%llu max_us=%llu",
                   ph_pipeline_name[i], (unsigned long long)native, (unsigned long long)p.n, (unsigned long long)calls,
                   (unsigned long long)(p.sum_ns / 1000u), (unsigned long long)(p.n ? p.sum_ns / p.n / 1000u : 0),
                   (unsigned long long)ph_percentile_us(&p, 50), (unsigned long long)ph_percentile_us(&p, 99),
                   (unsigned long long)(p.max_ns / 1000u));
    }
#endif
    if (gls) {
        const uint64_t sub_ns = atomic_exchange_explicit(&ph_gl_submit_ns, 0, memory_order_relaxed);
        const uint64_t dn = atomic_exchange_explicit(&ph_gl_draw_n, 0, memory_order_relaxed), dns = atomic_exchange_explicit(&ph_gl_draw_ns, 0, memory_order_relaxed);
        const uint64_t gldns = atomic_exchange_explicit(&ph_gl_gldraw_ns, 0, memory_order_relaxed);
        const uint64_t sn = atomic_exchange_explicit(&ph_gl_shader_n, 0, memory_order_relaxed), sns = atomic_exchange_explicit(&ph_gl_shader_ns, 0, memory_order_relaxed);
        const uint64_t ln = atomic_exchange_explicit(&ph_gl_link_n, 0, memory_order_relaxed), lns = atomic_exchange_explicit(&ph_gl_link_ns, 0, memory_order_relaxed);
        uint64_t sec[6];
        for (unsigned i = 0; i < 6; i++) sec[i] = atomic_exchange_explicit(&ph_gl_sec_ns[i], 0, memory_order_relaxed);
        PH_LOG("gpud phase-hist draw-sections (ns per draw): validate+dirty-state=%llu program=%llu binds(ubo/const/sampler/sysval)=%llu vertex=%llu index+xfb+indirect=%llu glDraw=%llu epilogue=%llu (draws=%llu)",
               (unsigned long long)(dn ? sec[0] / dn : 0), (unsigned long long)(dn ? sec[1] / dn : 0), (unsigned long long)(dn ? sec[2] / dn : 0),
               (unsigned long long)(dn ? sec[3] / dn : 0), (unsigned long long)(dn ? sec[4] / dn : 0), (unsigned long long)(dn ? gldns / dn : 0),
               (unsigned long long)(dn ? sec[5] / dn : 0), (unsigned long long)dn);
        PH_LOG("gpud phase-hist gl-submit: submits=%llu submit_ms=%llu | draws=%llu draw_ms=%llu avg_draw_us=%llu (glDraw call itself %llu ms = %llu ns each; the rest is vrend's state work) | shaders=%llu/%llu ms links=%llu/%llu ms | other_ms=%llu (decode, state, non-draw GL)",
               (unsigned long long)gls, (unsigned long long)(sub_ns / 1000000u), (unsigned long long)dn, (unsigned long long)(dns / 1000000u),
               (unsigned long long)(dn ? dns / dn / 1000u : 0), (unsigned long long)(gldns / 1000000u), (unsigned long long)(dn ? gldns / dn : 0), (unsigned long long)sn, (unsigned long long)(sns / 1000000u),
               (unsigned long long)ln, (unsigned long long)(lns / 1000000u),
               (unsigned long long)((sub_ns > dns + sns + lns ? sub_ns - dns - sns - lns : 0) / 1000000u));
    }
    const uint64_t deferred = atomic_exchange_explicit(&ph_fence_deferred, 0, memory_order_relaxed);
    const uint64_t issued = atomic_exchange_explicit(&ph_fence_issued, 0, memory_order_relaxed);
    const uint64_t idle_flush = atomic_exchange_explicit(&ph_fence_idle_flush, 0, memory_order_relaxed);
    if (deferred || issued || idle_flush)
        PH_LOG("gpud phase-hist fence-defer deferred=%llu issued=%llu issued_when_stream_ran_dry=%llu", (unsigned long long)deferred,
               (unsigned long long)issued, (unsigned long long)idle_flush);
}
#undef PH_LOG
static void ph_tick(void)
{
    static uint64_t last_ms;
    static uint64_t interval_ms;
    uint64_t now = now_ms();
    if (!interval_ms) {
        interval_ms = 15000;
#ifndef PS5WL_PS5
        const char *env = getenv("GPUD_PHASE_HIST_INTERVAL_MS"); /* host tests only */
        if (env && strtoul(env, NULL, 10) > 0) interval_ms = strtoul(env, NULL, 10);
#endif
        last_ms = now;
        return;
    }
    if (now - last_ms < interval_ms) return;
    ph_report(now - last_ms);
    last_ms = now;
}
#endif
#if PS5WL_GPUD_PHASE_HIST && !defined(PS5WL_PS5)
/* Host tests have no PS5 watchdog: a sleeping reporter thread drains the
 * histograms. Never built for the console (its 1 s watchdog calls ph_tick). */
static pthread_t ph_host_thread;
static atomic_bool ph_host_stop, ph_host_started;
static void *ph_host_main(void *unused)
{
    (void)unused;
    while (!atomic_load(&ph_host_stop)) {
        const struct timespec nap = {0, 50 * 1000000};
        nanosleep(&nap, NULL);
        ph_tick();
    }
    return NULL;
}
#endif
#ifdef PS5WL_PS5
enum { GPUD_WORKER_POLL = 1, GPUD_WORKER_RECV, GPUD_WORKER_COMMAND,
       GPUD_WORKER_TEARDOWN };
/* Heap accounting (common/census): a thread's heap is booked to the context it works for.  Weak: absent in a build without the census. */
extern void ps5wl_census_thread_set(unsigned owner, unsigned role) __attribute__((weak));
extern unsigned ps5wl_census_thread_owner(void) __attribute__((weak));
extern void ps5wl_heap_account_stall(const char *why) __attribute__((weak));
static void gpud_worker_phase(struct client *c, unsigned phase, uint32_t cmd)
{
    struct gpud_worker_watch *watch = c->watch;
    atomic_store(&watch->cmd, cmd);
#ifdef PS5WL_GPUD
    const uint32_t ctx_id = c->virgl_ctx ? c->virgl_ctx : c->ctx;
#else
    const uint32_t ctx_id = c->ctx;
#endif
    atomic_store(&watch->ctx, ctx_id);
    /* role 6 = vtest-worker (pf THR_CPU role IDs); the threads this worker starts (Venus ring/queue, RADV queues) inherit the owner (gpud_threads.c).
     * A Venus core context id and a guest virgl context id are numbers from two counters: the heap ledger's owner for a virgl client is its id plus
     * GPUD_CENSUS_VIRGL_OWNER, so "heap-owner: ctx=100015" is guest GL context 15 and "ctx=15" the Venus context 15 (a ledger that gave both the number 15 made
     * live GL contexts look like destroyed Venus contexts that kept their heap). */
#define GPUD_CENSUS_VIRGL_OWNER 100000u
    const uint32_t owner = c->virgl_ctx ? GPUD_CENSUS_VIRGL_OWNER + c->virgl_ctx : c->ctx;
    if (ps5wl_census_thread_set && ps5wl_census_thread_owner() != owner)
        ps5wl_census_thread_set(owner, 6);
    atomic_store(&watch->phase_ms, now_ms());
    atomic_store(&watch->phase, phase);
}
#if PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
/* Called by the watchdog once a second.  A worker inside one request (receiving it or executing it) for GPUD_STALL_SAMPLE_MS, and a thread that
 * has held virgl_lock or the Venus core lock that long, are interrupted once for their registers and stack (gpud_stall_sample.h) and logged:
 * who holds the lock, in which request, and where in the code it is blocked.  Each target is sampled at most every 5 s. */
static struct gss_request stall_request;     /* watchdog thread only */
static uint64_t stall_lock_sampled_ms[2], stall_sweep_ms;

/* Threads that are not request workers but can hold things up: every thread ps5wl_thread_create starts (the Venus ring, queue and monitor threads,
 * Mesa's and RADV's helpers; gpud_threads.c registers each around its entry), and whatever else calls gpud_thread_register.  The fatal-signal report
 * (ps5wl_gpud_fatal_waits) reads this table without a lock, so a slot is filled before `used` is published and the kernel thread id is what it signals. */
#define STALL_THREADS 256u
static struct { long tid; void *entry; char name[24]; _Atomic bool used; } stall_threads[STALL_THREADS];
static pthread_mutex_t stall_threads_lock = PTHREAD_MUTEX_INITIALIZER;
void gpud_thread_register_entry(const char *name, void *entry)
{
    const long tid = gss_self_tid();
    pthread_mutex_lock(&stall_threads_lock);
    /* A thread registered twice (the pthread_create wrapper, then ps5wl_thread_create's pool entry) keeps one slot with the later name and entry; the slot
     * is withdrawn while it is rewritten, so the lock-free fatal report never reads a half-written name. */
    unsigned slot = STALL_THREADS;
    for (unsigned i = 0; i < STALL_THREADS; i++)
        if (atomic_load_explicit(&stall_threads[i].used, memory_order_relaxed) && stall_threads[i].tid == tid) {
            slot = i;
            atomic_store_explicit(&stall_threads[i].used, false, memory_order_release);
            break;
        }
    for (unsigned i = 0; slot == STALL_THREADS && i < STALL_THREADS; i++)
        if (!atomic_load_explicit(&stall_threads[i].used, memory_order_relaxed)) slot = i;
    if (slot < STALL_THREADS) {
        stall_threads[slot].tid = tid;
        stall_threads[slot].entry = entry;
        snprintf(stall_threads[slot].name, sizeof(stall_threads[slot].name), "%s", name);
        atomic_store_explicit(&stall_threads[slot].used, true, memory_order_release);
    }
    pthread_mutex_unlock(&stall_threads_lock);
}
void gpud_thread_register(const char *name) { gpud_thread_register_entry(name, NULL); }
void gpud_thread_unregister(void)
{
    const long tid = gss_self_tid();
    pthread_mutex_lock(&stall_threads_lock);
    for (unsigned i = 0; i < STALL_THREADS; i++)
        if (atomic_load_explicit(&stall_threads[i].used, memory_order_relaxed) && stall_threads[i].tid == tid)
            atomic_store_explicit(&stall_threads[i].used, false, memory_order_release);
    pthread_mutex_unlock(&stall_threads_lock);
}

/* The compositor's fatal-signal handler (safety.c) calls this on the crashing thread before it exits: one line per registered thread with its
 * _umtx_op wait object, so a corrupted word's address can be paired with a thread blocked on it.  Async-signal-safe (gpud_stall_sample.h): no lock,
 * no stdio, no allocation.  One report per process; at most GPUD_FATAL_WAITS_BUDGET_MS in all, 3 ms for a thread to answer. */
#define GPUD_FATAL_WAITS_BUDGET_MS 400u
void ps5wl_gpud_fatal_waits(gss_raw_emit_fn emit, gss_pc_fn module_of)
{
    static atomic_flag started = ATOMIC_FLAG_INIT;
    if (!gss_installed || atomic_flag_test_and_set(&started)) return;
    const long self = gss_self_tid();
    const uint64_t begin = gss_now_ms();
    unsigned listed = 0, answered = 0, skipped = 0;
    for (unsigned i = 0; i < STALL_THREADS + MAX_CLIENTS; i++) {
        long tid;
        const char *name;
        uintptr_t entry = 0;
        if (i < STALL_THREADS) {
            if (!atomic_load_explicit(&stall_threads[i].used, memory_order_acquire)) continue;
            tid = stall_threads[i].tid;
            name = stall_threads[i].name;
            entry = (uintptr_t)stall_threads[i].entry;
        } else {
            const struct gpud_worker_watch *w = &worker_watch[i - STALL_THREADS];
            if (!atomic_load(&w->active) || !atomic_load(&w->thread_set)) continue;
            tid = w->tid;
            name = "worker";
            bool registered = false;
            for (unsigned k = 0; k < STALL_THREADS && !registered; k++)
                registered = atomic_load_explicit(&stall_threads[k].used, memory_order_acquire) && stall_threads[k].tid == tid;
            if (registered) continue;
        }
        if (tid <= 0 || tid == self) continue;
        if (gss_now_ms() - begin > GPUD_FATAL_WAITS_BUDGET_MS) { skipped++; continue; }
        listed++;
        if (gss_fatal_one(name, tid, entry, emit, module_of, 3)) answered++;
    }
    char line[96];
    struct gss_text t = { line, line + sizeof(line) - 2 };
    gss_text_str(&t, "ps5wl FATAL waits listed=");
    gss_text_dec(&t, listed);
    gss_text_str(&t, " answered=");
    gss_text_dec(&t, answered);
    gss_text_str(&t, " over_budget=");
    gss_text_dec(&t, skipped);
    *t.at++ = '\n';
    emit(line, (size_t)(t.at - line));
}

static const struct gpud_worker_watch *stall_worker_of(pthread_t thread)
{
    for (unsigned i = 0; i < MAX_CLIENTS; i++)
        if (atomic_load(&worker_watch[i].thread_set) && pthread_equal(worker_watch[i].thread, thread))
            return &worker_watch[i];
    return NULL;
}
static void stall_emit(const char *line) { ps5log("gpud %s", line); }
static void stall_log_sample(const char *who, pthread_t thread)
{
    if (!gss_sample(thread, &stall_request, 200)) {
        ps5log("gpud stall-sample %s: no registers (signal not handled within 200 ms)", who);
        return;
    }
    char head[720], scan[900];
    gss_format(&stall_request, head, sizeof(head), scan, sizeof(scan));
    ps5log("gpud stall-sample %s %s", who, head);
    ps5log("gpud stall-sample %s %s", who, scan);
    /* Who owns what this thread is blocked on (a libthr mutex's owner is in the umutex word), and where that one thread is.  Only the owner
     * is signalled, never a sweep; the idle sweep workers are followed only when they turn out to wait on an owned mutex. */
    gss_follow_owners(who, stall_request.rdi, stall_request.rsi, stall_request.rip, !strncmp(who, "sweep", 5), stall_emit);
}
/* The compositor watchdog, when the main loop has been stuck for seconds: the registers its SIGUSR2 handler recorded from the stuck main thread. */
void ps5wl_gpud_stall_main_waiter(uintptr_t rip, uintptr_t rdi, uintptr_t rsi)
{
    gss_follow_owners("main thread", rdi, rsi, rip, false, stall_emit);
}
/* The registered name of the thread with this kernel thread id (the table above), for the stall lines. */
static const char *stall_thread_name(long tid)
{
    for (unsigned i = 0; i < STALL_THREADS; i++)
        if (atomic_load_explicit(&stall_threads[i].used, memory_order_acquire) && stall_threads[i].tid == tid)
            return stall_threads[i].name;
    return NULL;
}
/* The Venus PC sampler (core/venus_pc_profile.h): a ring thread found asleep on one _umtx_op object for a second or more, in a command or between its samples.  The
 * owner of a libthr mutex (the SDK allocator's among them) is in the object: it is named, sampled (registers, frames, stack words) and followed to what it waits for,
 * whichever thread it is.  Called on the sampler's thread, at most once per ring per 5 s, and each owner at most once per 5 s. */
void ps5wl_gpud_stall_ring_waiter(const char *who, uintptr_t rip, uintptr_t rdi, uintptr_t rsi)
{
    gss_follow_owners(who, rdi, rsi, rip, false, stall_emit);
}
static void stall_describe(char *out, size_t size, pthread_t thread)
{
    const struct gpud_worker_watch *w = stall_worker_of(thread);
    if (w)
        snprintf(out, size, "worker fd=%d ctx=%u cmd=%u phase=%u", atomic_load(&w->fd), atomic_load(&w->ctx),
                 atomic_load(&w->cmd), atomic_load(&w->phase));
    else
        snprintf(out, size, "thread that is not a request worker (retire/sync/accept/cleanup/venus)");
}
/* What the kernel says each thread of this process waits for, summarised as a histogram (vtest/gpud_stall_kproc.h). */
static void stall_kernel_emit(const char *line) { ps5log("gpud stall-%s", line); }
static void stall_kernel_threads(void) { gpud_stall_kproc_report(stall_kernel_emit); }
/* The same census on the compositor's 15 s memory sample: the thread count by kernel thread name and wait channel. */
void ps5wl_gpud_log_kernel_threads(void) { gpud_stall_kproc_report(stall_kernel_emit); }

static void gpud_stall_scan(uint64_t now)
{
    bool triggered = false;
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        struct gpud_worker_watch *w = &worker_watch[i];
        if (!atomic_load(&w->active) || !atomic_load(&w->thread_set)) continue;
        const unsigned phase = atomic_load(&w->phase);
        if (phase != GPUD_WORKER_RECV && phase != GPUD_WORKER_COMMAND) continue;
        const uint64_t started = atomic_load(&w->phase_ms);
        if (!started || now < started || now - started < GPUD_STALL_SAMPLE_MS || (w->sampled_ms && now - w->sampled_ms < 5000)) continue;
        w->sampled_ms = now;
        triggered = true;
        char who[160];
        snprintf(who, sizeof(who), "worker fd=%d ctx=%u cmd=%u phase=%u age_ms=%llu", atomic_load(&w->fd), atomic_load(&w->ctx),
                 atomic_load(&w->cmd), phase, (unsigned long long)(now - started));
        stall_log_sample(who, w->thread);
    }
    pthread_t owner;
    uint64_t since;
    unsigned waiting;
    const char *what;
    char holder[160], who[320];
    if (gpud_fair_owner(&virgl_lock, &owner, &since, &waiting) && now >= since && now - since >= GPUD_STALL_SAMPLE_MS &&
        (!stall_lock_sampled_ms[0] || now - stall_lock_sampled_ms[0] >= 5000)) {
        stall_lock_sampled_ms[0] = now;
        triggered = true;
        stall_describe(holder, sizeof(holder), owner);
        snprintf(who, sizeof(who), "virgl_lock held_ms=%llu waiting=%u holder=%s", (unsigned long long)(now - since), waiting, holder);
        pthread_t again;
        uint64_t since_again;
        unsigned w2;
        if (gpud_fair_owner(&virgl_lock, &again, &since_again, &w2) && since_again == since && pthread_equal(again, owner))
            stall_log_sample(who, owner);
    }
    if (gpud_core_lock_owner(&owner, &since, &what) && now >= since && now - since >= GPUD_STALL_SAMPLE_MS &&
        (!stall_lock_sampled_ms[1] || now - stall_lock_sampled_ms[1] >= 5000)) {
        stall_lock_sampled_ms[1] = now;
        triggered = true;
        stall_describe(holder, sizeof(holder), owner);
        snprintf(who, sizeof(who), "venus_core_lock held_ms=%llu in=%s holder=%s", (unsigned long long)(now - since), what, holder);
        pthread_t again;
        uint64_t since_again;
        const char *what_again;
        if (gpud_core_lock_owner(&again, &since_again, &what_again) && since_again == since && pthread_equal(again, owner))
            stall_log_sample(who, owner);
    }
    /* Something is stalled: look at every other worker, once per 10 s, to see what the rest of gpud is doing meanwhile (a global allocator or VM lock would show
     * them all blocked in the same call).  Only gpud's own request workers are signalled: the earlier sweep of EVERY thread of the process (compositor, audio, LKL core)
     * interrupted their blocking calls, and the embedded PulseAudio's poll() failed 0.4-1.1 s after it began in all 11 collect-pf95b stalls that killed it. */
    if (triggered && (!stall_sweep_ms || now - stall_sweep_ms >= 10000)) {
        stall_sweep_ms = now;
        stall_kernel_threads();
        /* where the heap is at this stall, by owner, thread, module and site (kernel counters and census atomics only: no allocator call on this thread) */
        if (ps5wl_heap_account_stall) ps5wl_heap_account_stall("gpud stall");
        for (unsigned i = 0; i < MAX_CLIENTS; i++) {
            struct gpud_worker_watch *w = &worker_watch[i];
            if (!atomic_load(&w->active) || !atomic_load(&w->thread_set) || w->sampled_ms == now) continue;
            char who[120];
            snprintf(who, sizeof(who), "sweep worker fd=%d ctx=%u cmd=%u phase=%u", atomic_load(&w->fd), atomic_load(&w->ctx),
                     atomic_load(&w->cmd), atomic_load(&w->phase));
            stall_log_sample(who, w->thread);
        }
    }
}
#endif
#if !(PS5WL_GPUD_STALL_SAMPLE) && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
void gpud_thread_register_entry(const char *name, void *entry) { (void)name; (void)entry; }
void gpud_thread_register(const char *name) { (void)name; }
void gpud_thread_unregister(void) {}
#endif
/* Fixed slots live for the server's lifetime. The watcher never locks a
 * client registry, a client mutex or vrend: a renderer stall stays visible. */
static void gpud_watch_workers(void)
{
    uint64_t now = now_ms();
#if PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    gpud_stall_scan(now);
#endif
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        struct gpud_worker_watch *watch = &worker_watch[i];
        if (!atomic_load(&watch->active)) continue;
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && defined(PS5WL_GPUD)
        gpud_submit_pc_tick(&watch->submit_pc, now);
#endif
        unsigned phase = atomic_load(&watch->phase);
        if (phase == GPUD_WORKER_POLL) {
            /* Idle worker: bytes queued on its socket for seconds = a reader that does not read; an empty socket
             * while the peer waits = the request never arrived (see gpud_worker_watch.h). */
            int queued = 0, fd = atomic_load(&watch->fd);
            if (fd < 0 || ioctl(fd, FIONREAD, &queued)) queued = 0;
            uint64_t polled = atomic_load(&watch->phase_ms);
            if (gpud_pending_tick(&watch->pending, now, polled, queued))
                ps5log("gpud vtest worker not reading fd=%d ctx=%u last_cmd=%u queued_bytes=%d pending_ms=%llu poll_age_ms=%llu",
                       fd, atomic_load(&watch->ctx), atomic_load(&watch->cmd), queued,
                       (unsigned long long)(now - watch->pending.pending_since_ms),
                       (unsigned long long)(now - polled));
            continue;
        }
        if (phase < GPUD_WORKER_RECV || phase > GPUD_WORKER_TEARDOWN) continue;
        uint64_t started = atomic_load(&watch->phase_ms);
        uint64_t reported = atomic_load(&watch->reported_ms);
        if (!started || now < started || now - started < 2000 ||
            (reported && now - reported < 1000))
            continue;
        atomic_store(&watch->reported_ms, now);
        ps5log("gpud vtest worker stalled fd=%d ctx=%u cmd=%u phase=%u phase_started_ms=%llu age_ms=%llu",
               atomic_load(&watch->fd), atomic_load(&watch->ctx),
               atomic_load(&watch->cmd), phase,
               (unsigned long long)started, (unsigned long long)(now - started));
    }
}
/* FN1/KF1 (compositor side): the fe: lines, every 15 s from the watchdog.  Nothing here blocks: the client registry and each client mutex are
 * only try-locked (`busy` counts the ones skipped), the venus core ledger is read by gpud_core_fe_stats, worker slots are plain atomic loads.
 *   fe: fences venus=<core live>/<oldest ms>@<ctx> venus_pend=<vtest pending>/<oldest ms> virgl=<pending>/<oldest ms> waits expired lost_ctx enq busy
 *   fe: vtest live ph=<poll/recv/command/teardown workers> max_cmd_age_ms (+cmd, ctx, phase of that worker) acc rej cls
 *   fe: venus ring_max_cmd_bytes near_full ring_batches blob_infl res_live */
static void gpud_fe_report(uint64_t now)
{
    unsigned ph[GPUD_WORKER_TEARDOWN + 1] = {0}, live = 0, age_cmd = 0, age_ctx = 0, age_phase = 0;
    uint64_t cmd_age = 0;
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        const struct gpud_worker_watch *w = &worker_watch[i];
        if (!atomic_load(&w->active)) continue;
        live++;
        const unsigned phase = atomic_load(&w->phase);
        if (phase <= GPUD_WORKER_TEARDOWN) ph[phase]++;
        if (phase < GPUD_WORKER_RECV || phase > GPUD_WORKER_TEARDOWN) continue;
        const uint64_t started = atomic_load(&w->phase_ms);
        if (started && now > started && now - started > cmd_age) {
            cmd_age = now - started;
            age_cmd = atomic_load(&w->cmd);
            age_ctx = atomic_load(&w->ctx);
            age_phase = phase;
        }
    }
    unsigned vn_n = 0, vg_n = 0, waits = 0, expired = 0, busy = 0;
    uint64_t vn_old = 0, vg_old = 0;
    if (pthread_mutex_trylock(&clients_lock)) {
        busy++;
    } else {
        for (struct client *c = clients; c; c = c->next) {
            if (pthread_mutex_trylock(&c->mutex)) { busy++; continue; }
#ifdef PS5WL_GPUD
            const bool virgl = c->virgl_capset != 0;
#else
            const bool virgl = false;
#endif
            for (const struct pending *p = c->pending; p; p = p->next) {
                const uint64_t age = now > p->submitted_ms ? now - p->submitted_ms : 0;
                if (virgl) { vg_n++; if (age > vg_old) vg_old = age; }
                else { vn_n++; if (age > vn_old) vn_old = age; }
            }
            for (const struct waiting *w = c->waiting; w; w = w->next) {
                waits++;
                expired += w->deadline != UINT64_MAX && now >= w->deadline;
            }
            pthread_mutex_unlock(&c->mutex);
        }
        pthread_mutex_unlock(&clients_lock);
    }
    struct gpud_core_fe_stats core;
    gpud_core_fe_stats(&core);
    busy += core.busy;
    ps5log("fe: fences venus=%u/%llu@%u venus_pend=%u/%llu virgl=%u/%llu waits=%u expired=%u lost_ctx=%llu enq=%llu busy=%u",
           core.fences_live, (unsigned long long)(core.oldest_fence_ns / 1000000u), core.oldest_ctx, vn_n,
           (unsigned long long)vn_old, vg_n, (unsigned long long)vg_old, waits, expired,
           (unsigned long long)core.lost_ctx, (unsigned long long)core.fences_enq, busy);
    ps5log("fe: vtest live=%u ph=%u/%u/%u/%u max_cmd_age_ms=%llu cmd=%u ctx=%u phase=%u acc=%llu rej=%llu cls=%llu",
           live, ph[GPUD_WORKER_POLL], ph[GPUD_WORKER_RECV], ph[GPUD_WORKER_COMMAND], ph[GPUD_WORKER_TEARDOWN],
           (unsigned long long)cmd_age, age_cmd, age_ctx, age_phase,
           (unsigned long long)atomic_load(&fe_accepted), (unsigned long long)atomic_load(&fe_rejected),
           (unsigned long long)atomic_load(&fe_closed));
    struct venus_fe_ring ring;
    venus_fe_ring_stats(&ring);
    ps5log("fe: venus ring_max_cmd_bytes=%u near_full=%llu ring_batches=%llu blob_infl=%u res_live=%u",
           ring.max_cmd_bytes, (unsigned long long)ring.near_full, (unsigned long long)ring.batches,
           core.blob_infl, core.res_live);
}
/* The 15 s tick of the watchdog: the fe: lines and the thread census (gpud threads by entry function, kernel threads by wait channel). */
static void gpud_fe_tick(void)
{
    static uint64_t next_ms; /* watchdog thread only */
    const uint64_t now = now_ms();
    if (!next_ms) next_ms = now + 15000;
    if (now < next_ms) return;
    next_ms = now + 15000;
    gpud_fe_report(now);
#ifdef PS5WL_GPUD
    ps5wl_gpud_log_threads();
#if PS5WL_GPUD_STALL_SAMPLE
    ps5wl_gpud_log_kernel_threads();
#endif
#endif
}
#if defined(PS5WL_GPUD) && defined(PS5WL_PS5)
static void virgl_rammap_quiesce_tick(void);
#endif
static void *gpud_watchdog_main(void *unused)
{
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    (void)unused;
    pthread_mutex_lock(&watchdog_lock);
    while (!watchdog_stop) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("gpud-watchdog");
#endif
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec++;
        pthread_cond_timedwait(&watchdog_cond, &watchdog_lock, &until);
        if (watchdog_stop) break;
        pthread_mutex_unlock(&watchdog_lock);
        gpud_watch_workers();
        venus_metrics_drain();
#ifdef PS5WL_GPU_TIMELINE
        ps5wl_gpu_timeline_tick();
#endif
#if PS5WL_GPUD_PHASE_HIST
        ph_tick();
#endif
#if defined(PS5WL_GPUD) && defined(PS5WL_PS5)
        virgl_rammap_quiesce_tick();
#endif
        gpud_fe_tick();
        pthread_mutex_lock(&watchdog_lock);
    }
#ifdef PS5WL_GPU_TIMELINE
    ps5wl_gpu_timeline_finish();
#endif
    watchdog_done = true;
    pthread_cond_broadcast(&watchdog_cond);
    pthread_mutex_unlock(&watchdog_lock);
    return NULL;
}
#endif
#if PS5WL_GPUD_PHASE_HIST
static uint64_t ph_now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
#endif
#if defined(PS5WL_GPUD) && (!defined(PS5WL_PS5) || PS5WL_GPUD_VTEST_TRACE)
static uint64_t virgl_now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
#endif
static bool output(int fd, const void *buf, size_t size)
{
    while (size) {
        ssize_t n = send(fd, buf, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (!n) { errno = EPIPE; return false; }
        buf = (const char *)buf + n; size -= n;
    }
    return true;
}
static bool reply(struct client *c, uint32_t cmd, const void *data, uint32_t words)
{
    uint32_t h[] = {words, cmd};
#ifdef PS5WL_PS5
    capture_reply(c, cmd, h, sizeof(h), data, (size_t)words * 4);
#endif
    GPUD_PF_START(at);
    if (!output(c->fd, h, sizeof(h))) {
        GPUD_PF_END(GPUD_VTEST_REPLY, at, gpud_pf_request(), cmd, gpud_pf_pair(sizeof(h) + (uint64_t)words * 4, 0));
#ifdef PS5WL_PS5
        int error = errno;
        ps5wl_gpu_trace_incomplete(capture, "gpu wire capture partial reply header");
        ps5log("gpud vtest reply failed fd=%d cmd=%u phase=header errno=%d", c->fd, cmd, error);
#endif
        return false;
    }
    if (words && !output(c->fd, data, words * 4)) {
        GPUD_PF_END(GPUD_VTEST_REPLY, at, gpud_pf_request(), cmd, gpud_pf_pair(sizeof(h) + (uint64_t)words * 4, 0));
#ifdef PS5WL_PS5
        int error = errno;
        ps5wl_gpu_trace_incomplete(capture, "gpu wire capture partial reply payload");
        ps5log("gpud vtest reply failed fd=%d cmd=%u phase=body errno=%d", c->fd, cmd, error);
#endif
        return false;
    }
    GPUD_PF_END(GPUD_VTEST_REPLY, at, gpud_pf_request(), cmd, gpud_pf_pair(sizeof(h) + (uint64_t)words * 4, 1));
    return true;
}
static bool send_fd(struct client *c, int fd, uint64_t object, bool sync_pipe)
{
#ifdef PS5WL_PS5
    if (capture && !sync_pipe)
        ps5wl_gpu_trace_incomplete(capture, "gpu wire capture outbound SHM FD live bytes inaccessible");
#else
    (void)object; (void)sync_pipe;
#endif
    char byte = 0, control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    memset(control, 0, sizeof(control));
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(fd));
    ssize_t n;
    GPUD_PF_START(at);
    do { n = sendmsg(c->fd, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    GPUD_PF_END(GPUD_VTEST_FD, at, gpud_pf_request(), object, gpud_pf_pair(sync_pipe, n == 1));
#ifdef PS5WL_PS5
    if (capture) {
        if (n == 1 && sync_pipe)
            ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_FD_BYTES,
                                 VCMD_SYNC_WAIT, PS5WL_GPU_TRACE_TO_CLIENT | PS5WL_GPU_TRACE_FD_SYNC,
                                 object, 0, NULL, 0, NULL, 0);
        else if (n != 1)
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture outbound FD send failed");
    }
#endif
    return n == 1;
}
static uint64_t u64(const uint32_t *p) { return p[0] | ((uint64_t)p[1] << 32); }
/* The descriptor message of S1's RESOURCE_IMPORT: ONE data byte in its own message carrying ONE SCM_RIGHTS descriptor.  Returns the descriptor or -1; every other descriptor that
 * arrives with it is closed.  Waits at most 3 s (the client sends it right behind the command). */
static int recv_fd(struct client *c)
{
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_SOCKET_WAIT);
#endif
    struct pollfd pfd = {c->fd, POLLIN, 0};
    int ready;
    GPUD_PF_START(at);
    do { ready = poll(&pfd, 1, 3000); } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        GPUD_PF_END(GPUD_VTEST_RECV_FD, at, gpud_pf_request(), 0, 0);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
        return -1;
    }
    char byte, control[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec iov = { &byte, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    ssize_t n;
    do { n = recvmsg(c->fd, &msg, 0); } while (n < 0 && errno == EINTR);
    int fd = -1;
    if (n == 1 && !(msg.msg_flags & MSG_CTRUNC))
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
            size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t i = 0; i < count; i++) {
                int got; memcpy(&got, CMSG_DATA(cm) + i * sizeof(int), sizeof(got));
                if (fd < 0) { fd = got; fcntl(fd, F_SETFD, FD_CLOEXEC); } else close(got);
            }
        }
    GPUD_PF_END(GPUD_VTEST_RECV_FD, at, gpud_pf_request(), fd >= 0, 0);
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_DISPATCH);
#endif
    return fd;
}
static bool valid_sync(struct client *c, uint32_t id) { return id && id < c->sync_count && c->syncs[id].live; }
/* A command handler that fails closes the connection (the core then loses the guest's context and fails every command of it): say which check it was. */
#define CMD_FAIL(c, why) do { (c)->fail_why = (why); return false; } while (0)

#if PS5WL_PF
static void gpud_pf_signal(const struct waiting *w, uint64_t at, uint64_t fence, bool ok)
{
    GPUD_PF_END(GPUD_WAIT_SIGNAL, at, w->pf_request, fence, ok);
    if (w->pf_start && !gpud_pf_same_window(w->pf_start, at))
        GPUD_PF_END(GPUD_WAIT_LATENCY, w->pf_start, w->pf_request, fence, ok);
}
#else
#define gpud_pf_signal(w, at, fence, ok) ((void)0)
#endif
/* A released sync id that nothing still names (no pending submit point, no live wait), or 0. Caller holds c->mutex. */
static uint32_t sync_reusable(struct client *c)
{
    for (uint32_t id = 1; id < c->sync_count; id++) {
        if (c->syncs[id].live) continue;
        bool named = false;
        for (const struct pending *b = c->pending; b && !named; b = b->next)
            for (unsigned i = 0; i < b->count && !named; i++) named = b->points[i].id == id;
        for (const struct waiting *w = c->waiting; w && !named; w = w->next)
            for (unsigned i = 0; i < w->count && !named; i++) named = w->points[i].id == id;
        if (!named) return id;
    }
    return 0;
}
static void check_waits(struct client *c, uint64_t fence)
{
    (void)fence;
    struct waiting **p = &c->waiting;
    uint64_t now = now_ms();
    unsigned expired = 0;
    for (const struct waiting *w = c->waiting; w; w = w->next)
        expired += w->deadline != UINT64_MAX && now >= w->deadline;
    while (*p) {
        struct waiting *w = *p;
        bool done = !w->any;
        for (unsigned i = 0; i < w->count; i++) {
            bool ready = c->syncs[w->points[i].id].value >= w->points[i].value;
            if (w->any) done |= ready; else done &= ready;
        }
        /* A wait that timed out must NOT become readable: Venus' vtest renderer (sync_wait_poll) treats a readable fd as "the syncs
         * signalled" and the guest then recycles command buffers and memory the host is still executing (Zink over Venus reset its
         * pools under lavapipe's queue thread: SIGSEGV in lvp_execute_cmd_buffer).  So nothing is written on timeout, and the write end
         * stays open past the deadline: a hang-up without data is VK_ERROR_DEVICE_LOST to the guest's poll, and a guest thread can start
         * that poll late (descheduled, a console stall).  An expired entry is closed once its points are reached (written then: still the
         * truth), or, only while more than EXPIRED_WAIT_KEEP expired entries pile up, EXPIRED_WAIT_GRACE_MS after its deadline. */
        const bool keep = w->deadline == UINT64_MAX || now < w->deadline ||
                          expired <= EXPIRED_WAIT_KEEP || now < w->deadline + EXPIRED_WAIT_GRACE_MS;
        if (!done && keep) { p = &w->next; continue; }
        if (!done) expired--;
        sync_trace_verbose("wait-ready ctx=%u points=%u complete=%u timeout=%u",
                   c->ctx, w->count, done, !done);
        for (unsigned i = 0; i < w->count; i++)
            sync_trace_verbose("wait-point ctx=%u sync=%u requested=%llu value=%llu",
                       c->ctx, w->points[i].id,
                       (unsigned long long)w->points[i].value,
                       (unsigned long long)c->syncs[w->points[i].id].value);
        /* Keep our read end until after writing, so a dead client cannot raise
         * SIGPIPE in the compositor. At most one byte is ever written. */
        if (done) {
            char byte = 1;
            ssize_t n;
            GPUD_PF_START(at);
            do { n = write(w->writefd, &byte, 1); } while (n < 0 && errno == EINTR);
            gpud_pf_signal(w, at, fence, n == 1);
#ifdef PS5WL_PS5
            if (capture) {
                if (n == 1)
                    ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_FD_SIGNAL,
                                         VCMD_SYNC_WAIT, PS5WL_GPU_TRACE_TO_CLIENT | PS5WL_GPU_TRACE_FD_SYNC,
                                         w->capture_slot, 0, &byte, 1, NULL, 0);
                else
                    ps5wl_gpu_trace_incomplete(capture, "gpu wire capture sync pipe signal failed");
            }
#endif
        }
        close(w->writefd); close(w->readfd);
        *p = w->next; free(w); c->waiting_count--;
    }
}
/* An idle guest connection has no timer to service unless the explicit
 * diagnostic trace is enabled: sleep until its socket receives a command or
 * closes. Fence completions call check_waits directly; a finite sync wait arms
 * one wake-up EXPIRED_WAIT_GRACE_MS after its deadline (the pressure rule of
 * check_waits), never again after that. */
static int wait_timeout(struct client *c)
{
    int timeout = -1;
    uint64_t now = now_ms();
    CLIENT_LOCK(c);
    for (const struct waiting *w = c->waiting; w; w = w->next) {
        if (w->deadline == UINT64_MAX || now >= w->deadline + EXPIRED_WAIT_GRACE_MS) continue;
        const uint64_t at = w->deadline + EXPIRED_WAIT_GRACE_MS;
        uint64_t remaining = at > now ? at - now : 0;
        if (remaining > INT_MAX) remaining = INT_MAX;
        if (timeout < 0 || remaining < (uint64_t)timeout) timeout = (int)remaining;
    }
    CLIENT_UNLOCK(c);
#if PS5WL_GPUD_VTEST_TRACE
    if (timeout < 0 || timeout > 5000) timeout = 5000;
#endif
    return timeout;
}
static void retire(void *opaque, uint32_t ring, uint64_t fence)
{
    sync_trace_verbose("retire ctx=%u ring=%u fence=%llu", ((struct client *)opaque)->ctx,
               ring, (unsigned long long)fence);
    struct client *c = opaque;
    GPUD_PF_START(at);
    unsigned idle_count = 0;
    struct idle_notice idle_notices[MAX_CLIENTS];
    CLIENT_LOCK(c);
    struct pending **p = &c->pending;
    while (*p && (*p)->fence != fence) p = &(*p)->next;
    if (*p) {
        struct pending *b = *p;
        for (unsigned i = 0; i < b->count; i++) {
            struct sync *s = &c->syncs[b->points[i].id];
            if (s->value < b->points[i].value) s->value = b->points[i].value;
        }
        *p = b->next;
        if (b->next) b->next->newer = b->newer;
        else c->venus_oldest = b->newer;
        const bool advance = !b->next;
        free(b);
        c->pending_count--;
        if (advance) idle_count = idle_update(c, false, idle_notices);
        check_waits(c, fence);
    }
    CLIENT_UNLOCK(c);
    idle_notify(idle_notices, idle_count, c, fence);
    GPUD_PF_END(GPUD_VTEST_RETIRE, at, gpud_pf_vctx(c), ring, fence);
}

static void venus_context_lost(void *opaque)
{
    struct client *c = opaque;
    /* Do not wait for control-channel DESTROY to fail the affected watches. */
    struct idle_notice notices[MAX_CLIENTS];
    CLIENT_LOCK(c);
    unsigned count = idle_update(c, true, notices);
    CLIENT_UNLOCK(c);
    idle_notify(notices, count, c, 0);
    shutdown(c->fd, SHUT_RDWR);
}
#ifdef PS5WL_GPUD
static uint32_t virgl_id_hash(const void *key)
{
    return (uint32_t)(uintptr_t)key * 2654435761u;
}
static bool virgl_id_equal(const void *a, const void *b) { return a == b; }
static void virgl_weak_destroy(void *value) { (void)value; }
static void *virgl_key(uint32_t id) { return (void *)(uintptr_t)id; }

static void virgl_write_fence(void *cookie, uint32_t fence)
{
    (void)cookie;
    (void)fence;
    sync_trace_verbose("virgl implicit-fence time_ns=%llu id=%u",
                       (unsigned long long)virgl_now_ns(), fence);
}
static void virgl_write_context_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t fence)
{
    (void)cookie;
#if !defined(PS5WL_PS5) || PS5WL_GPUD_VTEST_TRACE
    uint64_t retired_ns = virgl_now_ns();
#endif
#if PS5WL_GPUD_PHASE_HIST
    const uint64_t ph_retired_ns = ph_now_ns();
    atomic_fetch_add_explicit(&ph_retire_callbacks, 1, memory_order_relaxed);
#endif
    GPUD_PF_START(retire_start);
    GPUD_PF_LOCK(&clients_lock, GPUD_LOCK_CLIENTS, 0);
    for (struct client *c = clients; c; c = c->next) {
        if (c->virgl_ctx != ctx) continue;
        CLIENT_LOCK(c);
        if (c->virgl_ctx != ctx) {
            CLIENT_UNLOCK(c);
            continue;
        }
        /* Closing clears the generation, then takes c->mutex to drain it
         * before removing the client from the registry and freeing it. */
        GPUD_PF_UNLOCK(&clients_lock, GPUD_LOCK_CLIENTS);
        struct pending **at = &c->pending;
        while (*at) {
            struct pending *p = *at;
            if (p->ring != ring || p->fence > fence) { at = &p->next; continue; }
            for (unsigned i = 0; i < p->count; i++) {
                struct sync *s = &c->syncs[p->points[i].id];
                if (s->value < p->points[i].value) s->value = p->points[i].value;
            }
            sync_trace_verbose("virgl fence-retire time_ns=%llu ctx=%u ring=%u fence=%llu submitted_ms=%llu",
                       (unsigned long long)retired_ns, ctx, ring,
                       (unsigned long long)p->fence, (unsigned long long)p->submitted_ms);
#if PS5WL_GPUD_PHASE_HIST
            if (p->submitted_ns && ph_retired_ns >= p->submitted_ns)
                ph_record(&ph_fence_latency, ph_retired_ns - p->submitted_ns);
            atomic_fetch_add_explicit(&ph_fences_retired, 1, memory_order_relaxed);
#endif
            GPUD_PF_MARK(GPUD_VIRGL_RETIRED, retire_start, ctx, p->fence, fence);
            *at = p->next; free(p); c->pending_count--;
            atomic_fetch_sub(&virgl_pending_fences, 1);
        }
        check_waits(c, fence);
        if (ring == 0 && fence != UINT64_MAX &&
            atomic_load_explicit(&c->virgl_proof_signaled, memory_order_relaxed) < fence)
            atomic_store_explicit(&c->virgl_proof_signaled, fence, memory_order_release);
        CLIENT_UNLOCK(c);
        GPUD_PF_END(GPUD_VTEST_RETIRE, retire_start, gpud_pf_pair(ctx, 0), ring, fence);
        return;
    }
    GPUD_PF_UNLOCK(&clients_lock, GPUD_LOCK_CLIENTS);
}
static struct virgl_renderer_callbacks virgl_callbacks = {
    .version = VIRGL_RENDERER_CALLBACKS_VERSION,
    .write_fence = virgl_write_fence,
    .write_context_fence = virgl_write_context_fence,
};

/* Current-context bookkeeping is thread local. Remaining users of ctx0
 * bind it only inside this lease and unbind before handing it to a peer. */
#if PS5WL_GPUD_LOG_FWD
/* Which thread holds virgl_lock (the post-mortem below runs inside vrend's logger, i.e. on the thread that holds it). */
static _Thread_local unsigned virgl_lock_held;
/* The last 512 reference drops (any connection): a resource that a context error names as illegal may have just
 * lost a holder, or all of them. */
static struct drop_rec {
    uint32_t id, ctx;
    uint64_t ms;
    char name[20];
    bool core_unmapped, last;
} drop_ring[512];
static unsigned drop_ring_n;
#endif
#if PS5WL_GPUD_PHASE_HIST
static _Thread_local uint64_t ph_lock_acquired_ns;      /* this thread's current hold segment started */
#endif
/* The thread that runs a guest connection's request makes that connection's GL context current BEFORE it takes virgl_lock, keeps it current through the request's lock sections,
 * and releases it after the last one (virgl_owner_leave), while it still owns the connection (virgl_owner_lock): no eglMakeCurrent, and so no wait for Mesa's display mutex,
 * ever runs under virgl_lock on this path.  Another thread uses the connection's context only with virgl_owner_lock held (the retire workers, a context creation's
 * deferred-fence flush), so the context is never current on two threads. */
static _Thread_local struct client *virgl_owner_req;   /* the connection this thread is serving between virgl_owner_enter and virgl_owner_leave */
static _Thread_local void *virgl_prebound_gl;           /* vrend's handle of the context this thread bound ahead of the lock, NULL: none */
/* Which context serves the current lock section (virgl_enter_for / virgl_end): a guest section (the connection's own context, or none), a host section on the owner thread's guest context, on
 * the thread's own host context (a thread with no guest context: a retire worker, the accept thread's poll), or, when that context cannot be made, ctx0's under the lock (the old lease). */
enum virgl_lane { VIRGL_LANE_GUEST, VIRGL_LANE_HOST_ON_GUEST, VIRGL_LANE_HOST_HELPER, VIRGL_LANE_CTX0 };
static _Thread_local enum virgl_lane virgl_lane;
static _Thread_local uint64_t virgl_hold_long_ns;       /* a hold of at least VIRGL_HOLD_LONG_NS ended: reported after the unlock */
#define VIRGL_HOLD_LONG_NS 5000000ull
static atomic_uint virgl_hold_long_count;
static atomic_uint_fast64_t virgl_hold_long_max_ns;
static atomic_uint virgl_decodes_outside, virgl_decodes_inside;   /* streams decoded without / under the lock (virgl_submit_cmd_unlocked_compile: a claim the lock must keep is virgl_claim_shared's !widen) */
/* Why a stream was not widen (a stream can have several reasons): the connection's own retained bindings, a non-Venus external alias (a scanout image), a blob, a resource with retained
 * bindings, one retiring, a backing with bindings.  Counted per stream that was not widen and logged with the long holds: they say which class keeps the lock. */
enum { VIRGL_NW_CLIENT, VIRGL_NW_ALIAS, VIRGL_NW_BLOB, VIRGL_NW_RETAINED, VIRGL_NW_RETIRING, VIRGL_NW_BACKING, VIRGL_NW_COUNT };
static atomic_uint virgl_nonwide_why[VIRGL_NW_COUNT];
/* what kept connections under the lock through virgl_retained: detached resources marked by class (alias, blob, backing, other), resolved, and how often the table was full */
static atomic_uint virgl_retain_marks[4], virgl_retain_resolved, virgl_retain_overflows;
static _Thread_local unsigned virgl_widen_list_n, virgl_widen_list_cls;
static _Thread_local bool virgl_widen_list_full;
static _Thread_local unsigned virgl_widen_why;
static _Thread_local const char *virgl_hold_stage;    /* what the thread was doing when the long hold ended (the slow-request stage) */
#if PS5WL_GPUD_PHASE_HIST
/* Ends the hold segment's accounting (before the unlock); virgl_hold_report logs a long one after it: nothing is written while the lock is held. */
static inline void virgl_hold_close(void)
{
    const uint64_t ns = ph_now_ns() - ph_lock_acquired_ns;
    ph_record(&ph_lock_hold, ns);
    if (ns >= VIRGL_HOLD_LONG_NS) {
        virgl_hold_long_ns = ns;
#if PS5WL_GPUD_SLOW_REQUEST
        virgl_hold_stage = slow_current && slow_current->active ? slow_stage_name[slow_current->stage] : "no request";
#endif
    }
}
#else
static inline void virgl_hold_close(void) {}
#endif
static void virgl_hold_report(void)
{
    const uint64_t ns = virgl_hold_long_ns;
    if (!ns) return;
    virgl_hold_long_ns = 0;
    const unsigned n = atomic_fetch_add_explicit(&virgl_hold_long_count, 1, memory_order_relaxed) + 1;
    uint64_t max = atomic_load_explicit(&virgl_hold_long_max_ns, memory_order_relaxed);
    while (ns > max && !atomic_compare_exchange_weak_explicit(&virgl_hold_long_max_ns, &max, ns, memory_order_relaxed, memory_order_relaxed)) {}
    /* the 1st, 2nd, 4th, 8th ... hold of 5 ms or more, and every one of 250 ms or more */
    if ((n & (n - 1)) == 0 || ns >= 250000000ull)
        ps5log("gpud lock-hold: %llu us by %s in %s (holds over 5 ms: %u, longest %llu us; streams decoded outside the lock %u, under it %u; not outside because: connection %u, alias %u, blob %u, retained %u, retiring %u, backing %u)",
               (unsigned long long)(ns / 1000), virgl_owner_req ? virgl_owner_req->name : "a non-request thread", virgl_hold_stage ? virgl_hold_stage : "?", n,
               (unsigned long long)(atomic_load_explicit(&virgl_hold_long_max_ns, memory_order_relaxed) / 1000),
               atomic_load_explicit(&virgl_decodes_outside, memory_order_relaxed), atomic_load_explicit(&virgl_decodes_inside, memory_order_relaxed),
               atomic_load_explicit(&virgl_nonwide_why[VIRGL_NW_CLIENT], memory_order_relaxed), atomic_load_explicit(&virgl_nonwide_why[VIRGL_NW_ALIAS], memory_order_relaxed),
               atomic_load_explicit(&virgl_nonwide_why[VIRGL_NW_BLOB], memory_order_relaxed), atomic_load_explicit(&virgl_nonwide_why[VIRGL_NW_RETAINED], memory_order_relaxed),
               atomic_load_explicit(&virgl_nonwide_why[VIRGL_NW_RETIRING], memory_order_relaxed), atomic_load_explicit(&virgl_nonwide_why[VIRGL_NW_BACKING], memory_order_relaxed));
    if ((n & (n - 1)) == 0 || ns >= 250000000ull)
        ps5log("gpud lock-hold: retained detached resources marked: alias %u, blob %u, backing %u, other %u; resolved %u; table full %u times; the connection of this stream held %u (first: class %u, full %d)",
               atomic_load_explicit(&virgl_retain_marks[0], memory_order_relaxed), atomic_load_explicit(&virgl_retain_marks[1], memory_order_relaxed),
               atomic_load_explicit(&virgl_retain_marks[2], memory_order_relaxed), atomic_load_explicit(&virgl_retain_marks[3], memory_order_relaxed),
               atomic_load_explicit(&virgl_retain_resolved, memory_order_relaxed), atomic_load_explicit(&virgl_retain_overflows, memory_order_relaxed),
               virgl_widen_list_n, virgl_widen_list_cls, (int)virgl_widen_list_full);
}
static void virgl_prebind(struct client *c)
{
    if (virgl_renderer_bind_gl_handle(c->virgl_gl))
        virgl_prebound_gl = c->virgl_gl;
}
/* try_only: give up instead of waiting for the lock.  wait_ms: with try_only, queue for the lock that long first (0: take it only when it is free and nobody is queued). */
static bool virgl_enter_for(bool try_only, bool bind_ctx0, unsigned wait_ms)
{
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_VIRGL_LOCK);
#endif
#if PS5WL_GPUD_PHASE_HIST
    const uint64_t ph_lock_t0 = ph_now_ns();
#endif
    /* A host section (virgl_begin: a resource publication, an unref's storage, a context's teardown: work that needs some GL context and no particular one) is served by the owner
     * thread's own guest context, which stays current, or by a context of the thread's own: either is bound before the lock is taken, so no EGL call runs under it and no thread shares
     * ctx0's context.  A guest section binds the connection's context ahead of the lock as before. */
    enum virgl_lane lane = VIRGL_LANE_GUEST;
    if (bind_ctx0) {
        lane = VIRGL_LANE_CTX0;
        if (virgl_owner_req && virgl_owner_req->virgl_gl) {
            if (!virgl_prebound_gl) virgl_prebind(virgl_owner_req);
            if (virgl_prebound_gl) lane = VIRGL_LANE_HOST_ON_GUEST;
        }
        if (lane == VIRGL_LANE_CTX0 && virgl_renderer_thread_gl_prepare()) {
            virgl_renderer_thread_gl_bind();
            lane = VIRGL_LANE_HOST_HELPER;
        }
    } else if (!try_only && virgl_owner_req && !virgl_prebound_gl && virgl_owner_req->virgl_gl) {
        virgl_prebind(virgl_owner_req);
    }
    if (try_only) {
        if (wait_ms ? virgl_registry_timedlock(wait_ms) : virgl_registry_trylock())
            return false;
    } else {
        virgl_registry_lock();
    }
#if PS5WL_GPUD_PHASE_HIST
    ph_lock_acquired_ns = ph_now_ns();
    ph_record(&ph_lock_wait, ph_lock_acquired_ns - ph_lock_t0);
#endif
#if PS5WL_GPUD_LOG_FWD
    virgl_lock_held++;
#endif
    virgl_lane = lane;
    if (lane == VIRGL_LANE_CTX0) {
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_VREND_BIND);
#endif
        virgl_renderer_force_ctx_0();
    }
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_VREND);
#endif
    return true;
}

static bool virgl_enter(bool try_only, bool bind_ctx0) { return virgl_enter_for(try_only, bind_ctx0, 0); }
static void virgl_begin(void) { (void)virgl_enter(false, true); }
/* Guest commands, transfers and query owners select their own EGL context
 * through vrend. They need the registry, not a detour through ctx0. */
static void virgl_begin_guest(void) { (void)virgl_enter(false, false); }
/* Release the EGL context this thread holds, if it holds one.  A lock hold that never bound a GL context (the closing client's 1 ms idle poll, a registry or
 * metadata section) has nothing to release: no eglMakeCurrent, so no display-mutex round trip under virgl_lock.  eglGetCurrentContext reads only the
 * thread's own EGL state (no display lock). */
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
static _Thread_local bool virgl_test_slow_unbind;    /* native host test: this thread's next release of a context takes 2 s, as the console's driver can */
#endif
static void virgl_unbind_current(void)
{
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    if (eglGetCurrentContext() == EGL_NO_CONTEXT)
        return;
#endif
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
    if (virgl_test_slow_unbind) {
        virgl_test_slow_unbind = false;
        gpud_note("synthetic guest GL context unbind begin");
        nanosleep(&(struct timespec){.tv_sec = 2}, NULL);
    }
#endif
    vrend_winsys_make_context_current(NULL);
}
/* All GL contexts of the connection let go of what they do not need (virgl_trim_contexts).  The caller holds virgl_owner_lock; none is
 * current afterwards. */
static void virgl_trim_owned(struct client *c)
{
    void (*trim)(void) = atomic_load(&virgl_gl_trim);
    atomic_store(&c->virgl_trim_wanted, false);
    if (trim && c->virgl_ctx && c->virgl_gl) virgl_renderer_trim_gl_handle(c->virgl_gl, trim);
}
/* Between virgl_owner_enter and virgl_owner_leave this thread owns the connection: its first guest lock section binds the connection's GL context before taking the lock. */
static void virgl_owner_enter(struct client *c)
{
    OWNER_LOCK(c);
    virgl_owner_req = c;
}
static void virgl_owner_leave(struct client *c)
{
    if (virgl_prebound_gl) {
        virgl_prebound_gl = NULL;
        virgl_unbind_current();
    }
    /* between two requests, where the connection's context is unbound anyway; not when the texture went meanwhile */
    if (atomic_load_explicit(&c->virgl_trim_wanted, memory_order_relaxed)) {
        if (atomic_load(&virgl_released_held)) virgl_trim_owned(c);
        else atomic_store(&c->virgl_trim_wanted, false);
    }
    virgl_owner_req = NULL;
    OWNER_UNLOCK(c);
}
static void virgl_end(void)
{
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_VREND_UNBIND);
#endif
    /* A thread that bound a context ahead of the lock keeps it through the section (a guest section's own, a host section's own or its helper); only the old ctx0 lease, or a section on
     * a thread that bound nothing (or whose context was destroyed in it), unbinds under the lock. */
    const enum virgl_lane lane = virgl_lane;
    if ((lane == VIRGL_LANE_CTX0 || (lane != VIRGL_LANE_HOST_HELPER && !virgl_prebound_gl)) && !virgl_renderer_thread_gl_is_current())
        virgl_unbind_current();      /* (a thread whose own host context is the one current has nothing to give up) */
#if PS5WL_GPUD_LOG_FWD
    virgl_lock_held--;
#endif
    virgl_hold_close();
    virgl_registry_unlock();
    virgl_hold_report();
    if (lane != VIRGL_LANE_HOST_HELPER && virgl_prebound_gl) (void)virgl_renderer_bind_gl_handle(virgl_prebound_gl);   /* a no-op unless vrend switched elsewhere inside the section (ctx0, another context): back, off the lock */
    else if (lane == VIRGL_LANE_HOST_HELPER) virgl_renderer_thread_gl_release();                                          /* the thread's host context goes back to the pool (unbound first), off the lock */
#if PS5WL_GPUD_SLOW_REQUEST
    slow_stage_set(SLOW_DISPATCH);
#endif
}

/* Links are protected by virgl_lock; ready/completion is handed off by
 * the short wait mutex. The stack node cannot return until unlinked. */
static void virgl_signal_native_waiters(struct virgl_resource_waiter **list)
{
    if (!*list) return;
    pthread_mutex_lock(&virgl_resource_wait_lock);
    while (*list) {
        struct virgl_resource_waiter *waiter = *list;
        *list = waiter->next;
        waiter->complete = true;
        pthread_cond_signal(&waiter->ready);
    }
    pthread_mutex_unlock(&virgl_resource_wait_lock);
}

enum virgl_wait_lane { VIRGL_REGISTRY, VIRGL_CTX0, VIRGL_GUEST };

static void virgl_wait_for_native_access(struct virgl_resource_waiter **list,
                                         enum virgl_wait_lane lane)
{
    struct virgl_resource_waiter waiter = {
        .next = *list, .ready = PTHREAD_COND_INITIALIZER,
    };
    *list = &waiter;
    if (lane != VIRGL_REGISTRY) virgl_end();
    else virgl_registry_unlock();
    GPUD_PF_START(at);
    pthread_mutex_lock(&virgl_resource_wait_lock);
    while (!waiter.complete)
        pthread_cond_wait(&waiter.ready, &virgl_resource_wait_lock);
    pthread_mutex_unlock(&virgl_resource_wait_lock);
    GPUD_PF_END(GPUD_VIRGL_LANE_WAIT, at, gpud_pf_request(), lane, 0);
    pthread_cond_destroy(&waiter.ready);
    if (lane == VIRGL_CTX0) virgl_begin();
    else if (lane == VIRGL_GUEST) virgl_begin_guest();
    else virgl_registry_lock();
}

static struct virgl_venus_alias *virgl_venus_alias_get(const struct stat *st)
{
    pthread_mutex_lock(&virgl_venus_alias_lock);
    struct virgl_venus_alias **head =
        &virgl_venus_aliases[backing_bucket(st->st_dev, st->st_ino)];
    struct virgl_venus_alias *alias = *head;
    while (alias && (alias->dev != st->st_dev || alias->ino != st->st_ino))
        alias = alias->next;
    if (!alias) {
        alias = calloc(1, sizeof(*alias));
        if (alias) {
            alias->dev = st->st_dev;
            alias->ino = st->st_ino;
            alias->next = *head;
            alias->link = head;
            if (*head) (*head)->link = &alias->next;
            *head = alias;
        }
    }
    if (alias) alias->references++;
    pthread_mutex_unlock(&virgl_venus_alias_lock);
    return alias;
}

static void virgl_venus_alias_put(struct virgl_venus_alias *alias)
{
    if (!alias) return;
    pthread_mutex_lock(&virgl_venus_alias_lock);
    if (!--alias->references) {
        *alias->link = alias->next;
        if (alias->next) alias->next->link = alias->link;
        free(alias);
    }
    pthread_mutex_unlock(&virgl_venus_alias_lock);
}

/* The allocation representing the generation can outlive its wire ID.
 * At that point only the native finalizer and detached attachment edges
 * can name it. The native object owns its own storage throughout. */
static void virgl_generation_put(struct gpud_virgl_resource *res)
{
    if (!res->binding_watched || atomic_fetch_sub(&res->binding_references, 1) == 1) {
        virgl_venus_alias_put(res->venus_import);
        free(res);
    }
}

static void virgl_binding_released(void *opaque)
{
    struct gpud_virgl_resource *res = opaque;
    atomic_store(&res->binding_dead, true);
    virgl_generation_put(res);
}

static bool virgl_watch_binding(struct gpud_virgl_resource *res)
{
#ifndef PS5WL_PS5
    /* host tests (tests/vtest-retained-bindings.py): the unresolved classes (a scanout alias, a blob, mapped backing) cannot be made on this host, so this makes an ordinary shared resource one */
    if (getenv("PS5WL_TEST_NO_WATCH")) return false;
#endif
    if ((res->external_alias && !res->venus_import) || res->blob_size ||
        res->backing_attached || res->backing_busy)
        return false;
    if (!res->binding_watched) {
        if (!virgl_renderer_resource_watch_binding_release(res->id, virgl_binding_released, res))
            return false;
        /* The renderer table still has its pipe reference. */
        atomic_init(&res->binding_references, 2);
        atomic_init(&res->binding_dead, false);
        res->binding_watched = true;
    }
    return true;
}

static void virgl_unlink_shared_ref(struct virgl_ref *ref)
{
    *ref->shared_link = ref->shared_next;
    if (ref->shared_next) ref->shared_next->shared_link = ref->shared_link;
}

static void virgl_retain_binding_ref(struct client *c, struct virgl_ref *ref)
{
    struct gpud_virgl_resource *res = ref->resource;
    atomic_fetch_add(&res->binding_references, 1);
    ref->binding_owner = c;
    ref->prev = NULL;
    ref->next = res->binding_refs;
    if (ref->next) ref->next->prev = ref;
    res->binding_refs = ref;
}

static void virgl_forget_binding_ref(struct virgl_ref *ref)
{
    struct gpud_virgl_resource *res = ref->resource;
    if (ref->prev) ref->prev->next = ref->next;
    else res->binding_refs = ref->next;
    if (ref->next) ref->next->prev = ref->prev;
    ref->binding_owner = NULL;
    virgl_generation_put(res);
}

static void virgl_drop_binding_ref(struct virgl_ref *ref)
{
    virgl_unlink_shared_ref(ref);
    virgl_forget_binding_ref(ref);
    free(ref);
}

static struct client **virgl_access_owner(struct gpud_virgl_resource *res)
{
    return res->venus_import ? &res->venus_import->owner : &res->submit_owner;
}

static struct virgl_resource_waiter **virgl_access_waiters(struct gpud_virgl_resource *res)
{
    return res->venus_import ? &res->venus_import->waiters : &res->access_waiters;
}

static bool virgl_resource_in_native_use(struct gpud_virgl_resource *res)
{
    return *virgl_access_owner(res) || res->native_access;
}

/* A connection's owner lock keeps these references live while its thread
 * sleeps. Take the entire set before decode; never wait while holding part
 * of it. First sharing cannot change the set during a native span. */
static struct gpud_virgl_resource *virgl_shared_blocker(struct client *c)
{
    for (struct virgl_ref *ref = c->virgl_shared_refs, *next; ref; ref = next) {
        next = ref->shared_next;
        struct gpud_virgl_resource *res = ref->resource;
        if (ref->binding_owner && (atomic_load(&res->binding_dead) ||
            (res->references && !virgl_renderer_resource_may_have_bindings(res->id)))) {
            virgl_drop_binding_ref(ref);
            continue;
        }
        if (virgl_resource_in_native_use(res) || res->backing_busy)
            return res;
    }
    return NULL;
}

/* Called with virgl_lock.  A detached resource that no renderer state references any more (its pipe resource has the registry's reference only) is resolved: the flags that kept streams
 * under the lock go away with it.  This is what the sticky per-connection flag was: it never cleared, so one scanout image dropped while bound kept every later stream of the
 * compositor's connection under the lock.  A connection that drops resources in bursts (a game's guest-memory-backed textures: thousands in a minute on the console) keeps them all
 * in the list; a long list is pruned every 16th claim, so a claim does not pay thousands of lookups. */
struct virgl_retained_node {
    struct virgl_retained_node *next;
    uint32_t id;
    uint64_t serial;
    unsigned cls;
};
#define VIRGL_RETAINED_MAX 4096
static void virgl_retained_prune(struct client *c)
{
    if (c->virgl_retained_n > 256 && (c->virgl_retained_tick++ & 15)) return;
    for (struct virgl_retained_node **pp = &c->virgl_retained; *pp;) {
        struct virgl_retained_node *n = *pp;
        struct gpud_virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(n->id));
        const bool same = res && res->serial == n->serial;
        if (same && res->retained_bindings && virgl_renderer_resource_may_have_bindings(res->id)) { pp = &n->next; continue; }
        if (same) res->retained_bindings = false;
        *pp = n->next;
        free(n);
        c->virgl_retained_n--;
        atomic_fetch_add_explicit(&virgl_retain_resolved, 1, memory_order_relaxed);
    }
}

static void virgl_retained_clear(struct client *c)
{
    while (c->virgl_retained) {
        struct virgl_retained_node *n = c->virgl_retained;
        c->virgl_retained = n->next;
        free(n);
    }
    c->virgl_retained_n = 0;
}

static bool virgl_claim_shared(struct client *c, bool decode)
{
    if (c->virgl_retained_n) virgl_retained_prune(c);
    unsigned why = c->virgl_retained_n || c->virgl_retained_overflow ? 1u << VIRGL_NW_CLIENT : 0;
    if (decode) {
        virgl_widen_list_n = c->virgl_retained_n;
        virgl_widen_list_cls = c->virgl_retained_n ? c->virgl_retained->cls : 0;
        virgl_widen_list_full = c->virgl_retained_overflow;
    }
    for (struct virgl_ref *ref = c->virgl_shared_refs; ref; ref = ref->shared_next) {
        struct gpud_virgl_resource *res = ref->resource;
        *virgl_access_owner(res) = c;
        ref->may_have_bindings |= decode;
        /* (a non-Venus external alias, a scanout image, is not a reason: it is in the claim set like any shared resource, and the console log said it was the commonest class) */
        if (res->retained_bindings && !virgl_renderer_resource_may_have_bindings(res->id))
            res->retained_bindings = false;       /* its detaching connection's stale references are gone */
        if (res->blob_size) why |= 1u << VIRGL_NW_BLOB;
        if (res->retained_bindings) why |= 1u << VIRGL_NW_RETAINED;
        if (res->retiring) why |= 1u << VIRGL_NW_RETIRING;
        if (ref->binding_owner && res->backing_attached) why |= 1u << VIRGL_NW_BACKING;
    }
    if (decode) virgl_widen_why = why;
    return why == 0;
}

static void virgl_release_shared(struct client *c)
{
    for (struct virgl_ref *ref = c->virgl_shared_refs; ref; ref = ref->shared_next) {
        struct gpud_virgl_resource *res = ref->resource;
        struct client **owner = virgl_access_owner(res);
        if (*owner) {
            *owner = NULL;
            virgl_signal_native_waiters(virgl_access_waiters(res));
        }
    }
}

static void virgl_wait_shared_use(struct gpud_virgl_resource *res, enum virgl_wait_lane lane)
{
    while (res && virgl_resource_in_native_use(res))
        virgl_wait_for_native_access(virgl_access_waiters(res), lane);
}

/* A context owner arms this thread only for renderer spans it may lend.
 * The release hook leaves its EGL context current and the registry lease
 * is taken back before the caller resumes registry work. */
static _Thread_local bool virgl_unlock_armed;
static _Thread_local bool virgl_submit_widen;
/* The connection's stream is decoded with virgl_lock released (virgl_submit_cmd_unlocked_compile): the lock is not held, so vrend's release hook answers "released" without releasing
 * anything and its reacquire hook does nothing; every native span inside the stream then runs as it does after a real release. */
static _Thread_local bool virgl_decode_unlocked;
#if PS5WL_GPUD_SLOW_REQUEST
/* The vrend release hook is on the submit's own thread. Reset before each
 * decoder call; no cross-context atomics or lock needed for these counters. */
static _Thread_local unsigned virgl_submit_lock_lends;
static _Thread_local unsigned virgl_submit_lock_refusals;
static _Thread_local unsigned virgl_submit_claimed_shared;
static _Thread_local bool virgl_submit_was_wide;
static _Thread_local bool virgl_submit_may_lend;
#if defined(PS5WL_PS5)
/* Mesa's util cache is linked separately into libgallium (Zink) and RADV. */
static void (*zink_cache_profile)(uint64_t out[6]);
static void (*radv_cache_profile)(uint64_t out[5]);
static _Thread_local uint64_t zink_cache_before[6], radv_cache_before[5];
#endif
#endif

/* The shared access set remains reserved through decoder epilogue. */
static bool virgl_allow_reserved_native(void)
{
    return virgl_submit_widen;
}
#ifdef PS5WL_PS5
static bool venus_lease_open(void);
#endif
/* This thread's lock section goes on without the lock: the hold segment ends (a hold of 5 ms or more is reported after the unlock), and virgl_lock_relend takes it back through the FIFO. */
static void virgl_lock_lend(void)
{
#if PS5WL_GPUD_LOG_FWD
    virgl_lock_held--;
#endif
    virgl_hold_close();
    virgl_registry_unlock();
    virgl_hold_report();
}
static void virgl_lock_relend(void)
{
#if PS5WL_GPUD_PHASE_HIST
    const uint64_t ph_lock_t0 = ph_now_ns();
#endif
    virgl_registry_lock();
#if PS5WL_GPUD_PHASE_HIST
    ph_lock_acquired_ns = ph_now_ns();
    ph_record(&ph_lock_wait, ph_lock_acquired_ns - ph_lock_t0);
#endif
#if PS5WL_GPUD_LOG_FWD
    virgl_lock_held++;
#endif
}
static int virgl_blocking_release(void *cookie)
{
    (void)cookie;
    if (virgl_decode_unlocked) return 1;     /* already not held: vrend's native spans run as they do after a release (a draw, a read-back, a compile on a helper), and the reacquire is a no-op */
#ifdef PS5WL_PS5
    /* A thread holding a Venus read lease gates its producer's native
     * submits until its GL read is flushed. It must keep virgl_lock until
     * then: another thread admitted meanwhile would wait on those submits
     * while the lease owner waits for this lock. */
    if (venus_lease_open()) return 0;
#endif
    if (!virgl_unlock_armed) {
#if PS5WL_GPUD_SLOW_REQUEST
        if (virgl_submit_may_lend) virgl_submit_lock_refusals++;
#endif
        return 0;
    }
#if PS5WL_GPUD_SLOW_REQUEST
    if (virgl_submit_may_lend) virgl_submit_lock_lends++;
#endif
    virgl_lock_lend();
    return 1;
}
static void virgl_blocking_reacquire(void *cookie)
{
    (void)cookie;
    if (virgl_decode_unlocked) return;
    virgl_lock_relend();
}
#ifdef PS5WL_GPUD
/* A long RADV sync wait (Mesa 0144) lets go of the renderer lock for its length (gpud_renderer_wait.h): a client that waits for its GPU work does not hold every other client,
 * and the guest's control queue behind them, for the 13.7 s of the 2026-12-19 Spotify freeze.  vrend decides whether this thread is at a point where that is safe
 * (virgl_renderer_wait_begin), the release hook whether this path allows it.  Exported to the Mesa DSOs (compositor/meson.build). */
static struct gpud_renderer_wait_stats renderer_wait_stats;
static bool renderer_wait_vrend_begin(void) { return virgl_renderer_wait_begin(); }
static void renderer_wait_vrend_end(void) { virgl_renderer_wait_end(); }
static _Thread_local char renderer_wait_token;
__attribute__((visibility("default"))) void *ps5wl_gpud_renderer_wait_begin(void)
{
    const enum gpud_renderer_wait_verdict verdict = gpud_renderer_wait_begin(&virgl_lock, renderer_wait_vrend_begin, &renderer_wait_stats);
    /* An unheld verdict was one counter for two different threads: a GL request thread inside a span that already let the lock go (a draw, a compile, a read-back: correct, the
     * wait is outside the lock), and every other thread (a Venus ring or queue thread, a sync thread, a worker: they never held it).  Only the first is about a GL request, so
     * the line says which; "request threads unheld" growing while a GL client stalls would mean a wait outside the lock that something else still held. */
    static atomic_uint unheld_request;
    if (verdict == GPUD_WAIT_UNHELD && virgl_owner_req)
        atomic_fetch_add_explicit(&unheld_request, 1, memory_order_relaxed);
    /* the 1st, 2nd, 4th, 8th ... of each kind is logged: a release is a wait that outlasted its pause threshold (Mesa 0144's sync wait of 20 ms and more:
     * the Spotify freeze of 2026-12-19 held the lock 13.7 s in one); a refusal means vrend or the embedder did not allow a release at a point where the thread holds the lock */
    const unsigned n = atomic_load_explicit(verdict == GPUD_WAIT_RELEASED ? &renderer_wait_stats.released :
                                            verdict == GPUD_WAIT_REFUSED ? &renderer_wait_stats.refused : &renderer_wait_stats.unheld, memory_order_relaxed);
    if (n && (n & (n - 1)) == 0)
        ps5log("gpud renderer-wait: %s (refused=%u released=%u unheld=%u, of which GL request threads inside a lent span=%u)", verdict == GPUD_WAIT_RELEASED ? "lock let go for a long wait" :
               verdict == GPUD_WAIT_REFUSED ? "lock kept for a long wait: vrend or the embedder did not allow a release here" :
               virgl_owner_req ? "a GL request thread, the lock is not held (a lent span)" : "not a GL request thread: it never held the lock",
               atomic_load_explicit(&renderer_wait_stats.refused, memory_order_relaxed), atomic_load_explicit(&renderer_wait_stats.released, memory_order_relaxed),
               atomic_load_explicit(&renderer_wait_stats.unheld, memory_order_relaxed), atomic_load_explicit(&unheld_request, memory_order_relaxed));
    return verdict == GPUD_WAIT_RELEASED ? &renderer_wait_token : NULL;
}
__attribute__((visibility("default"))) void ps5wl_gpud_renderer_wait_end(void *token)
{
    if (token) gpud_renderer_wait_end(renderer_wait_vrend_end);
}
/* Called inside malloc when memory is short, and with the arena's lock held (core/gpud_guest.c): takes no lock. */
bool ps5wl_gpud_renderer_held(void)
{
    return gpud_fair_mine(&virgl_lock);
}
#ifndef PS5WL_PS5
/* Host tests only (tests/vrend-wait/layer.c): whether the calling thread holds virgl_lock right now (bit 0), and whether it is serving a guest GL request (bit 1). */
__attribute__((visibility("default"))) int ps5wl_gpud_test_lock_state(void)
{
    pthread_t owner;
    uint64_t since;
    unsigned waiting;
    const bool held = gpud_fair_owner(&virgl_lock, &owner, &since, &waiting) && pthread_equal(owner, pthread_self());
    return (held ? 1 : 0) | (virgl_owner_req ? 2 : 0);
}
#endif
#endif
/* Track work even in a stream without guest sync points. The lifetime path
 * must observe a real native fence, not just the absence of guest waits. */
static int virgl_submit_cmd_unlocked_compile(struct client *c, void *buffer, int ndw)
{
    struct gpud_virgl_resource *blocker;
    while ((blocker = virgl_shared_blocker(c)))
        virgl_wait_for_native_access(virgl_access_waiters(blocker), VIRGL_GUEST);
#ifdef PS5WL_GPUD_INPLACE
    if (atomic_load(&virgl_rammap_quiescing)) return ESHUTDOWN;
    virgl_decodes_inflight++;
#endif
    c->virgl_submitting = c->virgl_native_dirty = true;
    c->virgl_work_seq++;
    const bool widen = virgl_claim_shared(c, true);
#if PS5WL_GPUD_SLOW_REQUEST
    virgl_submit_lock_lends = virgl_submit_lock_refusals = 0;
    virgl_submit_was_wide = widen;
    virgl_submit_claimed_shared = 0;
    for (struct virgl_ref *ref = c->virgl_shared_refs; ref; ref = ref->shared_next)
        virgl_submit_claimed_shared++;
    virgl_submit_may_lend = true;
#endif
    virgl_unlock_armed = true;
    virgl_submit_widen = widen;
    /* A claim that covers everything the stream can touch (widen) lets the whole decode run without the lock: another connection reaches that set only through the claim (it waits for
     * the owner flag), every other table the decoder reads is vrend's own and locked there (vrend 0183), and this thread's GL context is current (virgl_prebind).  Anything the claim
     * cannot name (a retained binding, a blob, an alias, a retiring resource, a backing with bindings) still decodes under the lock, as before. */
    const bool outside = widen;
    if (!widen)
        for (unsigned k = 0; k < VIRGL_NW_COUNT; k++)
            if (virgl_widen_why & (1u << k)) atomic_fetch_add_explicit(&virgl_nonwide_why[k], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(outside ? &virgl_decodes_outside : &virgl_decodes_inside, 1, memory_order_relaxed);
#ifndef PS5WL_PS5
    {   /* host tests (tests/vtest-retained-bindings.py): one byte per decoded stream, 'o' outside the lock, 'u' under it, and the connection's name when it is "retained-*" */
        const char *log = getenv("PS5WL_TEST_DECODE_LOG");
        if (log && !strncmp(c->name, "retained-", 9)) {
            FILE *f = fopen(log, "a");
            if (f) {
                fprintf(f, "%s %c\n", c->name, outside ? 'o' : 'u');
                fclose(f);
            }
        }
    }
#endif
    if (outside) {
        virgl_lock_lend();
        virgl_decode_unlocked = true;
    }
    const int rc = virgl_renderer_submit_cmd(buffer, c->virgl_ctx, ndw);
#ifdef PS5WL_PS5
    /* A lease no draw/copy/blit consumed must not outlive this command.  Closed before the lock is taken again: a thread that waits for the lock while it holds a lease gates the
     * producers' submits that another thread, holding the lock, may be waiting for. */
    vrend_renderer_venus_lease_close();
#endif
    if (outside) {
        virgl_decode_unlocked = false;
        virgl_lock_relend();
    }
    virgl_unlock_armed = false;
    virgl_submit_widen = false;
#if PS5WL_GPUD_SLOW_REQUEST
    virgl_submit_may_lend = false;
#endif
    c->virgl_submitting = false;
    virgl_release_shared(c);
    virgl_signal_native_waiters(&c->virgl_submit_waiters);
#ifdef PS5WL_GPUD_INPLACE
    virgl_decodes_inflight--;
#endif
    return rc;
}

/* A new fence may lend the registry while its stream and backing set are
 * owned. The deferred prefix still has its own visibility boundary. */
static int virgl_issue_owner_fence(struct client *c, uint64_t fence)
{
    if (!atomic_load(&c->deferred_fence) && !virgl_shared_blocker(c)
#ifdef PS5WL_GPUD_INPLACE
        && !atomic_load(&virgl_rammap_quiescing)
#endif
    ) {
#ifdef PS5WL_GPUD_INPLACE
        virgl_decodes_inflight++;
#endif
        c->virgl_submitting = true;
        (void)virgl_claim_shared(c, false);
        /* This span orders the previous submission. It does not decode
         * commands or access a backing's CPU mapping. */
        virgl_submit_widen = true;
        virgl_unlock_armed = true;
        const int rc = virgl_renderer_context_create_fence(c->virgl_ctx, 0, 0, fence);
        virgl_unlock_armed = false;
        virgl_submit_widen = false;
        c->virgl_submitting = false;
        virgl_release_shared(c);
        virgl_signal_native_waiters(&c->virgl_submit_waiters);
#ifdef PS5WL_GPUD_INPLACE
        virgl_decodes_inflight--;
#endif
        return rc;
    }
    return virgl_renderer_context_create_fence(c->virgl_ctx, 0, 0, fence);
}

/* The caller owns the connection and holds virgl_lock. Mark this context
 * unavailable to proof markers before withdrawing the renderer ID. */
static void virgl_destroy_guest_context(struct client *c)
{
    c->virgl_submitting = true;
    virgl_unlock_armed = true;
    virgl_renderer_context_destroy(c->virgl_ctx);
    while (c->virgl_shared_refs) virgl_drop_binding_ref(c->virgl_shared_refs);
    virgl_retained_clear(c);
    /* the context is gone: no thread may bind its handle again */
    if (virgl_prebound_gl == c->virgl_gl) virgl_prebound_gl = NULL;
    c->virgl_gl = NULL;
    virgl_unlock_armed = false;
    c->virgl_submitting = false;
    virgl_contexts_destroyed++;
}
/* Caller holds virgl_lock, immediately after renderer_init and before any
 * guest context. A failed cache build keeps virgl fail-closed. */
static bool virgl_cache_capsets(void)
{
    for (uint32_t id = 1; id <= 2; id++) {
        uint32_t version = 0, bytes = 0;
        virgl_renderer_get_cap_set(id, &version, &bytes);
        if (!version || bytes < sizeof(uint32_t) || bytes % sizeof(uint32_t) || bytes > 65536) {
            sync_trace("virgl capset cache id=%u invalid version=%u bytes=%u", id, version, bytes);
            return false;
        }
        uint32_t *reply = calloc(1, bytes + sizeof(uint32_t));
        if (!reply) return false;
        reply[0] = 1;
        virgl_renderer_fill_caps(id, 0, reply + 1);
        if (reply[1] != version) {
            sync_trace("virgl capset cache id=%u version=%u reported_version=%u", id, version, reply[1]);
            free(reply);
            return false;
        }
#if !PS5WL_GPUD_HOST3D
        if (id == 2) {
            union virgl_caps *caps = (void *)(reply + 1);
            caps->v2.capability_bits &= ~VIRGL_CAP_ARB_BUFFER_STORAGE;
        }
#endif
        virgl_caps[id - 1].reply = reply;
        virgl_caps[id - 1].words = 1 + bytes / sizeof(uint32_t);
        virgl_caps[id - 1].version = version;
        sync_trace("virgl capset cache id=%u version=%u bytes=%u ready", id, version, bytes);
        if (id == 2) {
            const union virgl_caps *caps = (const void *)(reply + 1);
            sync_trace("virgl GL caps renderer=%.64s glsl=%u host_check=%u buffer_storage=%u clip_halfz=%u texture_barrier=%u",
                       caps->v2.renderer, caps->v1.glsl_level, caps->v2.host_feature_check_version,
                       !!(caps->v2.capability_bits & VIRGL_CAP_ARB_BUFFER_STORAGE),
                       !!(caps->v2.capability_bits & VIRGL_CAP_CLIP_HALFZ),
                       !!(caps->v2.capability_bits & VIRGL_CAP_TEXTURE_BARRIER));
        }
    }
    return true;
}

#ifdef PS5WL_PS5
/* Each sampled backing must bring its own producer through native queue
 * submission. A second view from the same context shares this GL command's
 * short CPU admission lease; distinct producers are acquired separately. */
static _Thread_local struct {
    uint32_t id;
    struct vkr_context *context;
} venus_read_producers[MAX_CLIENTS];
static _Thread_local unsigned venus_read_producer_count;

static bool venus_lease_open(void)
{
    return venus_read_producer_count != 0;
}

static void venus_alias_gate_release(void)
{
    for (unsigned i = 0; i < venus_read_producer_count; i++)
        vkr_renderer_alias_end(venus_read_producers[i].context);
    venus_read_producer_count = 0;
}

static int virgl_venus_wait_producer(int fd, uint32_t guest_id)
{
    struct stat st;
    if (fd >= 0 ? fstat(fd, &st) != 0 : !guest_id) return -EBADF;
    if (fd < 0) st = guest_identity(guest_id);
    uint32_t owners[MAX_CLIENTS];
    unsigned count = 0;
    int rc = pthread_mutex_lock(&idle_lock);
    if (rc) return -rc;
    for (struct owned *o = *idle_bucket(st.st_dev, st.st_ino); o; o = o->indexed_next) {
        if (o->dev != st.st_dev || o->ino != st.st_ino || !o->client->ctx ||
            o->client->virgl_ctx)
            continue;
        unsigned i = 0;
        while (i < count && owners[i] != o->client->ctx) i++;
        if (i != count) continue;
        if (count == MAX_CLIENTS) { rc = -E2BIG; break; }
        owners[count++] = o->client->ctx;
    }
    pthread_mutex_unlock(&idle_lock);
    /* No owner of the guest's pages: the program has ended. The texture holds the pages, so the compositor still shows the last frame while
     * the window closes; a program that ended in the middle of a frame may show part of that one. */
    if (!count && !rc && fd >= 0) rc = -ENOENT;
    for (unsigned i = 0; i < count && !rc; i++) {
        unsigned j = 0;
        while (j < venus_read_producer_count &&
               venus_read_producers[j].id != owners[i]) j++;
        if (j != venus_read_producer_count) continue;
        if (venus_read_producer_count == MAX_CLIENTS) { rc = -E2BIG; break; }
        struct vkr_context *context = NULL;
        rc = vkr_renderer_alias_begin(owners[i], &context);
        if (rc == -ENOENT && fd < 0) {     /* it is ending right now: as above */
            rc = 0;
            continue;
        }
        if (!rc)
            venus_read_producers[venus_read_producer_count++] =
                (typeof(venus_read_producers[0])){owners[i], context};
    }
    if (rc) {
        static atomic_uint errors;
        unsigned seen = atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
        if (seen < 32 || (seen & 1023u) == 1023u)
            ps5log("gpud Venus producer admission failed owner_last=%u fd=%d owners=%u rc=%d repeats=%u",
                   count ? owners[count - 1] : 0, fd, count, rc, seen + 1);
        venus_alias_gate_release();
    }
    return rc;
}
#endif

static bool virgl_initialize(void)
{
    enum virgl_init_phase phase = atomic_load_explicit(&virgl_init_phase, memory_order_acquire);
    if (phase != VIRGL_UNINITIALIZED)
        return phase == VIRGL_AVAILABLE;
    unsigned char stack_mark;
    sync_trace("virgl init enter thread=%p stack=%p",
               (void *)(uintptr_t)pthread_self(), (void *)&stack_mark);
    virgl_registry_lock();
    phase = atomic_load_explicit(&virgl_init_phase, memory_order_relaxed);
    if (phase == VIRGL_UNINITIALIZED) {
        bool virgl_ready = false;
        virgl_resources = util_hash_table_create(virgl_id_hash, virgl_id_equal, virgl_weak_destroy);
        if (virgl_resources) {
#ifdef PS5WL_PS5
            void *gl_probe = dlsym(RTLD_DEFAULT, "dri_query_renderer_string");
            ps5log("native GL execute pre-renderer begin entry=%p thread=%p",
                   gl_probe, (void *)(uintptr_t)pthread_self());
            if (gl_probe) {
                int (*query_renderer_string)(void *, int, const char **) = gl_probe;
                int gl_result = query_renderer_string(NULL, -1, NULL);
                ps5log("native GL execute pre-renderer end rc=%d expected=-1", gl_result);
            } else {
                const char *gl_error = dlerror();
                ps5log("native GL execute pre-renderer unavailable: %s",
                       gl_error ? gl_error : "(no loader error)");
            }
#endif
            sync_trace("virgl renderer_init begin thread=%p stack=%p",
                       (void *)(uintptr_t)pthread_self(), (void *)&stack_mark);
            virgl_set_log_callback(gpud_virgl_log, NULL, NULL);
            /* the Zink device behind vrend allocates from the arena over the guest's pool chunks (ps5wl_arena_device) */
            gpud_guest_device_scope(true);
            int rc = virgl_renderer_init(&virgl_resources,
                                         VIRGL_RENDERER_USE_EGL | VIRGL_RENDERER_USE_SURFACELESS |
                                         VIRGL_RENDERER_THREAD_SYNC,
                                         &virgl_callbacks);
            gpud_guest_device_scope(false);
            if (!rc) {
                int poll_fd = virgl_renderer_get_poll_fd();
                virgl_ready = poll_fd >= 0 && virgl_cache_capsets();
                if (!virgl_ready) virgl_renderer_cleanup(&virgl_resources);
                else {
#ifdef PS5WL_PS5
                    vrend_renderer_set_venus_wait(virgl_venus_wait_producer);
                    vrend_renderer_set_venus_release(venus_alias_gate_release);
#endif
#if PS5WL_GPUD_SLOW_REQUEST && defined(PS5WL_PS5)
                    zink_cache_profile = dlsym(RTLD_DEFAULT, "zink_ps5_cache_profile");
                    radv_cache_profile = dlsym(RTLD_DEFAULT, "radv_ps5_cache_profile");
                    if (zink_cache_profile) {
                        uint64_t snapshot[6];
                        zink_cache_profile(snapshot);
                        ps5log("gpud native Zink disk cache screen_ready=%u optimal_keys=%u gpl=%u shader_object=%u",
                               !!(snapshot[5] & 1), !!(snapshot[5] & 2),
                               !!(snapshot[5] & 4), !!(snapshot[5] & 8));
                    } else {
                        ps5log("gpud native Zink disk cache profile unavailable");
                    }
                    if (!radv_cache_profile)
                        ps5log("gpud native RADV disk cache profile unavailable");
#endif
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
                    radv_profile_submit = dlsym(RTLD_DEFAULT, "ps5wl_radv_pipeline_profile");
                    if (!radv_profile_submit)
                        ps5log("gpud radv-pipeline profiling unavailable: RADV lacks ps5wl_radv_pipeline_profile");
                    zink_profile_submit = dlsym(RTLD_DEFAULT, "ps5wl_zink_submit_trace");
                    if (!zink_profile_submit)
                        ps5log("gpud submit-trace: Zink spans unavailable; libgallium lacks ps5wl_zink_submit_trace");
#endif
#ifdef PS5WL_GPU_TIMELINE
                    void (*trace_vk)(uint64_t (*)(void), void (*)(uint64_t, const char *)) =
                        dlsym(RTLD_DEFAULT, "ps5wl_zink_api_timeline");
                    if (trace_vk)
                        trace_vk(ps5wl_gpu_timeline_begin, ps5wl_gpu_timeline_vk_end);
                    else
                        ps5log("gpu timeline: missing Zink Vulkan API trace hook");
#endif
#if PS5WL_GPUD_SLOW_REQUEST
                    virgl_renderer_submit_stats_enable(PS5WL_GPUD_DRAW_SECTIONS ? 2 : 1);   /* what a long SUBMIT_CMD2 spent its time on (slow_submit_detail); 2: + per-section draw split */
#endif
                    virgl_renderer_set_blocking_hooks(virgl_blocking_release, virgl_blocking_reacquire, NULL);
                    virgl_renderer_set_exclusive_native_hook(virgl_allow_reserved_native);
                    /* The console's driver shows finished work only at certain points; the thread that looks at the guests' OpenGL fences asks for one (Mesa 0225). */
                    virgl_renderer_set_unready_hook((void (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_await"));
#if PS5WL_GPUD_LOG_FWD
                    /* what the live GPU clock does (counter bits, GL_TIMESTAMP, glQueryCounter) */
                    struct gpud_ts_result ts_probe;
                    virgl_renderer_force_ctx_0();
                    gpud_timestamp_probe(&ts_probe);
                    ps5log("%s", ts_probe.text);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD_SCANOUT_REG)
                    scanout_mesa_release = dlsym(RTLD_DEFAULT, "ps5wl_mesa_scanout_release");
#endif
                    vrend_winsys_make_context_current(NULL);
                    atomic_store(&virgl_poll_fd, poll_fd);
                }
            }
            if (!virgl_ready) {
                util_hash_table_destroy(virgl_resources);
                for (unsigned i = 0; i < 2; i++) {
                    free(virgl_caps[i].reply);
                    virgl_caps[i].reply = NULL;
                    virgl_caps[i].words = virgl_caps[i].version = 0;
                }
                virgl_resources = NULL;
            }
            sync_trace("virgl init rc=%d poll_fd=%d ready=%u", rc, atomic_load(&virgl_poll_fd), virgl_ready);
        }
        phase = virgl_ready ? VIRGL_AVAILABLE : VIRGL_UNAVAILABLE;
        atomic_store_explicit(&virgl_init_phase, phase, memory_order_release);
    }
    virgl_registry_unlock();
    return phase == VIRGL_AVAILABLE;
}

#ifdef PS5WL_GPUD_INPLACE
/* Unlink a tokened in-place resource from the registry and release its run table. */
static void virgl_inplace_unlink(struct gpud_virgl_resource *resource)
{
    if (resource->inplace_prev)
        resource->inplace_prev->inplace_next = resource->inplace_next;
    else
        virgl_inplace_head = resource->inplace_next;
    if (resource->inplace_next)
        resource->inplace_next->inplace_prev = resource->inplace_prev;
    virgl_backing_bytes -= resource->inplace_bytes;
    free(resource->inplace_iovs);
    resource->inplace_iovs = NULL;
    resource->inplace_token = NULL;
    resource->inplace_bytes = 0;
    resource->inplace_next = resource->inplace_prev = NULL;
    resource->backing_attached = resource->inplace_linked = false;
}
#endif

/* GPU retirement proof for the release of guest windows (Main's rule: no time-based forced revoke).  HALT quiesce: released only after the GPU work that may reference the pages is proven
 * retired (0).  A client's UNREF / exit: refused only after the device is lost (see gpud_release_allowed).
 * The RADV PS5 winsys exports `int ps5wl_radv_gpu_retire_state(void)` (Mesa patch 0026): 0 every submission retired (completed == submitted) or no winsys, 1 work in flight,
 * -1 device lost (sticky).  Called from the watchdog thread and the request workers: it must not wait and takes no lock a submit holds.  gpud latches -1 itself too: once lost, never released.
 * A winsys without the symbol cannot prove anything: UNKNOWN, and the release proceeds exactly as before. */
#ifdef PS5WL_GPUD_INPLACE
enum { GPUD_RETIRE_RETIRED = 0, GPUD_RETIRE_BUSY = 1, GPUD_RETIRE_LOST = -1, GPUD_RETIRE_UNKNOWN = 2 };
static atomic_int virgl_orphans;       /* quarantined resources whose window release was refused (virgl_drop_ref); only counted/logged by virgl_orphan_reap_tick */
static int gpud_gpu_retire_state(void)
{
    static int (*fn)(void);
    static unsigned (*gen_fn)(void);
    static unsigned latched_gen;
    static bool looked;
    static atomic_bool lost_latched;
    int s;
    if (atomic_load(&lost_latched)) {
        /* Mesa 0142: a recovered queue (a new generation) proved with its probe that nothing of the lost one still runs: the latch goes and the winsys is asked again. A winsys without the
         * export never recovers: latched for good, as before. */
        if (gen_fn == NULL || gen_fn() == latched_gen) return GPUD_RETIRE_LOST;
        atomic_store(&lost_latched, false);
    }
    if (!looked) {
        fn = (int (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_gpu_retire_state");
        gen_fn = (unsigned (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_radv_queue_generation");
        looked = true;
    }
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
    /* host test: no winsys here; the harness states the GPU's condition in a file (one integer), re-read at every call */
    if (!fn && getenv("GPUD_TEST_GPU_RETIRE_FILE")) {
        if (getenv("GPUD_TEST_NO_RETIRE_GATE")) return GPUD_RETIRE_UNKNOWN;      /* test-only mutant: the pre-gate behaviour */
        FILE *f = fopen(getenv("GPUD_TEST_GPU_RETIRE_FILE"), "r");
        s = GPUD_RETIRE_UNKNOWN;
        if (f) {
            int v;
            if (fscanf(f, "%d", &v) == 1) s = v;
            fclose(f);
        }
        if (s == GPUD_RETIRE_LOST) { latched_gen = gen_fn ? gen_fn() : 0; atomic_store(&lost_latched, true); }
        return s;
    }
#endif
    if (!fn) return GPUD_RETIRE_UNKNOWN;
    s = fn();
    if (s == GPUD_RETIRE_LOST) { latched_gen = gen_fn ? gen_fn() : 0; atomic_store(&lost_latched, true); }
    return s == GPUD_RETIRE_RETIRED || s == GPUD_RETIRE_BUSY || s == GPUD_RETIRE_LOST ? s : GPUD_RETIRE_BUSY;   /* an answer outside the contract proves nothing: not retired */
}
/* May a guest window be released by a client's UNREF / exit?  Refused only once the device is lost: the GPU may still write those pages and the lost device's waits were skipped
 * (Main's decision: in flight (1) releases as today, UNREF runs constantly during rendering and vrend's iovs are CPU-copied; the HALT quiesce keeps the full gate, 0 required). */
static bool gpud_release_allowed(void)
{
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
    if (getenv("GPUD_TEST_NO_RELEASE_GATE")) return true;      /* test-only mutant: no gate on the per-resource release (the pre-fix behaviour) */
#endif
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
    if (getenv("GPUD_TEST_GATE_BUSY") && gpud_gpu_retire_state() == GPUD_RETIRE_BUSY) return false;   /* test-only mutant: the rejected policy (in flight defers every release) */
#endif
    return gpud_gpu_retire_state() != GPUD_RETIRE_LOST;
}

/* virgl_lock owns the published iov/list state, not the provider call.
 * The connection lease keeps the attachment alive while the provider
 * exclusively owns this resource's run array or token. */
static void virgl_rammap_leave_renderer(struct gpud_virgl_resource *res)
{
    assert(!res->backing_busy);
    res->backing_busy = true;
    virgl_rammap_inflight++;
    virgl_end();
}

static void virgl_rammap_reenter_renderer(struct gpud_virgl_resource *res)
{
    virgl_begin();
    virgl_rammap_inflight--;
    res->backing_busy = false;
    virgl_signal_native_waiters(&res->access_waiters);
}
#endif
static int virgl_detach_backing(struct gpud_virgl_resource *resource, bool provider_lane)
{
    (void)provider_lane;
    if (resource->backing_busy) return EBUSY;
    if (!resource->backing_attached) return 0;
#ifdef PS5WL_GPUD_INPLACE
    if (resource->inplace_token) {
        if (resource->inplace_renderer_attached) {
            virgl_renderer_resource_detach_iov(resource->id, NULL, NULL);
            resource->inplace_renderer_attached = false;
        }
        if (!gpud_release_allowed()) {          /* the renderer's iov is detached (CPU-side bookkeeping); the window itself stays mapped */
            ps5log("gpud virgl RAMMAP release of id=%u refused: the GPU device is lost; window retained (quarantined)", resource->id);
            return EBUSY;
        }
        void *token = resource->inplace_token;
        if (provider_lane) virgl_rammap_leave_renderer(resource);
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
        if (provider_lane) {
            const char *gate = getenv("GPUD_HOST_TEST_VIRGL_UNMAP_GATE");
            if (gate) {
                struct pollfd p = {.fd = atoi(gate), .events = POLLIN};
                gpud_note("synthetic VirGL RAMMAP UNMAP held");
                while (poll(&p, 1, -1) < 0 && errno == EINTR) {}
            }
        }
#endif
        int rc = virgl_rammap_ops.detach(virgl_rammap_opaque, token);
        if (provider_lane) virgl_rammap_reenter_renderer(resource);
        if (rc) {
            ps5log("gpud virgl RAMMAP UNMAP failed id=%u rc=%d; mapping and guest pin retained",
                   resource->id, rc);
            return rc < 0 ? -rc : rc;
        }
        virgl_inplace_unlink(resource);
        return 0;
    }
#ifdef PS5WL_PS5
    /* The PS5 route must never free or copy a backing lacking its RAMMAP
     * token. Preserve the resource and guest-page ownership on corruption. */
    return EIO;
#endif
#endif
#ifndef PS5WL_PS5
    virgl_renderer_resource_detach_iov(resource->id, NULL, NULL);
    munmap(resource->staging.iov_base, resource->staging.iov_len);
    virgl_backing_bytes -= resource->staging.iov_len;
    resource->staging = (struct iovec){0};
    resource->backing_attached = false;
    return 0;
#endif
}

#ifdef PS5WL_GPUD_QUIESCE
/* Windows a client's UNREF / exit could not release stay quarantined for ever once the device is lost (the only per-resource refusal; a RAMMAP UNMAP failure also quarantines, and
 * is retried by the HALT quiesce tick as before).  Called from the watchdog tick: a log-only line every 30th tick while the device is lost, with the count of quarantined resources.
 * Nothing is released here, ever: no time-based forced revoke. */
static void virgl_orphan_reap_tick(void)
{
    static unsigned logged;
    const int orphans = atomic_load(&virgl_orphans);
    if (orphans == 0 || gpud_gpu_retire_state() != GPUD_RETIRE_LOST) return;
    if (logged++ % 30 == 0)
        ps5log("gpud virgl RAMMAP: %d quarantined window(s) retained: device lost, never released", orphans);
}

/* After the core released guest RAM the window is already revoked: detach the
 * renderer iov and drop the RAMMAP token WITHOUT any ctl call (the adapter's
 * forget releases the token), then unlink exactly as virgl_detach_backing.
 * Returns 0, or EIO for a backing that has no RAMMAP token (kept, never freed). */
static int virgl_forget_backing(struct gpud_virgl_resource *resource)
{
    if (!resource->backing_attached) return 0;
    if (!resource->inplace_token) return EIO;
    if (resource->inplace_renderer_attached) {
        virgl_renderer_resource_detach_iov(resource->id, NULL, NULL);
        resource->inplace_renderer_attached = false;
    }
    virgl_rammap_ops.forget(virgl_rammap_opaque, resource->inplace_token);
    virgl_inplace_unlink(resource);
    return 0;
}
#endif

#if PS5WL_GPUD_HOST3D
static void virgl_release_pinned(void *ptr, uint64_t size)
{
    munmap(ptr, size);
    pthread_mutex_lock(&virgl_blob_lock);
    virgl_blob_bytes -= size;
    pthread_mutex_unlock(&virgl_blob_lock);
}
#endif

static struct virgl_ref *virgl_owned_ref(struct client *c, uint32_t id)
{
    return c->virgl_owned ? util_hash_table_get(c->virgl_owned, virgl_key(id)) : NULL;
}
static struct gpud_virgl_resource *virgl_owned(struct client *c, uint32_t id)
{
    struct virgl_ref *ref = virgl_owned_ref(c, id);
    return ref ? ref->resource : NULL;
}
#ifdef PS5WL_GPUD_INPLACE
/* Called with virgl_lock. Partial chunks consume only bounded metadata, not
 * guest pages; the final chunk atomically maps every run and attaches vrend. */
static void virgl_inplace_discard_partial(struct gpud_virgl_resource *res)
{
    if (!res->inplace_runs) return;
    virgl_inplace_partial_bytes -=
        (size_t)res->inplace_total * sizeof(*res->inplace_runs);
    free(res->inplace_runs);
    res->inplace_runs = NULL;
    res->inplace_total = res->inplace_received = res->inplace_owner = 0;
    if (!res->inplace_token) res->inplace_bytes = 0;
}

static void virgl_inplace_link(struct gpud_virgl_resource *res)
{
    res->inplace_prev = NULL;
    res->inplace_next = virgl_inplace_head;
    if (virgl_inplace_head) virgl_inplace_head->inplace_prev = res;
    virgl_inplace_head = res;
    res->inplace_linked = true;
}

static uint32_t virgl_attach_runs(struct client *c, const uint32_t *p, unsigned n)
{
    if (!c->virgl_ctx || !atomic_load_explicit(&virgl_rammap_ready, memory_order_acquire) ||
        atomic_load(&virgl_rammap_quiescing)) return ENODEV;
    struct ps5wl_attach_runs_req rq;
    if (!ps5wl_attach_runs_decode(p, n, VIRGL_INPLACE_MAX_RUNS, &rq)) return EINVAL;
#if PS5WL_GPUD_RES_TRACE
    const uint64_t attach_t0 = gpud_res_trace_now_us();
#endif
    virgl_begin();
    struct gpud_virgl_resource *res = virgl_owned(c, rq.id);
    virgl_wait_shared_use(res, VIRGL_CTX0);
    if (atomic_load(&virgl_rammap_quiescing) ||
        (res && (res->backing_busy || res->retiring ||
                 (res->inplace_owner && res->inplace_owner != c->virgl_ctx)))) {
        virgl_end();
        return EBUSY;
    }
    uint32_t rc = 0;
    if (!res) rc = ENOENT;
    else if (res->venus_import || res->blob_size ||
             res->backing_attached || res->inplace_token) rc = EINVAL;
    else if (res->inplace_received != rq.start) rc = EINVAL;
    else if (!rq.start) {
        size_t bytes = (size_t)rq.total * sizeof(*res->inplace_runs);
        virgl_inplace_discard_partial(res);
        if (bytes > VIRGL_INPLACE_PARTIAL_MAX - virgl_inplace_partial_bytes)
            rc = ENOMEM;
        else {
            res->inplace_runs = calloc(rq.total, sizeof(*res->inplace_runs));
            if (!res->inplace_runs) rc = ENOMEM;
            else {
                res->inplace_total = rq.total;
                res->inplace_owner = c->virgl_ctx;
                virgl_inplace_partial_bytes += bytes;
            }
        }
    } else if (!res->inplace_runs || res->inplace_total != rq.total) rc = EINVAL;
    if (!rc) {
        for (unsigned i = 0; i < rq.count; ++i) {
            uint64_t offset = u64(rq.runs + i * 3u);
            uint64_t length = rq.runs[2 + i * 3u];
            if (!length || length > VIRGL_BACKING_RESOURCE_MAX ||
                offset > virgl_rammap_guest_bytes ||
                length > virgl_rammap_guest_bytes - offset ||
                res->inplace_bytes > VIRGL_BACKING_RESOURCE_MAX - length) {
                rc = EINVAL;
                break;
            }
            res->inplace_runs[rq.start + i] =
                (struct ps5wl_gpud_rammap_run){.offset = offset, .length = length};
            res->inplace_bytes += length;
        }
    }
    if (!rc) res->inplace_received += rq.count;
    if (!rc && res->inplace_received == res->inplace_total &&
        res->inplace_total > (res->inplace_bytes + 4095u) / 4096u &&
        res->inplace_total > 2u)
        rc = E2BIG; /* resource-sized bound, with two tiny split iovs allowed */
    if (!rc && res->inplace_received == res->inplace_total) {
        void **addresses = calloc(res->inplace_total, sizeof(*addresses));
        struct iovec *iov = calloc(res->inplace_total, sizeof(*iov));
        if (!addresses || !iov) rc = ENOMEM;
        else {
            void *token = NULL;
            virgl_rammap_leave_renderer(res);
            int status = virgl_rammap_ops.attach(virgl_rammap_opaque, res->inplace_runs,
                                                 res->inplace_total, addresses, &token);
            virgl_rammap_reenter_renderer(res);
            rc = status < 0 ? (uint32_t)-status : (uint32_t)status;
            if (!rc && !token) rc = EPROTO;
            if (!rc) {
                for (unsigned i = 0; i < res->inplace_total; ++i)
                    iov[i] = (struct iovec){.iov_base = addresses[i],
                                           .iov_len = res->inplace_runs[i].length};
                res->inplace_token = token;
                res->inplace_iovs = iov;
                res->backing_attached = true;
                virgl_backing_bytes += res->inplace_bytes;
                virgl_inplace_link(res);
                status = virgl_renderer_resource_attach_iov(res->id, iov,
                                                           res->inplace_total);
                if (status) {
                    rc = status < 0 ? (uint32_t)-status : (uint32_t)status;
                    int unmap_rc = virgl_detach_backing(res, true);
                    iov = NULL; /* detach either freed or retained this iov */
                    if (unmap_rc) rc = (uint32_t)unmap_rc;
                } else {
                    res->inplace_renderer_attached = true;
                    iov = NULL; /* resource owns its iovs until every UNMAP succeeds */
                }
            } else if (token) {
                /* An unexpectedly partial callback still owns guest pages:
                 * retain and pin it rather than silently losing the token. */
                res->inplace_token = token;
                res->inplace_iovs = iov;
                res->backing_attached = true;
                virgl_backing_bytes += res->inplace_bytes;
                virgl_inplace_link(res);
                iov = NULL;
                rc = EIO;
            }
        }
        free(addresses);
        free(iov);
    }
    if (res && (rc || res->inplace_received == res->inplace_total))
        virgl_inplace_discard_partial(res);
    if (rc && c->virgl_retire_enabled && res && res->inplace_token)
        rc = 4095; /* possible RAMMAP alias: require BACKING proof before returning a failed attach */
#if PS5WL_GPUD_RES_TRACE
    if (!rc && res && rq.start + rq.count == rq.total)
        RES_TRACE_W(c, res->watch, GPUD_RES_ATTACH, "attach id=%u serial=%llu runs=%u bytes=%llu us=%llu", rq.id, (unsigned long long)res->serial, rq.total, (unsigned long long)res->inplace_bytes,
                  (unsigned long long)(gpud_res_trace_now_us() - attach_t0));
#endif
    virgl_end();
    if (rc)
        ps5log("gpud virgl RAMMAP attach refusal ctx=%u id=%u total=%u start=%u count=%u status=%u",
               c->virgl_ctx, rq.id, rq.total, rq.start, rq.count, rc);
    return rc;
}
#endif
/* Last attachment and backing teardown are complete. Keep the public ID
 * reserved until this reference has left the renderer; a live binding
 * can independently keep its own native storage. */
static void virgl_release_native_storage(struct client *c, struct gpud_virgl_resource *resource,
                                         bool backing_released, bool private_idle)
{
    struct virgl_renderer_detached_resource *native = NULL;
    /* A helper's glFinish cannot prove completion on a different context.
     * A pinned blob may use it only after its sole owner has a native idle
     * proof and the wrapper owns the final pipe reference. */
    if (backing_released && !resource->unproved_writer &&
        (!resource->blob_size || (private_idle &&
         !virgl_renderer_resource_may_have_bindings(resource->id))))
        native = virgl_renderer_take_detached_resource(resource->id);
    if (!native) {
        virgl_renderer_resource_unref(resource->id);
        return;
    }
    resource->retiring = true;
    struct client **access = virgl_access_owner(resource);
    *access = c; /* aliases reserve the file, not just the departing ID */
    virgl_end();
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
    if (!strcmp(c->name, "slow-native-resource-release")) {
        const struct timespec delay = {.tv_sec = 2};
        gpud_note("synthetic VirGL detached native storage held");
        nanosleep(&delay, NULL);
    } else if (!strcmp(c->name, "slow-native-venus-release")) {
        const struct timespec delay = {.tv_sec = 2};
        gpud_note("synthetic VirGL imported texture release held");
        nanosleep(&delay, NULL);
    } else if (resource->blob_size && !strcmp(c->name, "slow-native-pinned-release")) {
        const struct timespec delay = {.tv_sec = 2};
        gpud_note("synthetic VirGL pinned buffer release held");
        nanosleep(&delay, NULL);
    }
#else
    (void)c;
#endif
    const bool released = virgl_renderer_release_detached_resource(native);
    virgl_begin();
    if (!released)
        virgl_renderer_destroy_detached_resource(native); /* the helper could not bind; ctx0 is current */
    *access = NULL;
    virgl_signal_native_waiters(virgl_access_waiters(resource));
}

/* Lists the pages of guest storage about to be let go (virgl_released).  False: no memory. */
static bool virgl_list_released(uint32_t id, struct gpud_guest_map *map)
{
    struct virgl_released_pages *pages = calloc(1, sizeof(*pages));
    if (!pages) return false;
    pages->map = map;
    pages->id = id;
    pages->trim_at = now_ms() + VIRGL_TRIM_FIRST_MS;
    gpud_guest_map_observe(map);
    pthread_mutex_lock(&virgl_released_lock);
    pages->next = virgl_released;
    virgl_released = pages;
    pthread_mutex_unlock(&virgl_released_lock);
    return true;
}

/* A resource's guest storage after its last reference left the renderer: unmapped at once when the GPU work that could use it is proven
 * done (native_idle), parked otherwise.  EIO: the pages could not be unmapped. */
static int virgl_release_storage(struct gpud_virgl_resource *resource, bool native_idle)
{
    struct gpud_guest_map *map = resource->storage;
    resource->storage = NULL;
    if (!map) return 0;
    if (native_idle) {
        /* the driver's import can outlive the reference (a Venus blob's pages have a proof of their own) */
        if (!resource->storage_listed && !resource->venus_guest && !virgl_list_released(resource->id, map))
            atomic_store(&virgl_storage_unlisted, true);
        return gpud_guest_map_drop(map);
    }
    struct virgl_parked_storage *parked = malloc(sizeof(*parked));
    if (!parked) {                  /* nothing may unmap it now: the pages stay mapped for the rest of the process */
        atomic_store(&virgl_storage_unlisted, true);
        return EIO;
    }
    parked->id = resource->id;
    parked->map = map;
    pthread_mutex_lock(&virgl_parked_lock);
    parked->next = virgl_parked;
    virgl_parked = parked;
    pthread_mutex_unlock(&virgl_parked_lock);
    return 0;
}

/* Returns virgl_release_storage's result when this was the last reference, else 0. */
static int virgl_drop_ref(struct client *c, struct virgl_ref *ref,
                          bool core_unmapped, bool closing, bool native_idle)
{
    struct gpud_virgl_resource *resource = ref->resource;
    int storage_rc = 0;
    virgl_wait_shared_use(resource, VIRGL_CTX0);
    bool retain = false;
    if (ref->shared_link) {
        if (!closing && ref->may_have_bindings &&
            virgl_renderer_resource_may_have_bindings(resource->id)) {
            retain = virgl_watch_binding(resource);
            if (!retain) {
                /* Keep unresolved classes on the old narrow path. */
                const unsigned cls = (resource->external_alias && !resource->venus_import) ? 0 : resource->blob_size ? 1 :
                                     (resource->backing_attached || resource->backing_busy) ? 2 : 3;
                atomic_fetch_add_explicit(&virgl_retain_marks[cls], 1, memory_order_relaxed);
                struct virgl_retained_node *node = c->virgl_retained_n < VIRGL_RETAINED_MAX ? malloc(sizeof(*node)) : NULL;
                if (node) {
                    node->id = resource->id;
                    node->serial = resource->serial;
                    node->cls = cls;
                    node->next = c->virgl_retained;
                    c->virgl_retained = node;
                    c->virgl_retained_n++;
                } else {
                    c->virgl_retained_overflow = true;
                    atomic_fetch_add_explicit(&virgl_retain_overflows, 1, memory_order_relaxed);
                }
                resource->retained_bindings = true;
            }
        }
        if (!retain) virgl_unlink_shared_ref(ref);
    }
    const bool private_idle = native_idle && resource->private_owner == c;
    if (resource->private_owner == c) resource->private_owner = NULL;
    pthread_mutex_lock(&virgl_blob_lock);
    if (ref->prev) ref->prev->next = ref->next;
    else c->virgl_refs = ref->next;
    if (ref->next) ref->next->prev = ref->prev;
    bool last = !--resource->references;
    pthread_mutex_unlock(&virgl_blob_lock);
#if PS5WL_GPUD_LOG_FWD
    {
        struct drop_rec *d = &drop_ring[drop_ring_n++ % 512];
        d->id = resource->id; d->ctx = c->virgl_ctx; d->ms = now_ms(); d->last = last; d->core_unmapped = core_unmapped;
        snprintf(d->name, sizeof(d->name), "%s", c->name);
    }
#endif
    util_hash_table_remove(c->virgl_owned, virgl_key(resource->id));
    virgl_renderer_ctx_detach_resource(c->virgl_ctx, resource->id);
    c->resources--;
    if (retain) virgl_retain_binding_ref(c, ref);
    else free(ref);
#ifdef PS5WL_GPUD_INPLACE
    if (last || resource->inplace_owner == c->virgl_ctx)
        virgl_inplace_discard_partial(resource);
#endif
    if (last) {
#if PS5WL_GPUD_RES_TRACE
        RES_TRACE_W(c, resource->watch, GPUD_RES_UNREF, "unref id=%u serial=%llu fmt=%u %ux%ux%u age_ms=%llu backing_bytes=%llu", resource->id, (unsigned long long)resource->serial, resource->format, resource->width,
                  resource->height, resource->depth, (unsigned long long)(resource->created_ms ? now_ms() - resource->created_ms : 0), RES_INPLACE_BYTES(resource));
        if (resource->watch) {
            resource->watch = false;
            res_watch_remove(resource->id);
        }
#endif
#ifdef PS5WL_GPUD_SCANOUT_REG
        scanout_forget_resource(resource->serial);
#endif
        int backing_rc;
#ifdef PS5WL_GPUD_INPLACE
        if (resource->unproved_writer && resource->inplace_token)
            backing_rc = EBUSY;        /* HALT can retry after its independent GPU-idle proof */
        else
#endif
        backing_rc = virgl_detach_backing(resource, c->virgl_retire_enabled);
        virgl_release_native_storage(c, resource, backing_rc == 0, private_idle);
        storage_rc = virgl_release_storage(resource, native_idle);
#if PS5WL_GPUD_RES_CENSUS
        if (resource->guest_res_counted) guest_res_account(resource, false);
#endif
#ifdef PS5WL_GPUD_INPLACE
        if (backing_rc) {
            /* Core's peer-EOF/UNREF pin prevents reusing the donated pages.
             * Keep the resource reachable until a later unmap or HALT. */
            resource->retiring = true;  /* reserve the renderer ID while its old native mapping is pinned */
            resource->inplace_orphaned = true;
            atomic_fetch_add(&virgl_orphans, 1);
            ps5log("gpud virgl RAMMAP quarantine id=%u rc=%d", resource->id, backing_rc);
        } else
#endif
        {
            util_hash_table_remove(virgl_resources, virgl_key(resource->id));
            resource->retiring = resource->unproved_writer;
            virgl_generation_put(resource);
        }
    }
    return storage_rc;
}
#ifdef PS5WL_GPUD_QUIESCE

/* A failed QUERY is not a lifetime assertion. In particular an older core
 * returned ENXIO on DEAD before revoking its exports. Only an accepted DONE
 * proves that zero mappings remain in our armed pmap. */
static bool virgl_rammap_core_released(void)
{
    static bool announced;
    if (virgl_registry_trylock()) return false;
    if (virgl_rammap_inflight || virgl_decodes_inflight) {
        virgl_registry_unlock();
        return false;
    }
    const int rc = virgl_rammap_ops.done(virgl_rammap_opaque);
    if (rc != 0) {
        static bool refused;

        virgl_registry_unlock();
        if (!refused)
            ps5log("gpud virgl RAMMAP QUERY ENXIO: DONE refused rc=%d; retaining guest windows", rc);
        refused = true;
        return false;
    }
    unsigned windows = 0;
    for (struct gpud_virgl_resource *res = virgl_inplace_head; res; res = res->inplace_next) windows++;
    if (!announced) {
        announced = true;
        ps5log("gpud virgl RAMMAP DONE confirmed zero exports after QUERY ENXIO: forgetting %u windows", windows);
    }
    if (atomic_load(&virgl_init_phase) == VIRGL_AVAILABLE) virgl_renderer_force_ctx_0();
    unsigned retained = 0;
    for (struct gpud_virgl_resource *res = virgl_inplace_head; res;) {
        struct gpud_virgl_resource *next = res->inplace_next;
        if (virgl_forget_backing(res)) retained++;
        else if (res->inplace_orphaned) {
            atomic_fetch_sub(&virgl_orphans, 1);
            util_hash_table_remove(virgl_resources, virgl_key(res->id));
            virgl_generation_put(res);
        }
        res = next;
    }
    if (atomic_load(&virgl_init_phase) == VIRGL_AVAILABLE) virgl_unbind_current();
    virgl_registry_unlock();
    if (retained) {
        ps5log("gpud virgl RAMMAP core release: %u windows have no RAMMAP token; retrying", retained);
        return false;
    }
    virgl_rammap_ops.released(virgl_rammap_opaque);
    ps5log("gpud virgl RAMMAP quiesce complete after core release (windows forgotten=%u live=%u DONE rc=0)",
           windows, virgl_rammap_ops.live(virgl_rammap_opaque));
    return true;
}

/* A PS5 HALT waits for zero gpud-owned guest windows. This is deliberately
 * run on gpud's sleeping watchdog, not on Wayland's compositor main thread.
 * trylock ensures long Zink submits can make HALT fail safely, not freeze
 * shutdown or cause the core to unmap donor RAM still visible to gpud. */
static void virgl_rammap_quiesce_tick(void)
{
    static bool released_complete;
    if (!atomic_load_explicit(&virgl_rammap_ready, memory_order_acquire)) return;
    if (released_complete) return;
    virgl_orphan_reap_tick();       /* log-only: windows a client's UNREF/exit had to retain because the device is lost */
    unsigned state = 0;
    int rc = virgl_rammap_ops.query(virgl_rammap_opaque, &state);
    if (rc) {
        static bool query_failed;
        atomic_store(&virgl_rammap_quiescing, true);
        const bool released = rc == -ENXIO && virgl_rammap_ops.forget && virgl_rammap_ops.released
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
                              && !getenv("GPUD_TEST_NO_FORGET_OPS") /* test-only: behave as a caller whose ops lack forget/released (= the pre-fix retain-and-return) */
#endif
            ;
        if (released) {
            if (virgl_rammap_core_released()) released_complete = true;
            return;
        }
        if (!query_failed)
            ps5log("gpud virgl RAMMAP quiesce QUERY failed rc=%d; retaining guest windows", rc);
        query_failed = true;
        return;
    }
    if (!(state & 2u) || (state & 4u)) return; /* REQUESTED, not DONE */
    static uint64_t requested_ms;
    static bool fail_reported;
    if (!atomic_exchange(&virgl_rammap_quiescing, true)) {
        requested_ms = now_ms();
        fail_reported = false;
        ps5log("gpud virgl RAMMAP HALT quiesce requested");
    }
    const int retire = gpud_gpu_retire_state();
    /* The windows alias guest pages the GPU may still read or write: they are released only once the winsys proves every submission retired (completed == submitted), and never
     * once it latched device-lost (a lost GPU can never be proven idle; the A3 hang held virgl_lock 15 minutes).  No time-based release. */
    {
        static bool busy_logged;
        static uint64_t busy_log_ms;
        if (retire == GPUD_RETIRE_LOST || retire == GPUD_RETIRE_BUSY) {
            const uint64_t t = now_ms();
            if (retire == GPUD_RETIRE_LOST ? !busy_logged : (!busy_logged || t - busy_log_ms >= 10000)) {
                ps5log(retire == GPUD_RETIRE_LOST
                           ? "gpud virgl RAMMAP HALT quiesce: GPU device lost is latched; guest windows are retained, never released"
                           : "gpud virgl RAMMAP HALT quiesce: GPU work still in flight (completed < submitted); guest windows retained until it retires");
                busy_logged = true;
                busy_log_ms = t;
            }
            if (!fail_reported && requested_ms && t - requested_ms >= 3500) {
                (void)virgl_rammap_ops.fail(virgl_rammap_opaque);          /* the barrier shows the failure; the core re-requests */
                fail_reported = true;
            }
            return;
        }
        if (retire == GPUD_RETIRE_UNKNOWN) {
            static bool unknown_logged;
            if (!unknown_logged) {
                unknown_logged = true;
                ps5log("gpud virgl RAMMAP HALT quiesce: this winsys exports no ps5wl_radv_gpu_retire_state; releasing WITHOUT a GPU-retired proof");
            }
        }
    }
    if (virgl_registry_trylock()) return;
    if (virgl_rammap_inflight || virgl_decodes_inflight) {
        virgl_registry_unlock();
        return;
    }
    /* The unlocked probe above is for reporting. Recheck after all
     * admitted decoding has left its native span; that span could have
     * submitted new GPU work after the first observation. */
    const int settled = gpud_gpu_retire_state();
    if (settled == GPUD_RETIRE_LOST || settled == GPUD_RETIRE_BUSY) {
        virgl_registry_unlock();
        return;
    }
    if (atomic_load(&virgl_init_phase) == VIRGL_AVAILABLE) virgl_renderer_force_ctx_0();
    for (struct gpud_virgl_resource *res = virgl_inplace_head; res;) {
        struct gpud_virgl_resource *next = res->inplace_next;
        if ((settled != GPUD_RETIRE_UNKNOWN || !res->unproved_writer) &&
            !virgl_detach_backing(res, false) && res->inplace_orphaned) {
            atomic_fetch_sub(&virgl_orphans, 1);
            util_hash_table_remove(virgl_resources, virgl_key(res->id));
            virgl_generation_put(res);
        }
        res = next;
    }
    if (atomic_load(&virgl_init_phase) == VIRGL_AVAILABLE) virgl_unbind_current();
    virgl_registry_unlock();
    if (!virgl_rammap_ops.live(virgl_rammap_opaque)) {
        rc = virgl_rammap_ops.done(virgl_rammap_opaque);
        if (!rc)
            ps5log("gpud virgl RAMMAP HALT quiesce complete");
        else
            ps5log("gpud virgl RAMMAP HALT quiesce DONE failed rc=%d; keeping mappings",
                   rc);
    } else if (!fail_reported && requested_ms &&
               now_ms() - requested_ms >= 3500) {
        rc = virgl_rammap_ops.fail(virgl_rammap_opaque);
        fail_reported = true;
        ps5log("gpud virgl RAMMAP HALT quiesce delayed live=%u fail_rc=%d; retrying UNMAP until core sees zero",
               virgl_rammap_ops.live(virgl_rammap_opaque), rc);
    }
}
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
/* The host harness has no PS5 watchdog thread: it drives the identical tick at the watchdog's 1 s cadence. */
void ps5wl_gpud_test_quiesce_tick(void) { virgl_rammap_quiesce_tick(); }
#endif
#endif
/* An attachment cannot publish while a previously private generation
 * is in native use. Wake its waiters only when that exact use returns. */
static void virgl_end_resource_access(struct gpud_virgl_resource *res)
{
    res->native_access = false;
    virgl_signal_native_waiters(&res->access_waiters);
}

static void virgl_share_ref(struct client *c, struct virgl_ref *ref)
{
    ref->shared_link = &c->virgl_shared_refs;
    ref->shared_next = c->virgl_shared_refs;
    if (ref->shared_next) ref->shared_next->shared_link = &ref->shared_next;
    c->virgl_shared_refs = ref;
}

static void virgl_make_shared(struct gpud_virgl_resource *res)
{
    if (res->publicly_shared) return;
    if (res->private_owner) {
        struct client *owner = res->private_owner;
        struct virgl_ref *ref = virgl_owned_ref(owner, res->id);
        ref->may_have_bindings = true; /* it could bind before publication to peers */
        virgl_share_ref(owner, ref);
        res->private_owner = NULL;
    }
    res->publicly_shared = true;
}

static int virgl_attach_ref(struct client *c, struct gpud_virgl_resource *resource)
{
    if (resource->preparing || resource->retiring || resource->backing_busy ||
        virgl_resource_in_native_use(resource))
        return EBUSY;
    if (resource->private_owner && resource->private_owner->virgl_submitting)
        return EBUSY; /* the existing owner's access set is still in use */
    struct virgl_ref *ref = resource->binding_refs;
    while (ref && ref->binding_owner != c)
        ref = ref->next;
    const bool inherited = ref != NULL;
    if (!inherited) {
        ref = malloc(sizeof(*ref));
        if (!ref) return ENOMEM;
        ref->may_have_bindings = false;
        ref->binding_owner = NULL;
        ref->resource = resource;
    }
    if (util_hash_table_set(c->virgl_owned, virgl_key(resource->id), ref) != PIPE_OK) {
        if (!inherited) free(ref);
        return ENOMEM;
    }
    if (inherited) virgl_forget_binding_ref(ref);
    pthread_mutex_lock(&virgl_blob_lock);
    ref->prev = NULL;
    ref->next = c->virgl_refs;
    if (ref->next) ref->next->prev = ref;
    c->virgl_refs = ref;
    resource->references++;
    if (resource->references > 1 || resource->publicly_shared || resource->external_alias) {
        virgl_make_shared(resource);
        if (!inherited) virgl_share_ref(c, ref);
    } else {
        ref->shared_link = NULL;
        resource->private_owner = c;
    }
    c->resources++;
#if PS5WL_GPUD_LOG_FWD
    {   /* a resource a second (third...) context attaches is shared between guest processes: the window
         * pixmaps and swapchain buffers. Default-off census, capped. */
        static unsigned shared_logged;
        if (resource->references >= 2 && shared_logged < 400) {
            shared_logged++;
            ps5log("gpud res-share id=%u refs=%u attached-by ctx=%u name=%.40s target=%u fmt=%u bind=%#x flags=%#x samples=%u %ux%ux%u layers=%u levels=%u serial=%llu",
                   resource->id, resource->references, c->virgl_ctx, c->name, resource->target, resource->format,
                   resource->bind, resource->flags, resource->samples, resource->width, resource->height,
                   resource->depth, resource->array_size, resource->last_level, (unsigned long long)resource->serial);
        }
    }
#endif
    pthread_mutex_unlock(&virgl_blob_lock);
    virgl_renderer_ctx_attach_resource(c->virgl_ctx, resource->id);
    return 0;
}
static int wait_resource_idle_impl(int fd, unsigned timeout_ms, bool require_owner, bool untimed);

/* Import a Venus SHM blob into vrend's global resource table under its
 * existing high-bit resource ID. The renderer owns the descriptor on
 * success; per-context references keep it alive after its Venus owner dies. */
static uint32_t virgl_import_venus_shm(struct client *c, uint32_t id,
                                      uint64_t size, const struct stat *st, int *fd)
{
    if (!c->virgl_ctx || id < 0x80000000u || !size || size > SIZE_MAX ||
        c->resources >= RESOURCE_LIMIT)
        return EINVAL;
#ifdef PS5WL_PS5
    /* SET_TYPE's GL alias has no pixel snapshot to hide a pending writer.
     * Wait the producer's already-submitted GPU fence before publishing this
     * import, outside the VirGL registry and every client mutex. The virgl
     * importer is not in the owned-FD index, so this waits the Venus owner. */
    const int wait = wait_resource_idle_impl(*fd, 0, true, true);
    if (wait) {
        ps5log("gpud Venus linear alias refused: producer fence wait fd=%d rc=%d",
               *fd, wait);
        return wait < 0 ? -wait : wait;
    }
#endif
    /* This publishes an fd wrapper. SET_TYPE on the guest lane creates
     * any GL storage later; even this function's rollback has none. */
    virgl_registry_lock();
    uint32_t status = EEXIST;
    struct virgl_venus_alias *alias = NULL;
    if (virgl_owned(c, id))
        goto out;
    struct gpud_virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(id));
    const uint64_t generation = res ? res->serial : 0;
    status = EINVAL;
    if (res && (!res->venus_import || res->venus_import->dev != st->st_dev ||
                res->venus_import->ino != st->st_ino || res->venus_size != size))
        goto out;
    alias = virgl_venus_alias_get(st);
    status = ENOMEM;
    if (!alias) goto out;
    while (alias->owner)
        virgl_wait_for_native_access(&alias->waiters, VIRGL_REGISTRY);
    res = util_hash_table_get(virgl_resources, virgl_key(id));
    if (generation && (!res || res->serial != generation)) {
        status = ENOENT;
        goto out;
    }
    if (res) {
        status = res->venus_import != alias || res->venus_size != size ?
                 EINVAL : virgl_attach_ref(c, res);
        goto out;
    }
    res = calloc(1, sizeof(*res));
    status = ENOMEM;
    if (!res) goto out;
    const struct virgl_renderer_resource_import_blob_args args = {
        .res_handle = id, .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
        .fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_SHM, .fd = *fd, .size = size,
    };
    int rc = virgl_renderer_resource_import_blob(&args);
    /* Renderer consumes the fd on success or native allocation failure. */
    if (!rc || rc == -ENOMEM) *fd = -1;
    if (rc) {
        status = rc < 0 ? -rc : rc;
        free(res);
        goto out;
    }
    res->id = id;
    res->venus_import = alias;
    res->external_alias = true;
    res->serial = ++virgl_resource_serial;
    res->venus_size = size;
    if (util_hash_table_set(virgl_resources, virgl_key(id), res) == PIPE_OK) {
        status = virgl_attach_ref(c, res);
        if (status)
            util_hash_table_remove(virgl_resources, virgl_key(id));
    }
    if (status) {
        virgl_renderer_resource_unref(id);
        free(res);
    } else {
        alias = NULL; /* ownership transferred to the renderer resource */
    }
out:
    virgl_venus_alias_put(alias);
    virgl_registry_unlock();
    sync_trace("virgl venus-shm import name=%s ctx=%u id=%u size=%llu status=%u",
               c->name, c->virgl_ctx, id, (unsigned long long)size, status);
    return status;
}
static void virgl_guest_hold(void *cookie) { gpud_guest_map_hold(cookie); }
static void virgl_guest_release(void *cookie) { gpud_guest_map_drop(cookie); }
static const struct virgl_guest_pages_ops virgl_guest_ops = {.hold = virgl_guest_hold, .release = virgl_guest_release};

/* RESOURCE_IMPORT [id, size, 1]: a Venus blob over guest pages, imported into vrend's global table under its id.  The renderer's resource,
 * every texture vrend makes over it at SET_TYPE and the gpud resource hold a view of the pages (the creator's proof waits for all of them);
 * the gpud resource lets go only once the GL work that could read them is proven done.  A GL use waits for the Venus contexts that own the
 * blob (virgl_venus_wait_producer by its id). */
static uint32_t virgl_import_venus_pages(struct client *c, uint32_t id, uint64_t size)
{
    if (!c->virgl_ctx || id < 0x80000000u || !size || c->resources >= RESOURCE_LIMIT)
        return EINVAL;
    struct gpud_guest_map *creator = gpud_core_guest_blob(id);
    if (!creator) return ENOENT;
    struct gpud_guest_map *view = NULL;
    uint32_t status = size > gpud_guest_map_bytes(creator) ? EINVAL : (uint32_t)gpud_guest_map_child(creator, &view);
    gpud_guest_map_drop(creator);
    if (status) return status;
    const struct stat st = guest_identity(id);
#ifdef PS5WL_PS5
    /* as for SHM: wait the producer's already-submitted GPU work before publishing the alias */
    const int wait = wait_resource_idle_key(&st, 0, true, true);
    if (wait) {
        gpud_guest_map_drop(view);
        return wait < 0 ? (uint32_t)-wait : (uint32_t)wait;
    }
#endif
    virgl_registry_lock();
    status = EEXIST;
    struct virgl_venus_alias *alias = NULL;
    if (virgl_owned(c, id))
        goto out;
    struct gpud_virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(id));
    const uint64_t generation = res ? res->serial : 0;
    status = EINVAL;
    if (res && (!res->venus_guest || res->venus_size != size))
        goto out;
    alias = virgl_venus_alias_get(&st);
    status = ENOMEM;
    if (!alias) goto out;
    while (alias->owner)
        virgl_wait_for_native_access(&alias->waiters, VIRGL_REGISTRY);
    res = util_hash_table_get(virgl_resources, virgl_key(id));
    if (generation && (!res || res->serial != generation)) {
        status = ENOENT;
        goto out;
    }
    if (res) {
        status = res->venus_import != alias || res->venus_size != size ?
                 EINVAL : virgl_attach_ref(c, res);
        goto out;
    }
    res = calloc(1, sizeof(*res));
    if (!res) goto out;
    const int rc = virgl_renderer_resource_import_guest_pages(id, gpud_guest_map_va(view), size, &virgl_guest_ops, view);
    if (rc) {
        status = rc < 0 ? (uint32_t)-rc : (uint32_t)rc;
        free(res);
        goto out;
    }
    res->id = id;
    res->venus_import = alias;
    res->venus_guest = true;
    res->storage = view;   /* this view goes with the last reference, once its GL work is proven done (virgl_release_storage) */
    res->external_alias = true;
    res->serial = ++virgl_resource_serial;
    res->venus_size = size;
    status = ENOMEM;
    if (util_hash_table_set(virgl_resources, virgl_key(id), res) == PIPE_OK) {
        status = virgl_attach_ref(c, res);
        if (status)
            util_hash_table_remove(virgl_resources, virgl_key(id));
    }
    if (status) {
        virgl_renderer_resource_unref(id);
        free(res);
    } else {
        alias = NULL; /* ownership transferred to the renderer resource */
        view = NULL;  /* and the view to the gpud resource */
    }
out:
    virgl_venus_alias_put(alias);
    virgl_registry_unlock();
    if (view) gpud_guest_map_drop(view);
    return status;
}
#if PS5WL_GPUD_HOST3D
/* Core's virgl-only seventh word is the virtio resource ID used verbatim in
 * the guest's virgl stream.  blob_id instead names vrend's pending GL buffer;
 * it is usually zero and is NOT a virgl resource handle. */
static uint32_t virgl_create_blob(struct client *c, const uint32_t *p, int *out_fd)
{
    const uint64_t size = u64(p + 2);
    const uint32_t id = p[6], flags = p[1];
    if (!c->virgl_ctx || !id || id >= 0x80000000u || !size ||
        u64(p + 4) > UINT32_MAX || p[0] != VIRGL_RENDERER_BLOB_MEM_HOST3D ||
        !(flags & VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE) ||
        (flags & ~(VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE |
                   VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE |
                   VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE)))
        return EINVAL;
    if (size > VIRGL_BLOB_MAX || c->resources >= RESOURCE_LIMIT) {
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu flags=%u reason=%s max_blob=%u live_resources=%u max_resources=%u blob_limit=%u",
                   c->virgl_ctx, id, (unsigned long long)size, flags,
                   size > VIRGL_BLOB_MAX ? "per-blob-cap" : "resource-count",
                   VIRGL_BLOB_MAX, c->resources, RESOURCE_LIMIT,
                   VIRGL_BLOB_TOTAL_MAX);
        return ENOMEM;
    }
    /* The bytes the guest maps ARE the GL buffer's storage (vrend pins them, GL_AMD_pinned_memory): one copy, no shadow, nothing
     * compared between a guest view and a GPU view. They are whole 16 KiB pages (the host pointer import alignment). */
    const size_t span = ((size_t)size + VIRGL_BLOB_GRANULE - 1) & ~(size_t)(VIRGL_BLOB_GRANULE - 1);
    struct gpud_virgl_resource *res = calloc(1, sizeof(*res));
    if (!res) {
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=resource-alloc errno=%d",
                   c->virgl_ctx, id, (unsigned long long)size, errno);
        return ENOMEM;
    }
    res->id = id;
    res->blob_size = span;
    res->preparing = true;
    void *key = virgl_key(id);
    virgl_begin_guest();
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
    if (!strcmp(c->name, "slow-virgl-resource-envelope")) {
        const struct timespec delay = {.tv_sec = 4};
        gpud_note("synthetic VirGL resource envelope held");
        nanosleep(&delay, NULL);
    }
#endif
    int rc = 0, fd = -1;
    void *shm = NULL;
    if (util_hash_table_get(virgl_resources, key)) {
        rc = EEXIST;
        goto out;
    }
    GPUD_PF_LOCK(&virgl_blob_lock, GPUD_LOCK_BLOB, (uint32_t)c->capture_id);
    size_t live = virgl_blob_bytes;
    GPUD_PF_UNLOCK(&virgl_blob_lock, GPUD_LOCK_BLOB);
    if (live + virgl_blob_preparing > VIRGL_BLOB_TOTAL_MAX - span) {
        rc = ENOMEM;
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu flags=%u reason=blob-quota blob_live=%zu prep=%zu blob_need=%zu blob_limit=%u",
                   c->virgl_ctx, id, (unsigned long long)size, flags,
                   live, virgl_blob_preparing, span, VIRGL_BLOB_TOTAL_MAX);
        goto out;
    }
    if (util_hash_table_set(virgl_resources, key, res) != PIPE_OK) {
        rc = ENOMEM;
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=resource-table",
                   c->virgl_ctx, id, (unsigned long long)size);
        goto out;
    }
    res->serial = ++virgl_resource_serial;
    const struct virgl_renderer_resource_create_blob_args args = {
        .res_handle = id, .ctx_id = c->virgl_ctx,
        .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
        .blob_flags = flags, .blob_id = u64(p + 4), .size = size,
    };
    rc = virgl_renderer_resource_create_blob(&args);
    if (rc) {
        rc = rc == -ENOMEM ? ENOMEM : EINVAL;
        sync_trace("virgl blob create id=%u size=%llu flags=%u vrend_error=%d",
                   id, (unsigned long long)size, flags, rc);
        goto withdraw;
    }
    /* The renderer has consumed this connection's pending blob; the
     * frontend reservation hides it until the pinned mapping is ready. */
    virgl_blob_preparing += span;
    struct pipe_resource *storage = virgl_renderer_unpublished_blob_storage(id);
    virgl_end();
    fd = os_create_anonymous_file(span, "virgl-host3d");
    if (fd < 0) {
        rc = ENOMEM;
        sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=shm-create errno=%d",
                   c->virgl_ctx, id, (unsigned long long)size, errno);
    } else {
        GPUD_PF_START(at);
        shm = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        GPUD_PF_END(GPUD_BLOB_MAP, at, gpud_pf_request(), gpud_pf_pair(id, shm != MAP_FAILED), span);
        if (shm == MAP_FAILED) {
            shm = NULL;
            rc = ENOMEM;
            sync_trace("gpud virgl blob reject ctx=%u id=%u size=%llu reason=shm-map errno=%d",
                       c->virgl_ctx, id, (unsigned long long)size, errno);
        } else {
            /* Preserve the resident, zeroed span handed to the native pin.
             * The GPU and the returned descriptor still share these pages. */
            memset(shm, 0, span);
        }
    }
    int pin_rc = -ENODEV;
    if (!rc && storage)
        pin_rc = virgl_renderer_pin_blob_on_helper(storage, shm, span, virgl_release_pinned, c->name);
    if (rc || pin_rc) virgl_begin();
    else virgl_begin_guest();
    virgl_blob_preparing -= span;
    if (rc)
        goto unref;
    if (pin_rc == -ENODEV)
        pin_rc = virgl_renderer_resource_pin(id, shm, span, virgl_release_pinned);
    rc = pin_rc;
    if (rc) {
        sync_trace("virgl blob pin id=%u size=%llu span=%zu rc=%d", id, (unsigned long long)size, span, rc);
        rc = rc == -ENOMEM ? ENOMEM : EINVAL;
        goto unref;
    }
    shm = NULL; /* the native buffer now owns the mapping */
    GPUD_PF_LOCK(&virgl_blob_lock, GPUD_LOCK_BLOB, (uint32_t)c->capture_id);
    virgl_blob_bytes += span;
    live = virgl_blob_bytes;
    GPUD_PF_UNLOCK(&virgl_blob_lock, GPUD_LOCK_BLOB);
    res->preparing = false;
    rc = virgl_attach_ref(c, res);
    if (rc) {
        virgl_renderer_force_ctx_0();
        goto unref;
    }
    *out_fd = fd;
#if PS5WL_GPUD_VTEST_TRACE
    sync_trace("virgl blob create id=%u ctx=%u size=%llu flags=%u span=%zu quota=%zu",
               id, c->virgl_ctx, (unsigned long long)size, flags, span, live);
#endif
    virgl_end();
    return 0;

unref:
    virgl_renderer_resource_unref(id);
withdraw:
    util_hash_table_remove(virgl_resources, key);
out:
    virgl_end();
    if (shm) munmap(shm, span); /* a failed pin did not take ownership */
    if (fd >= 0) close(fd);
    free(res);
    return rc;
}
#endif

#endif

#ifdef PS5WL_GPUD
/* The stream owns c->virgl_owned and its reference pins these immutable
 * dimensions until the next command. Layout does not need a current GL
 * context or a lock on a different connection's renderer work.
 * Inputs: id,level,x,y,z,width,height,depth,stride,layer_stride. */
/* A Venus import has no shape of its own: the shape SET_TYPE gave its texture (none before it: NULL, refused).  The renderer lock is held. */
static const struct gpud_virgl_resource *virgl_import_shape(const struct gpud_virgl_resource *res, struct gpud_virgl_resource *shape)
{
    if (!res || !res->venus_import) return res;
    struct virgl_renderer_resource_info info = {0};
    if (virgl_renderer_resource_get_info((int)res->id, &info) || !info.width || !info.height) return NULL;
    *shape = *res;
    shape->target = PIPE_TEXTURE_2D;
    shape->format = info.virgl_format;
    shape->width = info.width;
    shape->height = info.height;
    shape->depth = 1;
    shape->array_size = 1;
    shape->last_level = 0;
    return shape;
}

static void virgl_layout(const struct gpud_virgl_resource *res, const uint32_t *p, uint32_t *out)
{
    out[0] = EINVAL;
    if (!res || p[1] > res->last_level || !p[5] || !p[6] || !p[7] ||
        res->format >= PIPE_FORMAT_COUNT) return;
    enum pipe_format format = (enum pipe_format)res->format;
    const struct util_format_description *desc = util_format_description(format);
    if (!desc->block.width || !desc->block.height || !desc->block.bits) return;
    uint64_t width = u_minify(res->width, p[1]);
    uint64_t height = u_minify(res->height, p[1]);
    uint64_t depth = res->target == PIPE_TEXTURE_3D ? u_minify(res->depth, p[1]) :
                     res->array_size > 1 ? res->array_size : res->depth;
    if ((uint64_t)p[2] + p[5] > width || (uint64_t)p[3] + p[6] > height ||
        (uint64_t)p[4] + p[7] > depth || p[2] % desc->block.width ||
        p[3] % desc->block.height) return;
    uint64_t row_bytes = util_format_get_stride(format, p[5]);
    uint64_t rows = util_format_get_nblocksy(format, p[6]);
    uint64_t stride = p[8] ? p[8] : util_format_get_stride(format, width);
    uint64_t layer = p[9] ? p[9] : util_format_get_2d_size(format, stride, height);
    if (!row_bytes || !rows || stride < row_bytes || layer < stride * rows) return;
    uint64_t needed = (uint64_t)(p[7] - 1) * layer;
    if (__builtin_add_overflow(needed, (rows - 1) * stride, &needed) ||
        __builtin_add_overflow(needed, row_bytes, &needed) ||
        needed > UINT32_MAX || row_bytes > UINT32_MAX || rows > UINT32_MAX ||
        stride > UINT32_MAX || layer > UINT32_MAX) { out[0] = EOVERFLOW; return; }
    out[0] = 0;
    out[1] = (uint32_t)needed;
    out[2] = (uint32_t)row_bytes;
    out[3] = (uint32_t)rows;
    out[4] = (uint32_t)stride;
    out[5] = (uint32_t)layer;
}

#ifdef PS5WL_PS5
static void virgl_scanout_prepare(uint32_t id, uint32_t texture, int info_rc);
#endif
#if PS5WL_GPUD_RES_CENSUS
/* Default-off resource-shape census (with the stderr forwarder): one line the first time a combination of
 * target/format/bind/flags/samples/layers/levels is created, then at every power-of-two count, so a black or
 * stale resource can be tied to the exact shape the guest created. Under virgl_lock. */
static struct res_shape {
    uint32_t target, format, bind, flags, samples, layers, levels, width, height;
    uint64_t count;
} res_shapes[1024];
static unsigned res_shape_n;
static void res_shape_note(const struct virgl_renderer_resource_create_args *a)
{
    unsigned i;
    for (i = 0; i < res_shape_n; i++) {
        struct res_shape *s = &res_shapes[i];
        if (s->target == a->target && s->format == a->format && s->bind == a->bind && s->flags == a->flags &&
            s->samples == a->nr_samples && s->layers == a->array_size && s->levels == a->last_level &&
            s->width == a->width && s->height == a->height)
            break;
    }
    if (i == res_shape_n) {
        if (res_shape_n == 1024) return;
        res_shapes[res_shape_n++] = (struct res_shape){a->target, a->format, a->bind, a->flags, a->nr_samples,
                                                       a->array_size, a->last_level, a->width, a->height, 0};
    }
    struct res_shape *s = &res_shapes[i];
    s->count++;
    if (!(s->count & (s->count - 1)))
        ps5log("gpud res-shape target=%u fmt=%u bind=%#x flags=%#x samples=%u layers=%u last_level=%u depth=%u created=%llu (this one id=%u %ux%u)",
               a->target, a->format, a->bind, a->flags, a->nr_samples, a->array_size, a->last_level, a->depth,
               (unsigned long long)s->count, a->handle, a->width, a->height);
}
#endif

#if PS5WL_GPUD_RES_CENSUS
/* Default-off: bytes the guest's live virgl resources need (estimated from their shape), so host GPU memory can be compared with
 * what the guest asked for. One line each time the live total crosses a 128 MiB step. Under virgl_lock. */
static uint64_t guest_res_live_bytes, guest_res_live_n, guest_res_created_n, guest_res_destroyed_n, guest_res_created_bytes;
static uint64_t guest_res_logged_step = UINT64_MAX;
/* Live bytes by kind: 0 buffer, 1 texture (sampler only), 2 render target / depth, 3 staging buffer (virgl bind 0x80000). */
static uint64_t guest_res_kind_bytes[4], guest_res_kind_n[4];
static unsigned guest_res_kind(const struct gpud_virgl_resource *r)
{
    if (r->target == PIPE_BUFFER) return (r->bind & 0x80000u) ? 3 : 0;
    return (r->bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL)) ? 2 : 1;
}
static uint64_t guest_res_bytes(const struct gpud_virgl_resource *r)
{
    if (r->format >= PIPE_FORMAT_COUNT) return 0;
    const enum pipe_format f = (enum pipe_format)r->format;
    uint64_t total = 0;
    for (uint32_t l = 0; l <= r->last_level && l < 16; l++) {
        const uint64_t w = u_minify(r->width, l), h = u_minify(r->height, l);
        const uint64_t d = r->target == PIPE_TEXTURE_3D ? u_minify(r->depth, l) : 1;
        total += (uint64_t)util_format_get_2d_size(f, util_format_get_stride(f, (unsigned)w), (unsigned)h) * d;
    }
    total *= (r->array_size ? r->array_size : 1) * (r->samples > 1 ? r->samples : 1);
    return total;
}
/* At each 512 MiB step of the live total: the largest live groups (creator, kind, format, size, levels, layers, bind). */
struct guest_res_group { char creator[24]; uint32_t ctx, kind, format, width, height, levels, layers, bind, n; uint64_t bytes; };
struct guest_res_groups { struct guest_res_group g[512]; unsigned n; };
static enum pipe_error guest_res_group_add(void *key, void *value, void *data)
{
    (void)key;
    const struct gpud_virgl_resource *r = value;
    struct guest_res_groups *gs = data;
    if (!r->guest_res_counted) return PIPE_OK;
    const unsigned k = guest_res_kind(r);
    unsigned i;
    for (i = 0; i < gs->n; i++) {
        struct guest_res_group *g = &gs->g[i];
        if (g->kind == k && g->format == r->format && g->width == r->width && g->height == r->height && g->ctx == r->creator_ctx &&
            g->levels == r->last_level && g->layers == r->array_size && g->bind == r->bind &&
            !strncmp(g->creator, r->creator_name, sizeof(g->creator)))
            break;
    }
    if (i == gs->n) {
        if (gs->n == 512) return PIPE_OK;
        struct guest_res_group *g = &gs->g[gs->n++];
        memset(g, 0, sizeof(*g));
        snprintf(g->creator, sizeof(g->creator), "%s", r->creator_name);
        g->kind = k; g->format = r->format; g->width = r->width; g->height = r->height; g->ctx = r->creator_ctx;
        g->levels = r->last_level; g->layers = r->array_size; g->bind = r->bind;
    }
    gs->g[i].n++;
    gs->g[i].bytes += guest_res_bytes(r);
    return PIPE_OK;
}
static int guest_res_group_cmp(const void *a, const void *b)
{
    const uint64_t x = ((const struct guest_res_group *)a)->bytes, y = ((const struct guest_res_group *)b)->bytes;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void guest_res_dump(void)
{
    static struct guest_res_groups gs;
    gs.n = 0;
    util_hash_table_foreach(virgl_resources, guest_res_group_add, &gs);
    qsort(gs.g, gs.n, sizeof(gs.g[0]), guest_res_group_cmp);
    static const char *const kinds[4] = { "buf", "tex", "rt", "staging" };
    for (unsigned i = 0; i < gs.n && i < 20; i++) {
        const struct guest_res_group *g = &gs.g[i];
        ps5log("gpud guest-res top%u %lluMiB n=%u ctx=%u creator=%.24s %s fmt=%u %ux%u levels=%u layers=%u bind=%#x", i,
               (unsigned long long)(g->bytes >> 20), g->n, g->ctx, g->creator, kinds[g->kind], g->format, g->width, g->height,
               g->levels + 1, g->layers, g->bind);
    }
}
static void guest_res_account(const struct gpud_virgl_resource *r, bool add)
{
    const uint64_t b = guest_res_bytes(r);
    const unsigned k = guest_res_kind(r);
    if (add) { guest_res_live_bytes += b; guest_res_live_n++; guest_res_created_n++; guest_res_created_bytes += b;
               guest_res_kind_bytes[k] += b; guest_res_kind_n[k]++; }
    else { guest_res_live_bytes -= b; guest_res_live_n--; guest_res_destroyed_n++; guest_res_kind_bytes[k] -= b; guest_res_kind_n[k]--; }
    const uint64_t step = guest_res_live_bytes >> 27;
    if (step != guest_res_logged_step) {
        guest_res_logged_step = step;
        ps5log("gpud guest-res live=%lluMiB n=%llu created=%llu (%lluMiB) destroyed=%llu | buf=%llu/%lluMiB tex=%llu/%lluMiB rt=%llu/%lluMiB staging=%llu/%lluMiB",
               (unsigned long long)(guest_res_live_bytes >> 20), (unsigned long long)guest_res_live_n,
               (unsigned long long)guest_res_created_n, (unsigned long long)(guest_res_created_bytes >> 20),
               (unsigned long long)guest_res_destroyed_n,
               (unsigned long long)guest_res_kind_n[0], (unsigned long long)(guest_res_kind_bytes[0] >> 20),
               (unsigned long long)guest_res_kind_n[1], (unsigned long long)(guest_res_kind_bytes[1] >> 20),
               (unsigned long long)guest_res_kind_n[2], (unsigned long long)(guest_res_kind_bytes[2] >> 20),
               (unsigned long long)guest_res_kind_n[3], (unsigned long long)(guest_res_kind_bytes[3] >> 20));
        static uint64_t dumped_step;
        if ((guest_res_live_bytes >> 29) > dumped_step) {
            dumped_step = guest_res_live_bytes >> 29;
            guest_res_dump();
        }
    }
}
#endif

#if PS5WL_GPUD_LOG_FWD
/* Default-off: a refused resource command is answered with a status the core turns into a guest error, and
 * nothing in gpud said so: an ATTACH_GLOBAL refused ENOENT because the CREATE_GLOBAL of another connection had
 * not run yet leaves a context without the resource ('Illegal resource' later, a dead vrend context). */
static void gpud_refusal_note(const char *what, uint32_t rc, struct client *c, uint32_t id,
                              const uint32_t *p, uint32_t n)
{
    static unsigned logged;
    if (logged >= 300) return;
    logged++;
    ps5log("gpud %s refused rc=%u id=%u ctx=%u name=%.40s words=%u w1=%u w2=%u w3=%u",
           what, rc, id, c->virgl_ctx, c->name, n, n > 1 ? p[1] : 0, n > 2 ? p[2] : 0, n > 3 ? p[3] : 0);
}
#endif

#if PS5WL_GPUD_LOG_FWD
/* One-shot on-error post-mortem, called from vrend's logger with the message of a context error that names a
 * resource ('... context error reported <vctx> "<name>" Illegal resource <id>').  What gpud knew about <id>. */
void gpud_resource_postmortem(const char *message)
{
    static unsigned reported;
    const char *at = strstr(message, "Illegal resource ");
    if (!at || reported >= 40) return;
    unsigned id = 0, vctx = 0;
    if (sscanf(at + 17, "%u", &id) != 1) return;
    const char *cx = strstr(message, "context error reported ");
    if (cx) sscanf(cx + 23, "%u", &vctx);
    reported++;
    const bool held = virgl_lock_held != 0;       /* this thread is inside virgl_begin: the registry is stable */
    if (!held && virgl_registry_trylock()) {
        ps5log("gpud postmortem res=%u vctx=%u: registry busy (not read)", id, vctx);
        return;
    }
    const uint64_t now = now_ms();
    struct gpud_virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(id));
    char holders[400] = "";
    size_t hn = 0;
    unsigned nh = 0;
    struct client *faulting = NULL;
    if (!pthread_mutex_trylock(&clients_lock)) {
        for (struct client *c = clients; c; c = c->next) {
            if (c->virgl_ctx && c->virgl_ctx == vctx) faulting = c;
            if (c->virgl_owned && util_hash_table_get(c->virgl_owned, virgl_key(id))) {
                nh++;
                if (hn < sizeof(holders) - 60)
                    hn += (size_t)snprintf(holders + hn, sizeof(holders) - hn, " [vctx=%u fd=%d name=%.24s refs=1]",
                                           c->virgl_ctx, c->fd, c->name);
            }
        }
        pthread_mutex_unlock(&clients_lock);
    } else {
        snprintf(holders, sizeof(holders), " (client list busy)");
    }
    char drops[420] = "";
    size_t dn = 0;
    unsigned shown = 0;
    for (unsigned i = 0; i < 512 && i < drop_ring_n && shown < 4; i++) {
        const struct drop_rec *d = &drop_ring[(drop_ring_n - 1 - i) % 512];
        if (d->id != id) continue;
        shown++;
        dn += (size_t)snprintf(drops + dn, sizeof(drops) - dn, " [%llums ago vctx=%u name=%.20s %s%s]",
                               (unsigned long long)(now - d->ms), d->ctx, d->name,
                               d->core_unmapped ? "UNREF" : "client-close", d->last ? " LAST-REF resource destroyed" : "");
    }
    if (res)
        ps5log("gpud postmortem res=%u vctx=%u: EXISTS serial=%llu age=%llums created-by vctx=%u name=%.24s target=%u fmt=%u bind=%#x %ux%ux%u references=%u holders=%u:%s | faulting conn attach count for it=%u (%s) | recent drops:%s",
               id, vctx, (unsigned long long)res->serial, (unsigned long long)(now - res->created_ms), res->creator_ctx,
               res->creator_name, res->target, res->format, res->bind, res->width, res->height, res->depth, res->references,
               nh, holders, faulting && faulting->virgl_owned && util_hash_table_get(faulting->virgl_owned, virgl_key(id)) ? 1u : 0u,
               faulting ? "connection found" : "connection not found", dn ? drops : " none");
    else
        ps5log("gpud postmortem res=%u vctx=%u: NOT IN THE REGISTRY (never created here, or destroyed) holders=%u:%s | faulting conn attach count=0 (%s) | recent drops:%s",
               id, vctx, nh, holders, faulting ? "connection found" : "connection not found", dn ? drops : " none");
    if (!held) virgl_registry_unlock();
}
#endif

#ifdef PS5WL_PS5
static bool virgl_scanout_candidate(const struct virgl_renderer_resource_create_args *args)
{
    if (args->bind & VIRGL_BIND_SCANOUT)
        return true;
    /* A shared render target can become a KMS framebuffer even if the client
     * did not request SCANOUT at allocation. Its storage has to be aliasable
     * before the first draw; SET_SCANOUT arrives too late to change it. */
    const uint32_t shared_target = VIRGL_BIND_SHARED | VIRGL_BIND_RENDER_TARGET;
    if ((args->bind & shared_target) != shared_target ||
        args->target != PIPE_TEXTURE_2D || args->depth != 1 ||
        args->array_size != 1 || args->last_level || args->nr_samples > 1)
        return false;
    switch (args->format) {
    case VIRGL_FORMAT_B8G8R8A8_UNORM:
    case VIRGL_FORMAT_B8G8R8X8_UNORM:
    case VIRGL_FORMAT_A8R8G8B8_UNORM:
    case VIRGL_FORMAT_X8R8G8B8_UNORM:
    case VIRGL_FORMAT_R8G8B8A8_UNORM:
    case VIRGL_FORMAT_R8G8B8X8_UNORM:
    case VIRGL_FORMAT_X8B8G8R8_UNORM:
    case VIRGL_FORMAT_A8B8G8R8_UNORM:
        return true;
    default:
        return false;
    }
}
#endif

static void virgl_arm_storage(void *map)
{
    gpud_guest_storage_begin(gpud_guest_map_va(map), gpud_guest_map_bytes(map));
}

/* RESOURCE_CREATE_GLOBAL, and CREATE_GLOBAL_STORAGE with `storage`: guest pages Zink binds as the texture's or buffer's memory
 * (ps5wl_storage_take).  On success the resource holds the storage; on failure the caller still does. */
static uint32_t virgl_create_global(struct client *c, const uint32_t *p, struct gpud_guest_map *storage)
{
    if (!c->virgl_ctx || !p[0] || p[0] >= 0x80000000u ||
        !p[4] || !p[5] || !p[6] || !p[7] ||
        (p[1] == 0 && p[4] > VIRGL_BACKING_RESOURCE_MAX))
        return EINVAL;
    struct gpud_virgl_resource *res = calloc(1, sizeof(*res));
    if (!res) return ENOMEM;
    const struct virgl_renderer_resource_create_args args = {
        .handle = p[0], .target = p[1], .format = p[2], .bind = p[3],
        .width = p[4], .height = p[5], .depth = p[6], .array_size = p[7],
        .last_level = p[8], .nr_samples = p[9], .flags = p[10],
    };
    res->id = args.handle; res->target = args.target; res->format = args.format;
    res->width = args.width; res->height = args.height; res->depth = args.depth;
    res->array_size = args.array_size; res->last_level = args.last_level;
    res->bind = args.bind; res->flags = args.flags; res->samples = args.nr_samples;
    /* Reserve this generation before touching EGL. No client owns a ref
     * yet, so ATTACH cannot observe a half-constructed renderer object. */
    res->preparing = true;
    void *key = virgl_key(res->id);
    virgl_registry_lock();
    int rc = 0;
    if (c->resources >= RESOURCE_LIMIT)
        rc = EINVAL;
    else if (util_hash_table_get(virgl_resources, key))
        rc = EEXIST;
    else if (util_hash_table_set(virgl_resources, key, res) != PIPE_OK)
        rc = ENOMEM;
    if (!rc)
        res->serial = ++virgl_resource_serial;
    virgl_registry_unlock();
    if (rc) {
        free(res);
        return rc;
    }

    void (*prepare)(uint32_t, uint32_t, int) = NULL;
#ifdef PS5WL_PS5
    /* Finalize scanout images in the same helper context and scanout
     * hint scope where Zink created the texture, before publication. */
    const bool scanout = virgl_scanout_candidate(&args);
    gpud_guest_scanout_scope(scanout);
    if (scanout)
        prepare = virgl_scanout_prepare;
#endif
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
    if (!strcmp(c->name, "slow-unpublished-resource-create")) {
        const struct timespec delay = {.tv_sec = 2};
        gpud_note("synthetic VirGL resource reservation held");
        nanosleep(&delay, NULL);
    }
#endif
    struct pipe_resource *pipe;
    rc = virgl_renderer_prepare_resource(&args, storage ? virgl_arm_storage : NULL, storage, prepare, &pipe);
    const bool storage_taken = storage && gpud_guest_storage_end();
#ifdef PS5WL_PS5
    gpud_guest_scanout_scope(false);
#endif
    virgl_begin();
    if (!rc)
        rc = virgl_renderer_publish_resource(res->id, pipe);
    if (!rc && storage && !storage_taken) {
        virgl_renderer_resource_unref(res->id);   /* the driver did not bind the guest pages: they were never its memory */
        rc = EINVAL;
    }
    if (!rc) {
        res->storage = storage;
        res->preparing = false;
#if PS5WL_GPUD_RES_TRACE
        if (res_watch_shape(&args)) {
            res->watch = true;
            res_watch_add(res->id);
        }
#endif
#if PS5WL_GPUD_RES_CENSUS
        res->created_ms = now_ms();
        res->creator_ctx = c->virgl_ctx;
        snprintf(res->creator_name, sizeof(res->creator_name), "%s", c->name);
        res_shape_note(&args);
#endif
        rc = virgl_attach_ref(c, res);
        if (rc) virgl_renderer_resource_unref(res->id);
#if PS5WL_GPUD_RES_CENSUS
        else res->guest_res_counted = true, guest_res_account(res, true);
#if PS5WL_GPUD_RES_TRACE
        if (!rc)
            RES_TRACE_W(c, res->watch, GPUD_RES_CREATE, "create id=%u serial=%llu target=%u fmt=%u %ux%ux%u levels=%u layers=%u bind=%#x flags=%#x samples=%u", res->id, (unsigned long long)res->serial, res->target,
                      res->format, res->width, res->height, res->depth, res->last_level + 1u, res->array_size, res->bind, res->flags, res->samples);
#endif
#endif
    }
    if (rc) {
        /* The guest is told (the kernel answers its RESOURCE_CREATE_3D with an error), and so is the log: the first sixty-four, then every power of two. */
        static atomic_uint refused;
        const unsigned nrefused = atomic_fetch_add_explicit(&refused, 1u, memory_order_relaxed) + 1u;
        if (nrefused <= 64u || (nrefused & (nrefused - 1u)) == 0)
            ps5log("gpud res create REFUSED id=%u errno=%d (#%u) target=%u fmt=%u %ux%ux%u levels=%u layers=%u bind=%#x flags=%#x samples=%u ctx=%u name=%.24s", args.handle, rc < 0 ? -rc : rc, nrefused,
                   args.target, args.format, args.width, args.height, args.depth, args.last_level + 1u, args.array_size, args.bind, args.flags, args.nr_samples, c->virgl_ctx, c->name);
#if PS5WL_GPUD_RES_TRACE
        if (res->watch) {
            res->watch = false;
            res_watch_remove(res->id);
        }
#endif
        util_hash_table_remove(virgl_resources, key);
        free(res);
    }
    virgl_end();
    return rc < 0 ? (uint32_t)-rc : (uint32_t)rc;
}

static void virgl_arm_probe(void *armed)
{
    *(bool *)armed = true;
    gpud_guest_probe_begin();
}

/* SIZE_3D: the dedicated allocation the driver needs for this shape (bytes 0: it wants none, the guest creates without pages).  The
 * resource is created under a throwaway id with the probe armed (ps5wl_storage_probe) and destroyed again. */
static uint32_t virgl_size_3d(const uint32_t *p, uint32_t out[3])
{
    if (p[0] || !p[4] || !p[5] || !p[6] || !p[7] || (p[1] == 0 && p[4] > VIRGL_BACKING_RESOURCE_MAX))
        return EINVAL;
    if (!virgl_initialize()) return ENODEV;
    const uint32_t id = gpud_core_new_resource_id();
    if (!id) return ENOMEM;
    const struct virgl_renderer_resource_create_args args = {
        .handle = id, .target = p[1], .format = p[2], .bind = p[3],
        .width = p[4], .height = p[5], .depth = p[6], .array_size = p[7],
        .last_level = p[8], .nr_samples = p[9], .flags = p[10],
    };
    struct pipe_resource *pipe;
#ifdef PS5WL_PS5
    /* the same scanout hint as the real creation (virgl_create_global): it changes the usage and the layout the driver asks for */
    gpud_guest_scanout_scope(virgl_scanout_candidate(&args));
#endif
    bool armed = false;
    int rc = virgl_renderer_prepare_resource(&args, virgl_arm_probe, &armed, NULL, &pipe);
#ifdef PS5WL_PS5
    gpud_guest_scanout_scope(false);
#endif
    if (!armed) return rc < 0 ? (uint32_t)-rc : (uint32_t)rc;   /* no GL context: the shape was never asked, there is no answer to keep */
    uint64_t bytes, alignment;
    gpud_guest_probe_end(&bytes, &alignment);   /* a driver that never asked for storage wants none: bytes 0, whether or not the throwaway resource could be made */
    if (!rc) {
        virgl_begin();
        if (!virgl_renderer_publish_resource(id, pipe))
            virgl_renderer_resource_unref(id);
        virgl_end();
    }
    out[0] = (uint32_t)bytes;
    out[1] = (uint32_t)(bytes >> 32);
    out[2] = (uint32_t)alignment;
    return 0;
}

/* CREATE_GLOBAL_STORAGE, its last run chunk received: the runs mapped back to back become the resource's storage. */
static uint32_t virgl_create_global_storage(struct client *c)
{
    struct gpud_guest_map *map;
    uint32_t status = (uint32_t)gpud_guest_map_create(c->runs_rx.runs, c->runs_rx.total, true, &map);
    gpud_guest_runs_reset(&c->runs_rx);
    if (status) return status;
    gpud_guest_map_set_gl(map);
    status = virgl_create_global(c, c->runs_args, map);
    /* a failure tells the guest that its pages were not taken: only once the driver's import of a half-made resource let go of them */
    if (status && gpud_core_release_pages(map)) status = EIO;
    return status;
}

static uint32_t virgl_attach_global(struct client *c, uint32_t id)
{
    if (!c->virgl_ctx || !id || c->resources >= RESOURCE_LIMIT)
        return EINVAL;
    /* These are weak renderer-table attachments: no GL bind or native
     * storage operation is needed to publish the connection's ref. */
    virgl_registry_lock();
    struct gpud_virgl_resource *res = util_hash_table_get(virgl_resources, virgl_key(id));
    const uint64_t generation = res ? res->serial : 0;
    while (res && res->serial == generation && !res->retiring) {
        struct client *owner = res->private_owner;
        if (res->backing_busy || virgl_resource_in_native_use(res)) {
            virgl_wait_for_native_access(virgl_access_waiters(res), VIRGL_REGISTRY);
        } else if (owner && owner != c && owner->virgl_submitting) {
            virgl_wait_for_native_access(&owner->virgl_submit_waiters, VIRGL_REGISTRY);
        } else {
            break;
        }
        res = util_hash_table_get(virgl_resources, virgl_key(id));
    }
    if (res && res->serial != generation)
        res = NULL;
    uint32_t rc = id >= 0x80000000u && (!res || !res->venus_import) ? EINVAL :
                  virgl_owned(c, id) ? EEXIST : res ? virgl_attach_ref(c, res) : ENOENT;
#if PS5WL_GPUD_RES_TRACE
    /* a second guest context taking the texture (the compositor importing the frame Chromium rendered): who, when, and how many references it has now */
    const bool watched = res && res->watch;
    const uint64_t watched_serial = watched ? res->serial : 0;
    const unsigned watched_refs = watched ? res->references : 0;
#endif
    virgl_registry_unlock();
#if PS5WL_GPUD_RES_TRACE
    if (watched)
        RES_TRACE_W(c, true, GPUD_RES_ATTACH, "watch-attach id=%u serial=%llu status=%u refs=%u", id, (unsigned long long)watched_serial, rc, watched_refs);
#endif
    return rc;
}

#ifdef PS5WL_PS5
/* GL interop resolves the exact live texture's Zink pipe_resource. Mesa's
 * private driver data carries the VkImageCreateInfo and a pinned object, not
 * a physical address guessed from a GL name or a newly copied image. */
/* Called with the unpublished texture's helper context current and the
 * scanout hint set. Drop this temporary interop ticket; a later export
 * takes its own ticket on the same native storage. */
static void virgl_scanout_prepare(uint32_t id, uint32_t texture, int info_rc)
{
    if (!scanout_mesa_release) {
        ps5log("gpud scanout prepare res=%u: Mesa has no scanout hook", id);
        return;
    }
    if (info_rc || !texture) {
        ps5log("gpud scanout prepare res=%u get_info rc=%d tex=%u", id, info_rc, texture);
        return;
    }
    struct ps5wl_mesa_scanout_export payload = {0};
    struct mesa_glinterop_export_in in = {
        .version = MESA_GLINTEROP_EXPORT_IN_VERSION,
        .target = GL_TEXTURE_2D, .obj = texture,
        .access = MESA_GLINTEROP_ACCESS_READ_ONLY,
        .out_driver_data_size = sizeof(payload),
        .out_driver_data = &payload,
    };
    struct mesa_glinterop_export_out exported = {
        .version = MESA_GLINTEROP_EXPORT_OUT_VERSION,
    };
    int rc = MesaGLInteropEGLExportObject(eglGetCurrentDisplay(),
               eglGetCurrentContext(), &in, &exported);
    if (payload.ticket) {
        scanout_mesa_release(payload.ticket);
    } else {
        ps5log("gpud scanout prepare res=%u not pool backed: interop_rc=%d written=%u why=%#x",
               id, rc, (unsigned)exported.out_driver_data_written, payload.words[1]);
    }
}

static uint32_t virgl_scanout_export(struct client *c, uint32_t id,
                                    uint32_t out[2 + 2 + PS5WL_SCANOUT_DESC_WORDS])
{
    if (!c->virgl_ctx || !id) return ENODEV;
    if (!scanout_mesa_release) return ENOTSUP;
    virgl_begin_guest(); /* registry/descriptor lookup needs no current GL context */
    struct gpud_virgl_resource *res = virgl_owned(c, id);
    virgl_wait_shared_use(res, VIRGL_GUEST);
    uint32_t status = 0;
    struct ps5wl_scanout_export *image = NULL;
    if (!res) status = ENOENT;
    else if (res->retiring || res->backing_busy) status = EBUSY;
    else if (res->target != PIPE_TEXTURE_2D || res->venus_import ||
             res->blob_size || !res->width || !res->height || res->depth != 1 ||
             res->array_size != 1 || res->last_level) {
        status = ENOTSUP;
        ps5log("gpud scanout export shape refusal res=%u target=%u venus=%d blob=%zu %ux%ux%u layers=%u last_level=%u",
               id, res->target, res->venus_import != 0, res->blob_size, res->width, res->height,
               res->depth, res->array_size, res->last_level);
    }
    if (!status) {
        pthread_mutex_lock(&scanout_lock);
        for (struct ps5wl_scanout_export *it = scanout_live; it; it = it->next)
            if (it->owner == c && it->resource_id == id && it->core_ref &&
                it->resource_serial == res->serial) {
                image = it;
                break;
            }
        if (image) {
            out[0] = 0;
            out[1] = PS5WL_SCANOUT_DESC_WORDS + 2;
            out[2] = (uint32_t)image->handle;
            out[3] = (uint32_t)(image->handle >> 32);
            memcpy(out + 4, image->desc, sizeof(image->desc));
        }
        pthread_mutex_unlock(&scanout_lock);
    }
    if (!status && !image) {
        struct virgl_renderer_resource_info info = {0};
        int info_rc = virgl_renderer_resource_get_info(id, &info);
        if (info_rc || !info.tex_id) {
            status = ENOTSUP;
            ps5log("gpud scanout export get_info refusal res=%u rc=%d tex=%u", id, info_rc, info.tex_id);
        }
        if (!status) {
            struct ps5wl_mesa_scanout_export payload = {0};
            struct mesa_glinterop_export_in in = {
                .version = MESA_GLINTEROP_EXPORT_IN_VERSION,
                .target = GL_TEXTURE_2D, .obj = info.tex_id,
                .access = MESA_GLINTEROP_ACCESS_READ_ONLY,
                .out_driver_data_size = sizeof(payload),
                .out_driver_data = &payload,
            };
            struct mesa_glinterop_export_out exported = {
                .version = MESA_GLINTEROP_EXPORT_OUT_VERSION,
            };
            /* Export the reserved texture on a helper even if several
             * live peers can name it. Old native bindings or published
             * compositor tickets still require the audited ctx0 path. */
            const bool lend = !res->external_alias && !res->retained_bindings;
            bool available = true;
            int rc = MESA_GLINTEROP_UNSUPPORTED;
            res->scanout_exports_inflight++;
            if (lend) {
                res->native_access = true;
                virgl_end();
                virgl_renderer_gl_context helper = virgl_renderer_gl_helper_begin();
                if (helper) {
                    rc = MesaGLInteropEGLExportObject(eglGetCurrentDisplay(),
                               eglGetCurrentContext(), &in, &exported);
                    virgl_renderer_gl_helper_end(helper);
                }
                virgl_begin_guest();
                available = helper != NULL;
            } else {
                virgl_renderer_force_ctx_0();
                rc = MesaGLInteropEGLExportObject(eglGetCurrentDisplay(),
                           eglGetCurrentContext(), &in, &exported);
            }
            if (!available) {
                status = ENODEV;
            } else if (res->retiring || res->backing_busy) {
                status = EBUSY; /* a retire request overtook ticket preparation */
            } else if (rc != MESA_GLINTEROP_SUCCESS ||
                       exported.out_driver_data_written != sizeof(payload) ||
                       !payload.ticket) {
                /* Zink refuses with a reason payload (no ticket): why bits,
                 * target, format, tiling, layout, usage, flags, alignment,
                 * planes, size, slice VA. A Mesa log never reaches the
                 * console collector, so report it here. */
                ps5log("gpud scanout export Mesa refusal res=%u tex=%u bind=%#x interop_rc=%d written=%u "
                       "why=%#x target=%u format=%u tiling=%u layout=%u usage=%#x flags=%#x "
                       "align=%u planes=%u %ux%u slice=%#x create_why=%#x seen_format=%u seen_usage=%#x seen_flags=%#x",
                       id, info.tex_id, res->bind, rc, (unsigned)exported.out_driver_data_written,
                       payload.words[1], payload.words[2], payload.words[3], payload.words[4],
                       payload.words[5], payload.words[6], payload.words[7], payload.words[8],
                       payload.words[9], payload.words[10], payload.words[11], payload.words[12],
                       payload.words[13], payload.words[14], payload.words[15], payload.words[16]);
                status = ENOTSUP;
            } else if (!payload.words[0] && !payload.words[1]) {
                status = EPROTO;
            } else if (payload.words[22] == PS5WL_SCANOUT_STORAGE_WINDOW &&
                       (!res->storage ||
                        ((uint64_t)payload.words[1] << 32 | payload.words[0]) != (uintptr_t)gpud_guest_map_va(res->storage) ||
                        ((uint64_t)payload.words[3] << 32 | payload.words[2]) != gpud_guest_map_bytes(res->storage))) {
                status = EPROTO;
            } else if ((payload.words[11] != VK_FORMAT_R8G8B8A8_UNORM &&
                        payload.words[11] != VK_FORMAT_B8G8R8A8_UNORM) ||
                       payload.words[5] != res->width ||
                       payload.words[6] != res->height ||
                       payload.words[7] != res->depth ||
                       payload.words[8] != 1 || payload.words[9] != 1 ||
                       payload.words[10] != 1 ||
                       !(payload.words[12] & VK_IMAGE_USAGE_SAMPLED_BIT) ||
                       !(payload.words[13] & VK_IMAGE_CREATE_ALIAS_BIT) ||
                       payload.words[14] != VK_IMAGE_TILING_OPTIMAL ||
                       payload.words[17] != 1 ||
                       (payload.words[22] != 1 && payload.words[22] != PS5WL_SCANOUT_STORAGE_WINDOW)) {
                status = EPROTO;
            } else {
                image = calloc(1, sizeof(*image));
                if (!image) {
                    status = ENOMEM;
                } else {
                    image->owner = c;
                    image->resource_id = id;
                    image->resource_serial = res->serial;
                    image->mesa_ticket = payload.ticket;
                    image->core_ref = true;
                    memcpy(image->desc, payload.words, sizeof(image->desc));
                    if (payload.words[22] == PS5WL_SCANOUT_STORAGE_WINDOW) {
                        image->storage_va = gpud_guest_map_va(res->storage);
                        image->storage_bytes = (size_t)gpud_guest_map_bytes(res->storage);
                    }
                    pthread_mutex_lock(&scanout_lock);
                    if (scanout_count == PS5WL_SCANOUT_MAX ||
                        scanout_generation == UINT64_MAX >> 16 ||
                        (scanout_worker_stop && scanout_worker_started)) {
                        status = EBUSY;
                    } else {
                        if (!scanout_worker_started) {
                            int err = pthread_create(&scanout_worker, NULL,
                                                     scanout_reap_main, NULL);
                            if (err) status = err;
                            else scanout_worker_started = true;
                        }
                        if (!status) {
                            image->handle = (++scanout_generation << 16) | 1u;
                            image->next = scanout_live;
                            scanout_live = image;
                            scanout_count++;
                            res->external_alias = true;
                            virgl_make_shared(res);
                            out[0] = 0;
                            out[1] = PS5WL_SCANOUT_DESC_WORDS + 2;
                            out[2] = (uint32_t)image->handle;
                            out[3] = (uint32_t)(image->handle >> 32);
                            memcpy(out + 4, image->desc, sizeof(image->desc));
                        }
                    }
                    pthread_mutex_unlock(&scanout_lock);
                    if (status) {
                        free(image);
                    }
                }
            }
            if (status && payload.ticket) {
                virgl_end();
                scanout_mesa_release(payload.ticket);
                virgl_begin_guest();
            }
            res->scanout_exports_inflight--;
            if (lend) virgl_end_resource_access(res);
        }
    }
    virgl_end();
    return status;
}

#endif
#ifdef PS5WL_PS5
/* The SDK's available-flexible query did not change after touched SHM_ANON
 * allocations. Inspect only our own VM map on refusal; DEFAULT/SWAP map
 * spans include anonymous and SHM, while direct PHYS mappings are excluded.
 * This is a mapped-byte observation, not a claim about SDK quota remaining. */
static struct {
    uint64_t sampled_ms, bytes;
    int status;
    bool sampled;
} virgl_flexible_map;

static void virgl_sample_flexible_map(void)
{
    uint64_t now = now_ms();
    if (virgl_flexible_map.sampled && now - virgl_flexible_map.sampled_ms < 1000)
        return;
    virgl_flexible_map.sampled = true;
    virgl_flexible_map.sampled_ms = now;
    virgl_flexible_map.status = ENOENT;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, getpid()};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0)) {
        virgl_flexible_map.status = errno;
        return;
    }
    if (!size || size > SIZE_MAX / 2) return;
    size += size / 2; /* account for map growth between the two sysctl calls */
    char *entries = malloc(size);
    if (!entries) {
        virgl_flexible_map.status = ENOMEM;
        return;
    }
    if (sysctl(mib, 4, entries, &size, NULL, 0)) {
        virgl_flexible_map.status = errno;
        free(entries);
        return;
    }
    uint64_t total = 0;
    size_t offset = 0;
    while (offset < size) {
        if (size - offset < offsetof(struct kinfo_vmentry, kve_path)) break;
        const struct kinfo_vmentry *entry = (const void *)(entries + offset);
        if (entry->kve_structsize < (int)offsetof(struct kinfo_vmentry, kve_path) ||
            (size_t)entry->kve_structsize > size - offset ||
            entry->kve_end < entry->kve_start) break;
        if (entry->kve_type == KVME_TYPE_DEFAULT || entry->kve_type == KVME_TYPE_SWAP) {
            uint64_t span = entry->kve_end - entry->kve_start;
            if (UINT64_MAX - total < span) break;
            total += span;
        }
        offset += entry->kve_structsize;
    }
    if (offset == size) {
        virgl_flexible_map.bytes = total;
        virgl_flexible_map.status = 0;
    } else {
        virgl_flexible_map.status = EPROTO;
    }
    free(entries);
}
#endif

#ifndef PS5WL_PS5
/* FreeBSD/native VM compatibility only. The PS5 neither allocates staging
 * nor accepts any of these copy-based vtest operations. */
static uint32_t virgl_attach_backing(struct client *c, uint32_t id, uint64_t size)
{
    if (!c->virgl_ctx) return EINVAL;
    virgl_begin();
    struct gpud_virgl_resource *res = virgl_owned(c, id);
    virgl_wait_shared_use(res, VIRGL_CTX0);
    const char *stage = "ok";
    int os_errno = 0;
    int rc = 0;
    if (!size || size > VIRGL_BACKING_RESOURCE_MAX) {
        rc = EINVAL;
        stage = "size";
    } else if (!res) {
        rc = ENOENT;
        stage = "resource";
    } else if (res->venus_import || res->blob_size) {
        rc = EINVAL;
        stage = "not-private";
    } else if (res->backing_attached) {
        rc = EEXIST;
        stage = "duplicate";
    } else if (virgl_backing_bytes > VIRGL_BACKING_TOTAL_MAX - size) {
        rc = ENOMEM;
        stage = "quota";
    } else {
        GPUD_PF_START(at);
        void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANON, -1, 0);
        GPUD_PF_END(GPUD_BLOB_MAP, at, gpud_pf_request(), gpud_pf_pair(id, memory != MAP_FAILED), size);
        if (memory == MAP_FAILED) {
            rc = ENOMEM;
            os_errno = errno;
            stage = "mmap";
        } else {
            res->staging = (struct iovec){.iov_base = memory, .iov_len = size};
            rc = virgl_renderer_resource_attach_iov(id, &res->staging, 1);
            if (rc) {
                stage = "renderer";
                munmap(memory, size);
                res->staging = (struct iovec){0};
            } else {
                res->backing_attached = true;
                virgl_backing_bytes += size;
            }
        }
    }
    if (rc)
        sync_trace("virgl backing reject ctx=%u id=%u requested=%llu live=%llu limit=%llu stage=%s status=%d os_errno=%d",
                   c->virgl_ctx, id, (unsigned long long)size,
                   (unsigned long long)virgl_backing_bytes,
                   (unsigned long long)VIRGL_BACKING_TOTAL_MAX, stage, rc, os_errno);
    virgl_end();
    return rc < 0 ? -rc : rc;
}

static uint32_t virgl_detach_owned_backing(struct client *c, uint32_t id)
{
    if (!c->virgl_ctx) return EINVAL;
    virgl_begin();
    struct gpud_virgl_resource *res = virgl_owned(c, id);
    virgl_wait_shared_use(res, VIRGL_CTX0);
    uint32_t rc = !res ? ENOENT : !res->backing_attached ? EINVAL : 0;
    if (!rc) rc = virgl_detach_backing(res, false);
    virgl_end();
    return rc;
}

/* The core/guest stream driver must PUSH before TO_HOST and PULL after the
 * FROM_HOST fence. Never expose an attached iov as if it mapped guest RAM. */
static uint32_t virgl_staging_push(struct client *c, const uint32_t *p)
{
    if (!c->virgl_ctx) return EINVAL;
    const uint64_t offset = u64(p + 1);
    const uint32_t bytes = p[3];
    virgl_begin();
    struct gpud_virgl_resource *res = virgl_owned(c, p[0]);
    virgl_wait_shared_use(res, VIRGL_CTX0);
    uint32_t rc = !res || !res->backing_attached ? ENOENT :
                  offset > res->staging.iov_len ||
                  bytes > res->staging.iov_len - offset ? EINVAL : 0;
    if (!rc && bytes) memcpy((char *)res->staging.iov_base + offset, p + 4, bytes);
#ifdef PS5WL_PS5
    if (capture && !rc && bytes)
        ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_BACKING_BYTES,
                             VCMD_RESOURCE_STAGING_PUSH, PS5WL_GPU_TRACE_TO_GPUD,
                             p[0], offset, (char *)res->staging.iov_base + offset,
                             bytes, NULL, 0);
#endif
    virgl_end();
    return rc;
}
#if defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING
int gpud_vtest_replay_staging_write(uint32_t id, uint64_t offset,
                                   const void *bytes, size_t length)
{
    if (!id || !length || !bytes) return -EINVAL;
    virgl_begin();
    struct gpud_virgl_resource *res = virgl_resources ?
        util_hash_table_get(virgl_resources, virgl_key(id)) : NULL;
    const uint64_t generation = res ? res->serial : 0;
    while (res && res->serial == generation && virgl_resource_in_native_use(res)) {
        virgl_wait_for_native_access(virgl_access_waiters(res), VIRGL_CTX0);
        res = util_hash_table_get(virgl_resources, virgl_key(id));
    }
    if (res && res->serial != generation) res = NULL;
    int rc = !res || !res->backing_attached || !res->staging.iov_base ?
             -ENOENT : offset > res->staging.iov_len ||
             length > res->staging.iov_len - offset ? -ERANGE : 0;
    if (!rc) memcpy((char *)res->staging.iov_base + offset, bytes, length);
    virgl_end();
    return rc;
}
#endif
/* Native VM compatibility: discard clean staging pages after the renderer
 * consumes a TO_HOST transfer and the matching fence completes.
 * The PS5 route never compiles this copy-based path. Caller holds virgl_lock. */
static uint32_t virgl_staging_release_locked(struct client *c, uint32_t id,
                                             uint64_t offset, uint64_t bytes)
{
    if (!c->virgl_ctx) return EINVAL;
    struct gpud_virgl_resource *res = virgl_owned(c, id);
    virgl_wait_shared_use(res, VIRGL_CTX0);
    if (!res || !res->backing_attached || res->venus_import || res->blob_size)
        return ENOENT;
    if (!bytes || bytes > VIRGL_BACKING_RESOURCE_MAX ||
        offset > res->staging.iov_len || bytes > res->staging.iov_len - offset)
        return EINVAL;
    static size_t page_size;
    if (!page_size) {
        long size = sysconf(_SC_PAGESIZE);
        if (size <= 0 || ((size_t)size & ((size_t)size - 1)))
            return EINVAL;
        page_size = (size_t)size;
    }
    uintptr_t base = (uintptr_t)res->staging.iov_base;
    if (offset > UINTPTR_MAX - base || bytes > UINTPTR_MAX - base - offset ||
        base + offset > UINTPTR_MAX - (page_size - 1))
        return EINVAL;
    uintptr_t first = base + (uintptr_t)offset;
    uintptr_t last = first + (uintptr_t)bytes;
    uintptr_t whole_first = (first + page_size - 1) & ~(page_size - 1);
    uintptr_t whole_last = last & ~(page_size - 1);
    if (whole_last <= whole_first) return 0;
    return madvise((void *)whole_first, whole_last - whole_first, MADV_FREE) ?
           (uint32_t)errno : 0;
}

static uint32_t virgl_staging_release(struct client *c, const uint32_t *p)
{
    virgl_begin();
    uint32_t rc = virgl_staging_release_locked(c, p[0], u64(p + 1), p[3]);
    if (rc)
        sync_trace("virgl staging release refused ctx=%u id=%u offset=%llu bytes=%u status=%u",
                   c->virgl_ctx, p[0], (unsigned long long)u64(p + 1), p[3], rc);
    virgl_end();
    return rc;
}

static bool virgl_staging_pull(struct client *c, uint32_t cmd, const uint32_t *p)
{
    if (!c->virgl_ctx) return false;
    const uint64_t offset = u64(p + 1);
    const uint32_t bytes = p[3];
    uint8_t *copy = NULL;
    size_t scratch = bytes;
    virgl_begin();
    struct gpud_virgl_resource *res = virgl_owned(c, p[0]);
    virgl_wait_shared_use(res, VIRGL_CTX0);
    uint32_t rc = !res || !res->backing_attached ? ENOENT :
                  bytes > VIRGL_STAGING_MAX || offset > res->staging.iov_len ||
                  bytes > res->staging.iov_len - offset ? EINVAL : 0;
    if (!rc && bytes) {
        copy = malloc(scratch); /* Slow guest must not hold the renderer lock. */
        if (!copy) rc = ENOMEM;
        if (!rc) memcpy(copy, (char *)res->staging.iov_base + offset, scratch);
    }
    virgl_end();
    uint32_t h[3] = {1 + (!rc ? (bytes + 3u) / 4u : 0), cmd, rc};
    GPUD_PF_START(at);
    bool ok = output(c->fd, h, sizeof(h));
    for (size_t sent = 0; ok && !rc && sent < bytes;) {
        size_t chunk = bytes - sent < scratch ? bytes - sent : scratch;
        if (sent) {
            /* This worker owns this client's reference for the whole PULL;
             * other clients cannot destroy the last reference underneath it. */
            virgl_begin();
            virgl_wait_shared_use(res, VIRGL_CTX0);
            memcpy(copy, (char *)res->staging.iov_base + offset + sent, chunk);
            virgl_end();
        }
        ok = output(c->fd, copy, chunk);
        sent += chunk;
    }
    GPUD_PF_END(GPUD_VTEST_TX_BYTES, at, gpud_pf_request(), sizeof(h) + (!rc ? bytes : 0), ok);
    free(copy);
    if (ok && !rc && bytes) {
        /* PULL's bytes are no longer needed only AFTER every byte was sent. */
        virgl_begin();
        uint32_t discard = virgl_staging_release_locked(c, p[0], offset, bytes);
        if (discard)
            sync_trace("virgl staging PULL release refused ctx=%u id=%u offset=%llu bytes=%u status=%u",
                       c->virgl_ctx, p[0], (unsigned long long)offset, bytes, discard);
        virgl_end();
    }
    return ok;
}

#endif

#ifdef PS5WL_PS5
/* Log each failed GET/PUT even when general Mesa stderr forwarding is disabled. */
static void gpud_transfer_note(const char *why, struct client *c, uint32_t cmd, const uint32_t *p, uint32_t n,
                               uint32_t layout_rc, uint32_t layout_bytes, int renderer_rc)
{
    static unsigned logged;
    if (logged >= 300) return;
    logged++;
    ps5log("gpud transfer %s failed: %s ctx=%u name=%.40s words=%u res=%u level=%u stride=%u layer_stride=%u box=%u,%u,%u %ux%ux%u bytes=%u layout_rc=%u layout_bytes=%u renderer_rc=%d",
           cmd == VCMD_TRANSFER_GET ? "GET" : "PUT", why, c->virgl_ctx, c->name, n,
           n > 0 ? p[0] : 0, n > 1 ? p[1] : 0, n > 2 ? p[2] : 0, n > 3 ? p[3] : 0, n > 4 ? p[4] : 0, n > 5 ? p[5] : 0,
           n > 6 ? p[6] : 0, n > 7 ? p[7] : 0, n > 8 ? p[8] : 0, n > 9 ? p[9] : 0, n > 10 ? p[10] : 0,
           layout_rc, layout_bytes, renderer_rc);
}
#define TRANSFER_NOTE(why, lrc, lbytes, rrc) gpud_transfer_note((why), c, cmd, p, n, (lrc), (lbytes), (rrc))
#else
#define TRANSFER_NOTE(why, lrc, lbytes, rrc) ((void)0)
#endif

static bool virgl_transfer_result(struct client *c, uint32_t cmd, int status, const void *buffer, uint32_t bytes)
{
    if (!c->transfer_status_enabled && status)
        return false; /* legacy vtest GET has no error framing */
    if (c->transfer_status_enabled) {
        uint32_t wire_status = status;
#ifdef PS5WL_PS5
        capture_reply(c, cmd, &wire_status, sizeof(wire_status), status ? NULL : buffer,
                      status ? 0 : bytes);
#endif
        if (!output(c->fd, &wire_status, sizeof(wire_status)))
            return false;
    } else if (cmd == VCMD_TRANSFER_GET) {
#ifdef PS5WL_PS5
        capture_reply(c, cmd, NULL, 0, buffer, bytes);
#endif
    }
    if (cmd != VCMD_TRANSFER_GET || status)
        return true;
    GPUD_PF_START(at);
    bool ok = output(c->fd, buffer, bytes);
    GPUD_PF_END(GPUD_VTEST_TX_BYTES, at, gpud_pf_request(), bytes, ok);
    return ok;
}

static bool virgl_transfer(struct client *c, uint32_t cmd, uint32_t *p, uint32_t n)
{
    if (!c->virgl_ctx || n < 11 || (cmd == VCMD_TRANSFER_GET && n != 11)) {
        TRANSFER_NOTE(!c->virgl_ctx ? "connection has no virgl context" : "bad word count", 0, 0, 0);
        return virgl_transfer_result(c, cmd, EINVAL, NULL, 0);
    }
    uint32_t bytes = p[10];
    if (!bytes || bytes > MAX_WORDS * 4 ||
        (cmd == VCMD_TRANSFER_PUT && n != 11 + (bytes + 3u) / 4u)) {
        TRANSFER_NOTE(!bytes ? "zero bytes" : bytes > MAX_WORDS * 4 ? "bytes over the wire limit" : "PUT payload size mismatch", 0, 0, 0);
        return virgl_transfer_result(c, cmd, EINVAL, NULL, 0);
    }
#if PS5WL_GPUD_RES_TRACE
    /* the core's own transfers (a guest's TRANSFER_TO_HOST_3D / FROM_HOST_3D): p = [res, level, stride, layer_stride, x, y, z, w, h, d, bytes] */
    RES_TRACE_W(c, res_watch_is(NULL, p[0]), GPUD_RES_VTEST, "xfer op=VTEST_%s res=%u lvl=%u box=%u,%u,%u+%ux%ux%u stride=%u layer_stride=%u bytes=%u", cmd == VCMD_TRANSFER_PUT ? "PUT" : "GET", p[0], p[1], p[4], p[5], p[6],
                p[7], p[8], p[9], p[2], p[3], bytes);
#endif
    void *buffer = cmd == VCMD_TRANSFER_PUT ? (void *)(p + 11) : malloc(bytes);
    if (!buffer) { TRANSFER_NOTE("out of memory", 0, 0, 0); return virgl_transfer_result(c, cmd, ENOMEM, NULL, 0); }
    struct iovec iov = {.iov_base = buffer, .iov_len = bytes};
    uint32_t layout[] = {p[0], p[1], p[4], p[5], p[6], p[7], p[8], p[9], p[2], p[3]};
    uint32_t size[6] = {0};
    struct virgl_box box = {
        .x = p[4], .y = p[5], .z = p[6], .w = p[7], .h = p[8], .d = p[9],
    };
    virgl_begin_guest();
    struct gpud_virgl_resource *res = virgl_owned(c, p[0]);
    virgl_wait_shared_use(res, VIRGL_GUEST);
    struct gpud_virgl_resource shape;
    virgl_layout(virgl_import_shape(res, &shape), layout, size);   /* an imported Venus image: its typed shape */
    bool ok = !size[0] && bytes == size[1];
    if (!ok) TRANSFER_NOTE(size[0] ? "resource layout refused (unknown/foreign resource or bad box)" : "requested bytes differ from the layout size", size[0], size[1], 0);
    if (ok) {
        c->virgl_native_dirty = true;
        c->virgl_work_seq++;
        /* Transfers have one explicit operand. The connection's attachment
         * pins its generation until that native use returns. */
        const bool lend = !res->external_alias && !res->retained_bindings &&
            !res->blob_size && !res->retiring && !res->backing_attached &&
            !res->backing_busy && !res->scanout_exports_inflight;
        if (lend) {
            res->native_access = true;
            c->virgl_submitting = true;
            virgl_unlock_armed = true;
        }
        int rc = cmd == VCMD_TRANSFER_GET ?
            virgl_renderer_transfer_read_iov(p[0], c->virgl_ctx, p[1], p[2], p[3], &box, 0, &iov, 1) :
            virgl_renderer_transfer_write_iov(p[0], c->virgl_ctx, p[1], p[2], p[3], &box, 0, &iov, 1);
        if (lend) {
            virgl_unlock_armed = false;
            c->virgl_submitting = false;
            virgl_signal_native_waiters(&c->virgl_submit_waiters);
            virgl_end_resource_access(res);
        }
        ok = rc == 0;
        if (!ok) TRANSFER_NOTE("vrend refused the transfer (context in error / no iov / bad box)", size[0], size[1], rc);
    }
    virgl_end();
    int status = ok ? 0 : EINVAL;
    bool replied = virgl_transfer_result(c, cmd, status,
                                         cmd == VCMD_TRANSFER_GET && ok ? buffer : NULL,
                                         cmd == VCMD_TRANSFER_GET && ok ? bytes : 0);
    if (!replied) TRANSFER_NOTE("reply write to the core failed", size[0], size[1], status);
    if (cmd == VCMD_TRANSFER_GET) free(buffer);
    return replied;
}
#endif
#ifdef PS5WL_GPUD
/* Issues the fence a run of queued submits left pending (virgl_submit): called whenever the request after a submit is not another SUBMIT_CMD2 (or
 * not there), before the connection waits or runs anything else, so a sync point is never held back by deferral. */
static void virgl_fence_flush_deferred(struct client *c)
{
    if (!atomic_load(&c->deferred_fence)) return;
    virgl_begin_guest();
    const uint64_t fence = atomic_exchange(&c->deferred_fence, 0);
    if (!fence) {
        virgl_end();
        return;
    }
#if PS5WL_GPUD_PHASE_HIST
    atomic_fetch_add_explicit(&ph_fence_idle_flush, 1, memory_order_relaxed);
#endif
    const int rc = virgl_renderer_context_create_fence(c->virgl_ctx, 0, 0, fence);
    virgl_end();
    if (rc) {          /* no fence will follow: complete what is pending, as a rejected batch does */
        sync_trace("virgl deferred fence refused ctx=%u fence=%llu rc=%d", c->virgl_ctx, (unsigned long long)fence, rc);
        virgl_write_context_fence(NULL, c->virgl_ctx, 0, UINT64_MAX);
    }
}

static bool virgl_make_query_pipe(struct client *c)
{
    int fds[2];
    if (pipe(fds)) return false;
    for (unsigned i = 0; i < 2; ++i) {
        if (fcntl(fds[i], F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(fds[i], F_SETFL, O_NONBLOCK) < 0) {
            close(fds[0]);
            close(fds[1]);
            return false;
        }
    }
    c->virgl_query_wake[0] = fds[0];
    c->virgl_query_wake[1] = fds[1];
    return true;
}

static void virgl_wake_queries(const uint32_t *ids, size_t count)
{
    if (!count) return;
    GPUD_PF_LOCK(&clients_lock, GPUD_LOCK_CLIENTS, 0);
    for (size_t i = 0; i < count; ++i) {
        for (struct client *c = clients; c; c = c->next) {
            if (c->virgl_ctx != ids[i]) continue;
            const char byte = 1;
            ssize_t rc;
            GPUD_PF_START(at);
            do { rc = write(c->virgl_query_wake[1], &byte, 1); } while (rc < 0 && errno == EINTR);
            GPUD_PF_END(GPUD_VIRGL_QUERY_PIPE, at, ids[i], 0, rc == 1);
            break; /* EAGAIN means the owner already has a wake to drain */
        }
    }
    GPUD_PF_UNLOCK(&clients_lock, GPUD_LOCK_CLIENTS);
}

/* The owner's poll of its query-gated fences touches nothing of its connection's resources but the context's own query objects (glGetQueryObject) and the guest buffers the
 * results are copied into, so it reserves those buffers (vrend names them: patch 0181), when another connection shares them, and not every resource the connection shares.
 * The shared set is the frame buffers and window pixmaps a compositor imports from its clients: reserving all of them made the poll wait for the whole submit of a game that
 * draws into one (and the game's next submit wait for the poll).  A result buffer only this connection uses is protected as before by virgl_submitting (virgl_attach_ref
 * refuses to share it while the owner's access set is in use).  More result buffers than VIRGL_QUERY_CLAIM_MAX: reserve everything, as before.
 * Returns false, reserving nothing, when another connection is inside a submit on a result buffer the two share. */
#define VIRGL_QUERY_CLAIM_MAX 8
static bool virgl_claim_query_resources(struct client *c, struct gpud_virgl_resource **claimed, unsigned *n, bool *wide)
{
    uint32_t ids[VIRGL_QUERY_CLAIM_MAX];
    const unsigned want = virgl_renderer_context_query_resources(c->virgl_ctx, ids, VIRGL_QUERY_CLAIM_MAX);
    *n = 0;
    *wide = want > VIRGL_QUERY_CLAIM_MAX;
    if (*wide) return true;
    for (unsigned i = 0; i < want; i++) {
        struct virgl_ref *ref = virgl_owned_ref(c, ids[i]);
        if (!ref || !ref->shared_link) continue;
        struct gpud_virgl_resource *res = ref->resource;
        if (virgl_resource_in_native_use(res) || res->backing_busy) return false;
        claimed[(*n)++] = res;
    }
    for (unsigned i = 0; i < *n; i++) *virgl_access_owner(claimed[i]) = c;
    return true;
}

static void virgl_release_query_resources(struct client *c, struct gpud_virgl_resource **claimed, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        struct client **owner = virgl_access_owner(claimed[i]);
        if (*owner == c) {
            *owner = NULL;
            virgl_signal_native_waiters(virgl_access_waiters(claimed[i]));
        }
    }
}

/* The owner's poll joins the queue for the renderer lock this long before it gives up and retries (a try-lock fails whenever anyone is queued, and under a game's load that
 * was a quarter of the polls: each then waited a retry of 1 ms or more).  Short, because the thread is the connection's owner: its requests wait behind the poll. */
#define VIRGL_QUERY_POLL_WAIT_MS 2
static bool virgl_poll_client_queries(struct client *c, bool *retry, bool *peer_busy)
{
    char buf[32];
    ssize_t rc;
    GPUD_PF_START(at);
    do { rc = read(c->virgl_query_wake[0], buf, sizeof(buf)); } while (rc > 0 || (rc < 0 && errno == EINTR));
    GPUD_PF_END(GPUD_VIRGL_QUERY_PIPE, at, c->virgl_ctx, 1, 0);
    bool serviced = true;
    virgl_owner_enter(c);
    if (c->virgl_ctx) {
        virgl_fence_flush_deferred(c);
        if (!virgl_enter_for(true, false, VIRGL_QUERY_POLL_WAIT_MS)) {
            serviced = false;
            goto out;
        }
        struct gpud_virgl_resource *claimed[VIRGL_QUERY_CLAIM_MAX];
        unsigned nclaimed = 0;
        bool wide = false;
        if (!virgl_claim_query_resources(c, claimed, &nclaimed, &wide) || (wide && virgl_shared_blocker(c))) {
            *retry = true;
            *peer_busy = true;   /* another connection is inside a submit on a resource this poll needs: it lets go when that submit ends */
            virgl_end();
            goto out;
        }
        /* A foreign BACKING proof must not bind this context while it
         * owns a native query span. Query bytes are copied after reacquire. */
        c->virgl_submitting = true;
        if (wide) virgl_claim_shared(c, false);
        virgl_unlock_armed = true;
        *retry = virgl_renderer_poll_context_query_fences(c->virgl_ctx);
        virgl_unlock_armed = false;
        c->virgl_submitting = false;
        if (wide) virgl_release_shared(c);
        else virgl_release_query_resources(c, claimed, nclaimed);
        virgl_signal_native_waiters(&c->virgl_submit_waiters);
        virgl_end();
    }
out:
    virgl_owner_leave(c);
    return serviced;
}

/* Caller holds virgl_lock: a second virgl context now exists, so every fence another connection left deferred is issued (fence +
 * glFlush) before the new context can run anything. The fences are collected under clients_lock and issued after it is dropped (the
 * retire callback takes clients_lock). */
static void virgl_flush_all_deferred_locked(const struct client *except)
{
again:;
    struct client *busy = NULL;
    struct { uint32_t ctx; uint64_t fence; struct client *owner; } todo[MAX_CLIENTS];
    unsigned n = 0;
    pthread_mutex_lock(&clients_lock);
    for (struct client *o = clients; o && n < MAX_CLIENTS; o = o->next) {
        if (o == except || !o->virgl_ctx || !atomic_load(&o->deferred_fence)) continue;
        /* A connection's context is current on its owner thread only while that thread holds virgl_owner_lock (virgl_owner_enter): a lock we cannot take means the context is in
         * use, and its fence is issued when the owner is between requests. */
        if (pthread_mutex_trylock(&o->virgl_owner_lock)) { busy = o; continue; }
        const uint64_t fence = atomic_exchange(&o->deferred_fence, 0);
        if (!fence) { pthread_mutex_unlock(&o->virgl_owner_lock); continue; }
        todo[n].ctx = o->virgl_ctx; todo[n].fence = fence; todo[n].owner = o; n++;
    }
    pthread_mutex_unlock(&clients_lock);
    for (unsigned i = 0; i < n; i++) {
        const int rc = virgl_renderer_context_create_fence(todo[i].ctx, 0, 0, todo[i].fence);
        if (rc) {
            sync_trace("virgl deferred fence refused ctx=%u fence=%llu rc=%d", todo[i].ctx, (unsigned long long)todo[i].fence, rc);
            virgl_write_context_fence(NULL, todo[i].ctx, 0, UINT64_MAX);
        }
    }
    if (n) {
        /* vrend bound those contexts on this thread: free the last before an owner can run (its context may not be current on two threads) */
        virgl_unbind_current();
        for (unsigned i = 0; i < n; i++)
            pthread_mutex_unlock(&todo[i].owner->virgl_owner_lock);
    }
    if (busy) {
        virgl_end();                 /* the busy owner is in a request: let it finish it, without the lock */
        usleep(200);
        virgl_begin_guest();
        goto again;
    }
}
/* True when the next request of this connection is already in the socket buffer and is a SUBMIT_CMD2. */
static bool virgl_next_request_is_submit(const struct client *c)
{
    uint32_t next[2];
    const ssize_t n = recv(c->fd, next, sizeof(next), MSG_PEEK | MSG_DONTWAIT);
    return n == (ssize_t)sizeof(next) && next[1] == VCMD_SUBMIT_CMD2;
}
#endif
#ifdef PS5WL_GPUD
#if PS5WL_GPUD_SLOW_REQUEST
static uint64_t slow_now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
/* A SUBMIT_CMD2 that held the renderer for 250 ms or more: how much of it was shader compiles, program links, and draws (a draw is where
 * Zink builds the pipeline it needs), so a stall can be told from one program that is slow to compile from many that are not. */
static void slow_submit_detail(const struct client *c, uint32_t words, uint64_t wall_ns)
{
    struct virgl_submit_stats st;
    virgl_renderer_submit_stats_take(&st);
#if PS5WL_GPUD_PHASE_HIST
    atomic_fetch_add_explicit(&ph_gl_submits, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_submit_ns, wall_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_draw_n, st.draw_n, memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_draw_ns, st.draw_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_gldraw_ns, st.gl_draw_ns, memory_order_relaxed);
    for (unsigned i = 0; i < 6; i++) atomic_fetch_add_explicit(&ph_gl_sec_ns[i], st.sec_ns[i], memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_shader_n, st.shader_n, memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_shader_ns, st.shader_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_link_n, st.link_n, memory_order_relaxed);
    atomic_fetch_add_explicit(&ph_gl_link_ns, st.link_ns, memory_order_relaxed);
#endif
    if (wall_ns < 250000000ull) return;
    /* Mesa counts are process-wide snapshots, not attributable to this
     * context: other Zink/RADV workers may complete writes concurrently. */
    uint64_t zink_delta[5] = {0}, radv_delta[5] = {0};
#if defined(PS5WL_PS5)
    if (zink_cache_profile) {
        uint64_t now[6];
        zink_cache_profile(now);
        for (unsigned i = 0; i < 5; i++) zink_delta[i] = now[i] - zink_cache_before[i];
    }
    if (radv_cache_profile) {
        uint64_t now[5];
        radv_cache_profile(now);
        for (unsigned i = 0; i < 5; i++) radv_delta[i] = now[i] - radv_cache_before[i];
    }
#endif
    ps5log("gpud vtest slow-submit ctx=%u words=%u wall_ms=%llu shaders=%llu/%llu ms links=%llu/%llu ms draws=%llu/%llu ms slow_draws(>=1ms)=%llu/%llu ms max_draw_ms=%llu lock_lends=%u lock_refusals=%u shared_claims=%u wide=%u binary_hit=%llu binary_miss=%llu binary_save=%llu zink_cache_hit/miss/queued/write/fail=%llu/%llu/%llu/%llu/%llu radv_cache_hit/miss/queued/write/fail=%llu/%llu/%llu/%llu/%llu",
           c->ctx, words, (unsigned long long)(wall_ns / 1000000u),
           (unsigned long long)st.shader_n, (unsigned long long)(st.shader_ns / 1000000u),
           (unsigned long long)st.link_n, (unsigned long long)(st.link_ns / 1000000u),
           (unsigned long long)st.draw_n, (unsigned long long)(st.draw_ns / 1000000u),
           (unsigned long long)st.slow_draw_n, (unsigned long long)(st.slow_draw_ns / 1000000u),
           (unsigned long long)(st.max_draw_ns / 1000000u),
           virgl_submit_lock_lends, virgl_submit_lock_refusals,
           virgl_submit_claimed_shared, (unsigned)virgl_submit_was_wide,
           (unsigned long long)st.binary_hit_n, (unsigned long long)st.binary_miss_n,
           (unsigned long long)st.binary_save_n,
           (unsigned long long)zink_delta[0], (unsigned long long)zink_delta[1],
           (unsigned long long)zink_delta[2], (unsigned long long)zink_delta[3],
           (unsigned long long)zink_delta[4], (unsigned long long)radv_delta[0],
           (unsigned long long)radv_delta[1], (unsigned long long)radv_delta[2],
           (unsigned long long)radv_delta[3], (unsigned long long)radv_delta[4]);
}
#endif
#if PS5WL_GPUD_RES_TRACE
/* The transfers of a batch about to run (`gpud res xfer`): the stream is walked only while one of the connection's xfer buckets has a token (gpud_res_trace.h). */
struct res_trace_scan { struct client *c; uint32_t words; };
static void res_trace_xfer(void *ctx, const struct gpud_xfer *x)
{
    static const char *const kind[GPUD_RES_KINDS] = { [GPUD_RES_XFER_COPY] = "copy", [GPUD_RES_XFER_TEX] = "tex", [GPUD_RES_XFER_BUF] = "buf" };
    struct res_trace_scan *s = ctx;
    char text[200];
    const unsigned k = gpud_xfer_kind(x);
    const uint32_t skipped = gpud_res_trace_take(&s->c->res_trace[k], now_ms());

    if (skipped == UINT32_MAX) return;
    gpud_xfer_text(text, sizeof(text), x);
    ps5log("gpud res xfer class=%s ctx=%u name=%.24s %s batch_words=%u skipped=%u", kind[k], s->c->virgl_ctx, s->c->name, text, s->words, skipped);
}
static void virgl_res_trace_submit(struct client *c, const uint32_t *dw, uint32_t words)
{
    struct res_trace_scan s = { c, words };
    const uint64_t now = now_ms();

    if (atomic_load_explicit(&res_watch_live, memory_order_relaxed) != 0) {
        /* every batch is walked while a watched texture lives, so that the views and the framebuffer the connection has set stay known when the bucket has no token; a line is printed only with one */
        char text[960];
        const uint32_t events = gpud_watch_scan_batch(&c->res_watch, res_watch_is, NULL, dw, words, VIRGL_MAX_COMMANDS, text, sizeof(text));

        if (events != 0) {
            const uint32_t skipped = gpud_watch_take(&c->res_watch, now);

            if (skipped != UINT32_MAX)
                ps5log("gpud res watch ctx=%u name=%.24s batch_words=%u events=%u:%s skipped=%u", c->virgl_ctx, c->name, words, events, text, skipped);
        }
    }

    if (!gpud_res_trace_ready(&c->res_trace[GPUD_RES_XFER_COPY], now) && !gpud_res_trace_ready(&c->res_trace[GPUD_RES_XFER_TEX], now) &&
        !gpud_res_trace_ready(&c->res_trace[GPUD_RES_XFER_BUF], now)) return;
    gpud_xfer_scan_batch(dw, words, VIRGL_MAX_COMMANDS, GPUD_RES_TRACE_XFERS, res_trace_xfer, &s);
}
#endif
/* A SUBMIT_CMD2 batch vrend refused: everything that explains it, in four bounded lines (the first eight per connection, then powers of two).  Nothing here may touch the renderer. */
static void virgl_log_rejected(struct client *c, const uint32_t *p, const uint32_t *b, uint32_t batch, uint32_t nbatch, int rc)
{
    const uint32_t *cmd = &p[b[1]];
    const uint32_t words = b[2];
    unsigned k = ++c->reject_diag;
    char msgs[3 * GPUD_DIAG_MSG + 16], hist[160], walk[330], dwords[GPUD_DIAG_DWORDS * 11 + 8];

    if (k > 8 && (k & (k - 1u)) != 0)
        return;
    gpud_msgs_text(msgs, sizeof(msgs), &gpud_vrend_msgs);
    gpud_hist_text(hist, sizeof(hist), &c->submit_hist);
    gpud_walk_text(walk, sizeof(walk), cmd, words, VIRGL_MAX_COMMANDS);
    gpud_dwords_text(dwords, sizeof(dwords), cmd, words);
    sync_trace("virgl submit2 rejected detail ctx=%u client=%.24s renderer_rc=%d words=%u bytes=%u batch=%u/%u cmd_off=%u nsync=%u accepted_before=%llu rejected_dumped=%u",
               c->virgl_ctx, c->name, rc, words, words * 4u, batch, nbatch, b[1], b[4], (unsigned long long)c->submits_ok, k);
    sync_trace("virgl submit2 rejected vrend ctx=%u reason=\"%s\" prior_accepted_note(at ok=%llu)=\"%s\"", c->virgl_ctx, msgs,
               (unsigned long long)c->prior_vrend_at, c->prior_vrend[0] != '\0' ? c->prior_vrend : "(none)");
    sync_trace("virgl submit2 rejected boundaries ctx=%u %s", c->virgl_ctx, walk);
    sync_trace("virgl submit2 rejected split ctx=%u earlier_batches(words/first/rc,newest first)=%s", c->virgl_ctx, hist);
    sync_trace("virgl submit2 rejected dwords ctx=%u first %u of %u: %s", c->virgl_ctx, words < GPUD_DIAG_DWORDS ? words : GPUD_DIAG_DWORDS, words, dwords);
}

static bool virgl_submit(struct client *c, uint32_t *p, uint32_t n)
{
    if (!c->virgl_ctx || !n || p[0] > (n - 1) / 8) CMD_FAIL(c, "submit-bad-args");
    /* A SUBMIT2 starts a new status. Decoder failures are reported to this
     * connection's next 0x109 query, not as socket errors. */
    c->last_submit_status = 0;
    c->last_submit_words = c->last_submit_command = 0;
    c->last_submit_renderer_rc = 0;
    for (uint32_t i = 0; i < p[0]; i++) {
        uint32_t *b = &p[1 + i * 8];
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
        uint64_t trace_end = 0;
#endif
        if (b[0] != VCMD_SUBMIT_CMD2_FLAG_RING_IDX || b[5] || b[6] || b[7] ||
            b[1] > n || b[2] > n - b[1] || b[3] > n || b[4] > (n - b[3]) / 3 ||
            b[4] > LIMIT) CMD_FAIL(c, "submit-bad-batch");
        CLIENT_LOCK(c);
        bool can_submit = c->pending_count < LIMIT && c->fence != UINT64_MAX;
        for (uint32_t j = 0; j < b[4] && can_submit; j++)
            can_submit = valid_sync(c, p[b[3] + j * 3]);
        CLIENT_UNLOCK(c);
        if (!can_submit) CMD_FAIL(c, c->pending_count >= LIMIT ? "submit-pending-limit" : c->fence == UINT64_MAX ? "submit-fence-exhausted" : "submit-sync-invalid");
#ifdef PS5WL_GPU_TIMELINE
        const uint64_t timeline = ps5wl_gpu_timeline_begin();
#endif
#if PS5WL_GPUD_RES_TRACE
        if (b[2]) virgl_res_trace_submit(c, &p[b[1]], b[2]);   /* before the renderer lock: the lines are the connection's own, never held under it */
#endif
        virgl_begin_guest();
#if PS5WL_GPUD_SLOW_REQUEST
        if (b[2]) slow_stage_set(SLOW_VREND_SUBMIT);
#endif
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && defined(PS5WL_PS5)
        struct gpud_submit_pc_request pc_request;
        bool sample = b[2] && gpud_submit_pc_begin(&c->watch->submit_pc, &pc_request);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        struct virgl_submit_stats stats_before;
        virgl_renderer_submit_stats_take(&stats_before);     /* counters of earlier calls on this thread are not this submit's */
#if defined(PS5WL_PS5)
        if (zink_cache_profile) zink_cache_profile(zink_cache_before);
        if (radv_cache_profile) radv_cache_profile(radv_cache_before);
#endif
        const uint64_t submit_t0 = slow_now_ns();
#endif
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
        uint64_t native_pipeline[6];
        bool profile_native = b[2] && radv_profile_submit;
        if (profile_native) {
            memset(native_pipeline, 0, sizeof(native_pipeline));
            radv_profile_submit(native_pipeline);
        }
#endif
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
        if (b[2])
            ph_trace_begin(c->virgl_ctx, c->ctx, VCMD_SUBMIT_CMD2, b[2]);
#endif
        gpud_msgs_clear(&gpud_vrend_msgs);
        int renderer_rc = b[2] ? virgl_submit_cmd_unlocked_compile(c, &p[b[1]], b[2]) : 0;
#ifdef PS5WL_GPU_TIMELINE
        ps5wl_gpu_timeline_record('S', "SUBMIT_CMD2", c->virgl_ctx, b[2], timeline,
                                  __builtin_ia32_rdtsc());
#endif
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
        if (profile_native) {
            radv_profile_submit(NULL);
            ph_pipeline_record(native_pipeline);
        }
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        slow_submit_detail(c, b[2], slow_now_ns() - submit_t0);
#endif
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && defined(PS5WL_PS5)
        if (sample) gpud_submit_pc_end(&c->watch->submit_pc, &pc_request,
                                        c->virgl_ctx, p[b[1]]);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        if (b[2]) slow_stage_set(SLOW_VREND);
#endif
        c->last_submit_words = b[2];
        c->last_submit_command = b[2] ? p[b[1]] : 0;
        c->last_submit_renderer_rc = renderer_rc;
        if (renderer_rc) {
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
            if (b[2])
                trace_end = ph_trace_close();
#endif
            virgl_end();
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
            if (trace_end)
                ph_trace_commit(c->name, trace_end);
#endif
            virgl_log_rejected(c, p, b, i, p[0], renderer_rc);
            gpud_hist_push(&c->submit_hist, b[2], b[2] ? p[b[1]] : 0, renderer_rc);
            c->last_submit_status = renderer_rc < 0 ?
                                    (uint32_t)-(int64_t)renderer_rc : (uint32_t)renderer_rc;
            sync_trace("virgl submit2 rejected ctx=%u words=%u renderer_rc=%d status=%u",
                       c->virgl_ctx, b[2], renderer_rc, c->last_submit_status);
            /* The rejected batch will never run, so no fence of it will ever retire: signal its sync points now.  Whoever
             * waits on them (the guest's fence for this submission) wakes up and finds the error in the next status query
             * instead of waiting forever on a context that is dead (a vrend context error leaves every later submission
             * rejected; the R20 Superposition freeze and every dEQP case after a shader compile error waited exactly so). */
            CLIENT_LOCK(c);
            for (uint32_t j = 0; j < b[4]; j++) {
                const uint32_t *sp = &p[b[3] + j * 3];
                if (valid_sync(c, sp[0]) && c->syncs[sp[0]].value < u64(sp + 1)) c->syncs[sp[0]].value = u64(sp + 1);
            }
            check_waits(c, 0);
            CLIENT_UNLOCK(c);
#if PS5WL_PF
            gpud_pf_submit_batch(c, b, p, 0, 0);
#endif
            return true;
        }
        bool ok = true;
        c->submits_ok++;
        gpud_hist_push(&c->submit_hist, b[2], b[2] ? p[b[1]] : 0, 0);
        if (gpud_vrend_msgs.n != 0) {
            gpud_msgs_text(c->prior_vrend, sizeof(c->prior_vrend), &gpud_vrend_msgs);
            c->prior_vrend_at = c->submits_ok;
        }
        if (b[4]) {
            struct pending *pending = calloc(1, sizeof(*pending) + b[4] * sizeof(struct point));
            if (!pending) { ok = false; c->fail_why = "submit-alloc"; }
            else {
                pending->count = b[4];
                pending->ring = 0;
                pending->fence = ++c->fence;
                pending->submitted_ms = now_ms();
#if PS5WL_GPUD_PHASE_HIST
                pending->submitted_ns = ph_now_ns();
#endif
                for (uint32_t j = 0; j < b[4]; j++) {
                    uint32_t *s = &p[b[3] + j * 3];
                    pending->points[j] = (struct point){s[0], u64(s + 1)};
                }
#if PS5WL_PF
                gpud_pf_submit_batch(c, b, p, 0, pending->fence);
#endif
                CLIENT_LOCK(c);
                pending->next = c->pending;
                c->pending = pending;
                c->pending_count++;
                atomic_fetch_add(&virgl_pending_fences, 1);
                CLIENT_UNLOCK(c);
#if PS5WL_GPUD_SLOW_REQUEST
                slow_stage_set(SLOW_VREND_FENCE);
#endif
                /* Every submit of a queued run but the last leaves its fence to the next one: one flush and one Vulkan submission for the run
                 * instead of one per request (a submit's fence stage was 256 us at the median, 21 submits a frame in Superposition). */
                /* Only while this is the one live virgl context: another context may sample what this one wrote, and across GL contexts
                 * the writer's commands are visible only after its glFlush (the fence creation) ran before the reader's. The check and
                 * the creation of a second context both hold virgl_lock, and creating one flushes what was deferred (see CONTEXT_INIT). */
                const bool sole_context = virgl_contexts_created - virgl_contexts_destroyed == 1;
                if ((i + 1 < p[0] || c->defer_next) && sole_context) {
                    atomic_store(&c->deferred_fence, pending->fence);
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
                    if (!strcmp(c->name, "slow-deferred-fence-transition")) {
                        gpud_note("synthetic guest deferred first fence publication begin");
                        usleep(2000000);
                    }
#endif
                    ok = true;
#if PS5WL_GPUD_PHASE_HIST
                    atomic_fetch_add_explicit(&ph_fence_deferred, 1, memory_order_relaxed);
#endif
                } else {
                    /* A peer can publish while this owner is executing an
                     * unlocked native span. At that transition, issue the
                     * old deferred prefix before the new fence. The new
                     * marker may still cover both if the first fails. */
                    if (!sole_context) {
                        const uint64_t older = atomic_load(&c->deferred_fence);
                        if (older) {
                            const int rc = virgl_renderer_context_create_fence(c->virgl_ctx, 0, 0, older);
                            if (!rc)
                                atomic_store(&c->deferred_fence, 0);
                            else
                                sync_trace("virgl transition fence refused ctx=%u fence=%llu rc=%d",
                                           c->virgl_ctx, (unsigned long long)older, rc);
                        }
                    }
#if PS5WL_GPUD_PHASE_HIST
                    atomic_fetch_add_explicit(&ph_fence_issued, 1, memory_order_relaxed);
#endif
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
                    uint64_t fence_t0 = b[2] ? __builtin_ia32_rdtsc() : 0;
#endif
                    ok = !virgl_issue_owner_fence(c, pending->fence);
                    if (!ok) c->fail_why = "vrend-fence";
                    else atomic_store(&c->deferred_fence, 0);
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
                    if (fence_t0)
                        gst_native(&ph_trace_local, 27, "vrend_create_fence", 0, fence_t0, __builtin_ia32_rdtsc());
#endif
                }
#if PS5WL_GPUD_SLOW_REQUEST
                slow_stage_set(SLOW_VREND);
#endif
                if (!ok) {
                    CLIENT_LOCK(c);
                    c->pending = pending->next;
                    c->pending_count--;
                    atomic_fetch_sub(&virgl_pending_fences, 1);
                    CLIENT_UNLOCK(c);
                    free(pending);
                }
            }
        }
#if PS5WL_PF
        else gpud_pf_submit_batch(c, b, p, 0, 0);
#endif
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
        if (b[2])
            trace_end = ph_trace_close();
#endif
        virgl_end();
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
        if (trace_end)
            ph_trace_commit(c->name, trace_end);
#endif
        if (!ok) return false;
    }
    return true;
}
#endif

static bool submit(struct client *c, uint32_t *p, uint32_t n)
{
#ifdef PS5WL_GPUD
    if (c->virgl_ctx) return virgl_submit(c, p, n);
#endif
    if (!c->ctx || !n || p[0] > (n - 1) / 8) CMD_FAIL(c, "submit-bad-args");
    for (uint32_t i = 0; i < p[0]; i++) {
        uint32_t *b = &p[1 + i * 8];
        if (b[0] != VCMD_SUBMIT_CMD2_FLAG_RING_IDX || b[5] >= 64 || b[6] || b[7] ||
            b[1] > n || b[2] > n - b[1] || b[3] > n || b[4] > (n - b[3]) / 3 || b[4] > LIMIT) CMD_FAIL(c, "submit-bad-batch");
        uint64_t fence = 0;
        if (b[4]) {
            struct pending *pending = calloc(1, sizeof(*pending) + b[4] * sizeof(struct point));
            if (!pending) CMD_FAIL(c, "submit-alloc");
            CLIENT_LOCK(c);
            bool ok = c->pending_count < LIMIT && c->fence != UINT64_MAX;
            pending->count = b[4];
            for (unsigned j = 0; j < b[4]; j++) {
                uint32_t *s = &p[b[3] + j * 3];
                if (!valid_sync(c, s[0])) { ok = false; break; }
                pending->points[j] = (struct point){ s[0], u64(&s[1]) };
            }
            if (ok) {
                fence = pending->fence = ++c->fence;
                pending->next = c->pending;
                if (c->pending) c->pending->newer = pending;
                else c->venus_oldest = pending;
                c->pending = pending;
                c->pending_count++;
                GPUD_PF_LOCK(&idle_lock, GPUD_LOCK_IDLE, (uint32_t)c->capture_id);
                c->idle_oldest = c->venus_oldest->fence;
                c->idle_newest = fence;
                GPUD_PF_UNLOCK(&idle_lock, GPUD_LOCK_IDLE);
            }
            CLIENT_UNLOCK(c);
            if (!ok) { free(pending); CMD_FAIL(c, c->pending_count >= LIMIT ? "submit-pending-limit" : c->fence == UINT64_MAX ? "submit-fence-exhausted" : "submit-sync-invalid"); }
        }
#if PS5WL_PF
        gpud_pf_submit_batch(c, b, p, b[5], fence);
#endif
        if (b[2]) {
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_CORE_SUBMIT);
#endif
            bool submitted = gpud_core_submit(c->ctx, &p[b[1]], b[2] * 4);
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_DISPATCH);
#endif
            if (!submitted) CMD_FAIL(c, "core-submit-refused");
        }
        if (!fence) continue;
        sync_trace_verbose("submit ctx=%u ring=%u fence=%llu points=%u", c->ctx, b[5],
                   (unsigned long long)fence, b[4]);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_CORE_FENCE);
#endif
        bool fenced = gpud_core_fence(c->ctx, 0, b[5], fence);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
        if (!fenced) CMD_FAIL(c, "core-fence-refused");
    }
    return true;
}
/* Lists `o` (allocated by the caller before the resource existed, so listing cannot fail once it does). */
static void owned_link(struct client *c, struct owned *o, uint32_t id, const struct stat *st)
{
    o->id = id;
    o->dev = st->st_dev;
    o->ino = st->st_ino;
    o->client = c;
    CLIENT_LOCK(c);
    GPUD_PF_LOCK(&idle_lock, GPUD_LOCK_IDLE, (uint32_t)c->capture_id);
    struct owned **bucket = idle_bucket(o->dev, o->ino);
    o->indexed_next = *bucket;
    o->indexed_link = bucket;
    if (*bucket) (*bucket)->indexed_link = &o->indexed_next;
    *bucket = o;
    GPUD_PF_UNLOCK(&idle_lock, GPUD_LOCK_IDLE);
    struct owned **mine = &c->owned[id % OWNED_BUCKETS];
    o->next = *mine; *mine = o;
    CLIENT_UNLOCK(c);
}

static bool owned_add(struct client *c, uint32_t id, const struct stat *st)
{
    struct owned *o = calloc(1, sizeof(*o));
    if (o) owned_link(c, o, id, st);
    return o != NULL;
}
static void owned_unindex(struct owned *o)
{
    pthread_mutex_lock(&idle_lock);
    *o->indexed_link = o->indexed_next;
    if (o->indexed_next) o->indexed_next->indexed_link = o->indexed_link;
    pthread_mutex_unlock(&idle_lock);
    free(o);
}
static void owned_remove(struct client *c, uint32_t id)
{
    CLIENT_LOCK(c);
    struct owned **p = &c->owned[id % OWNED_BUCKETS];
    while (*p && (*p)->id != id) p = &(*p)->next;
    if (*p) {
        struct owned *o = *p;
        *p = o->next;
        owned_unindex(o);
    }
    CLIENT_UNLOCK(c);
}
#ifdef PS5WL_GPUD
/* virgl_lock held; clients_lock must NOT be held when issuing the marker:
 * an immediate native retirement callback can take it.
 *
 * DONE when every native span this stream had STARTED by `snap` (a virgl_work_seq value) has retired on the GPU.  A span that starts after `snap` is not waited
 * for: with a snapshot taken when the proof request arrived (the stream is ordered, so every earlier span has already run) a stream that keeps submitting
 * cannot postpone its own proof for ever, and one marker covers every proof whose snapshot it postdates.  A marker is created only with no span in
 * progress and covers every span started so far (the work counter cannot move while virgl_lock is held). */
static uint32_t virgl_native_ready_snap(struct client *c, uint64_t snap)
{
    if (c->virgl_submitting)
        return VR_PROOF_PENDING;
    if (c->virgl_proof_fence) {
        if (atomic_load_explicit(&c->virgl_proof_signaled, memory_order_acquire) < c->virgl_proof_fence)
            return VR_PROOF_PENDING;
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
        if (c->virgl_test_hold_until && now_ms() < c->virgl_test_hold_until)
            return VR_PROOF_PENDING;
#endif
        if (c->virgl_proof_fence_seq > c->virgl_covered_seq)
            c->virgl_covered_seq = c->virgl_proof_fence_seq;
        c->virgl_proof_fence = 0;
    }
    if (c->virgl_covered_seq >= snap)
        return VR_PROOF_DONE;
    if (c->fence >= UINT64_MAX - 1)
        return VR_PROOF_REFUSED;
    const uint64_t fence = ++c->fence;
    if (virgl_issue_owner_fence(c, fence))
        return VR_PROOF_REFUSED;        /* synthetic error callbacks never satisfy a proof */
    c->virgl_native_dirty = false;
    c->virgl_proof_fence = fence;
    c->virgl_proof_fence_seq = c->virgl_work_seq;
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
    c->virgl_test_hold_until = !strcmp(c->name, "slow-fence") ? now_ms() + 2000 : 0;
#endif
    return VR_PROOF_PENDING;
}

/* Everything started so far (a moving target: the closing and the foreign-producer paths that need the stream idle). */
static uint32_t virgl_native_ready(struct client *c)
{
    return virgl_native_ready_snap(c, c->virgl_work_seq);
}

/* Lost sockets are not proof that the last submit retired. Give even an
 * unfenced peer a chance to signal a marker before its refs disappear.
 * Wait off the registry lock and only on this closing client thread. */
static bool virgl_peer_idle(struct client *c)
{
    const uint64_t until = now_ms() + 150;
    const struct timespec wait = {.tv_nsec = 1000000};

    do {
        if (virgl_enter(true, false)) {
            if (!virgl_shared_blocker(c))
                (void)virgl_renderer_poll_context_query_fences(c->virgl_ctx);
            const uint32_t status = virgl_native_ready(c);
            virgl_end();
            if (status != VR_PROOF_PENDING)
                return status == VR_PROOF_DONE;
        }
        nanosleep(&wait, NULL);
    } while (now_ms() < until);
    return false;
}

static bool virgl_writer_pending(const struct client *c)
{
    return c->virgl_submitting || c->virgl_native_dirty ||
        (c->virgl_proof_fence && atomic_load_explicit(&c->virgl_proof_signaled,
          memory_order_acquire) < c->virgl_proof_fence);
}

/* Registry order pins both projected and inherited owners until they
 * drop their generation references at context teardown. */
static uint32_t virgl_backing_ready(const struct client *owner, const struct gpud_virgl_resource *r)
{
    struct client *producer = NULL;
    for (const struct virgl_ref *ref = r->binding_refs; ref; ref = ref->next) {
        if (ref->binding_owner != owner && virgl_writer_pending(ref->binding_owner)) {
            producer = ref->binding_owner;
            break;
        }
    }

    if (!producer) {
        if (pthread_mutex_trylock(&clients_lock))
            return VR_PROOF_PENDING;
        for (struct client *c = clients; c; c = c->next) {
            if (c != owner && c->virgl_ctx && virgl_owned(c, r->id) == r &&
                virgl_writer_pending(c)) {
                producer = c;
                break;
            }
        }
        pthread_mutex_unlock(&clients_lock);
    }
    if (!producer)
        return VR_PROOF_DONE;
    /* Never wait for another stream while holding the registry or the
     * requester's stream. Try to own the producer's generation first;
     * producer teardown also owns this mutex before removing its refs. */
    if (pthread_mutex_trylock(&producer->virgl_owner_lock))
        return VR_PROOF_PENDING;
    uint32_t status = virgl_shared_blocker(producer) ? VR_PROOF_PENDING :
                                                      virgl_native_ready(producer);
    pthread_mutex_unlock(&producer->virgl_owner_lock);
    /* A ready marker clears this producer, not the unscanned others. */
    return status == VR_PROOF_REFUSED ? VR_PROOF_REFUSED : VR_PROOF_PENDING;
}

static uint32_t virgl_retire_ref(struct client *c, struct virgl_ref *ref, bool storage)
{
    struct gpud_virgl_resource *r = ref->resource;
    if (virgl_resource_in_native_use(r) || r->backing_busy ||
        (storage && r->scanout_exports_inflight))
        return VR_PROOF_PENDING;

    if (storage) {
        if (r->unproved_writer)
            return VR_PROOF_REFUSED;
        if (r->backing_attached && r->binding_refs) {
            const uint32_t status = virgl_backing_ready(c, r);
            if (status != VR_PROOF_DONE)
                return status;
        }
#ifdef PS5WL_GPUD_SCANOUT_REG
        const uint32_t alias = scanout_retire_aliases(c, r->id, r->serial);
        if (alias != VR_PROOF_DONE)
            return alias;
#endif
        if (virgl_detach_backing(r, true) != 0)
            return VR_PROOF_REFUSED;    /* keep both the renderer ID and backing pinned */
    }
    /* The work started before the proof request retired: a last reference lets go of the guest storage now.  The pages are the guest's
     * again only once the driver's import let go too, which PAGES proves.  A Venus blob's pages have a proof of their own (GUEST_BLOB). */
    if (storage && r->storage && !r->venus_guest) {
        if (!virgl_list_released(r->id, r->storage))
            return VR_PROOF_PENDING;
        r->storage_listed = true;
        (void)virgl_drop_ref(c, ref, false, c->virgl_retire.kind == VR_PROOF_CLOSE, true);   /* pages that cannot be unmapped: PAGES says so */
        return VR_PROOF_DONE;
    }
    return virgl_drop_ref(c, ref, false, c->virgl_retire.kind == VR_PROOF_CLOSE, true) ? VR_PROOF_REFUSED : VR_PROOF_DONE;
}

/* PAGES [7, id, nonce], on any connection, after the id's OWNER (or its creator's CLOSE) was DONE: DONE = no page of it is mapped any more. */
static uint32_t virgl_pages_status(uint32_t id)
{
    uint32_t status = VR_PROOF_DONE;
    pthread_mutex_lock(&virgl_released_lock);
    for (const struct virgl_released_pages *p = virgl_released; p; p = p->next)
        if (p->id == id) {
            const unsigned state = gpud_core_pages_released(p->map);
            status = state == GPUD_GUEST_RETIRE_DONE ? VR_PROOF_DONE : state == GPUD_GUEST_RETIRE_PENDING ? VR_PROOF_PENDING : VR_PROOF_REFUSED;
            break;
        }
    pthread_mutex_unlock(&virgl_released_lock);
    return status;
}

/* LOST [8, id, nonce], on any connection, for a resource of the core's whose creating connection is gone without an OWNER proof: DONE = its last
 * reference is gone and nothing maps its storage or its backing.  REFUSED: a connection that closed with GPU work left them mapped for good. */
static uint32_t virgl_lost_status(uint32_t id)
{
    if (virgl_registry_trylock()) return VR_PROOF_PENDING;
    const struct gpud_virgl_resource *r = virgl_resources ? util_hash_table_get(virgl_resources, virgl_key(id)) : NULL;
    uint32_t status = r ? VR_PROOF_PENDING : atomic_load(&virgl_storage_unlisted) ? VR_PROOF_REFUSED : VR_PROOF_DONE;
#ifdef PS5WL_GPUD_INPLACE
    if (r && r->inplace_orphaned) status = VR_PROOF_REFUSED;
#endif
    if (!r) {
        pthread_mutex_lock(&virgl_parked_lock);
        for (const struct virgl_parked_storage *p = virgl_parked; p; p = p->next)
            if (p->id == id) status = VR_PROOF_REFUSED;
        pthread_mutex_unlock(&virgl_parked_lock);
    }
    virgl_registry_unlock();
    return status == VR_PROOF_DONE ? virgl_pages_status(id) : status;
}

__attribute__((visibility("default"))) void ps5wl_gl_trim_register(void (*trim)(void))
{
    atomic_store(&virgl_gl_trim, trim);
}

/* Every OpenGL context lets go of what it does not need (virgl_gl_trim): all of each guest connection's (a program can have several, one
 * is used at a time), by its owner at the end of its request when it is in one, and the renderer's own that nobody uses right now.  A deleted texture stays alive in each context that has it bound to a
 * texture unit, and in the finished batches of one that draws nothing more. */
static void virgl_trim_contexts(void)
{
    void (*trim)(void) = atomic_load(&virgl_gl_trim);
    for (unsigned n = 0; trim; n++) {
        pthread_mutex_lock(&clients_lock);
        struct client *c = clients;
        for (unsigned i = 0; c && i < n; i++) c = c->next;
        if (!c) {
            pthread_mutex_unlock(&clients_lock);
            break;
        }
        /* with a context, the connection's teardown takes virgl_owner_lock before it leaves the list: it waits for us */
        const bool has = c->virgl_ctx && c->virgl_gl, ours = has && !pthread_mutex_trylock(&c->virgl_owner_lock);
        if (has && !ours) atomic_store(&c->virgl_trim_wanted, true);
        pthread_mutex_unlock(&clients_lock);
        if (!ours) continue;
        virgl_trim_owned(c);
        pthread_mutex_unlock(&c->virgl_owner_lock);
    }
    if (!trim) return;
    virgl_renderer_trim_gl_helpers(trim);
    if (virgl_enter(true, false)) {
        virgl_renderer_trim_ctx0(trim);
        virgl_end();
    }
}

/* Drops the records whose pages are unmapped; asks the contexts to let go of what stays mapped, less and less often.  False: nothing is
 * left to look at. */
static bool virgl_released_tick(void)
{
    const uint64_t now = now_ms();
    bool pending = false, trim = false;
    pthread_mutex_lock(&virgl_released_lock);
    for (struct virgl_released_pages **at = &virgl_released, *p; (p = *at);) {
        const unsigned state = gpud_core_pages_released(p->map);
        if (state == GPUD_GUEST_RETIRE_DONE) {
            *at = p->next;
            gpud_guest_map_unobserve(p->map);
            free(p);
            continue;
        }
        if (state == GPUD_GUEST_RETIRE_PENDING) {
            pending = true;
            if (now >= p->trim_at) {
                const uint64_t next = (uint64_t)VIRGL_TRIM_FIRST_MS << p->trims;
                trim = true;
                p->trim_at = now + (next < VIRGL_TRIM_MAX_MS ? next : VIRGL_TRIM_MAX_MS);
                p->trims += next < VIRGL_TRIM_MAX_MS;
            }
        }
        at = &p->next;
    }
    atomic_store(&virgl_released_held, pending);
    pthread_mutex_unlock(&virgl_released_lock);
    if (trim) virgl_trim_contexts();
    return pending;
}

/* One importer's reference goes, its work before the proof request having retired. */
static uint32_t virgl_retire_import(struct client *c, uint32_t id)
{
    struct virgl_ref *ref = virgl_owned_ref(c, id);
    return ref && ref->resource->references > 1 ? virgl_retire_ref(c, ref, false) : VR_PROOF_REFUSED;
}

/* The final owner's release of a resource, its work before the proof request having retired. */
static uint32_t virgl_retire_owner(struct client *c, struct virgl_ref *ref)
{
    struct gpud_virgl_resource *r = ref->resource;
    /* the guest's pages imported by several virgl contexts: each one's last reference goes on its own OWNER proof, the pages with the last */
    if (r->venus_guest && r->references > 1)
        return virgl_retire_ref(c, ref, false);
    if (r->unproved_writer)
        return VR_PROOF_REFUSED;
    r->retiring = true;
    return r->references == 1 ? virgl_retire_ref(c, ref, true) : VR_PROOF_PENDING;
}

/* The pending entries of a RETIRE_LIST.  One marker on the GPU covers every entry whose snapshot it postdates, and an entry that must wait holds up no other.
 * True: the turn ended before the list did. */
static bool virgl_rlist_step(struct client *c, struct virgl_rlist_entry *list, unsigned n)
{
    unsigned left = 16;                  /* references dropped in one hold of the lock */
    uint32_t ready = VR_PROOF_DONE;      /* the newest answer for a snapshot no retired marker covers yet: asked for once */
    for (unsigned i = 0; i < n; i++) {
        struct virgl_rlist_entry *d = &list[i];
        if (d->status != VR_PROOF_PENDING) continue;
        if (!left) return true;
        if (c->virgl_submitting || c->virgl_covered_seq < d->snap) {
            if (ready == VR_PROOF_DONE) ready = virgl_native_ready_snap(c, d->snap);
            if (ready != VR_PROOF_DONE) {
                d->status = ready;
                continue;
            }
        }
        struct virgl_ref *ref = d->kind == VR_PROOF_OWNER ? virgl_owned_ref(c, d->id) : NULL;
        d->status = d->kind != VR_PROOF_OWNER ? virgl_retire_import(c, d->id) : ref ? virgl_retire_owner(c, ref) : VR_PROOF_REFUSED;
        left--;
    }
    return false;
}

static uint32_t virgl_retire_step(struct client *c)
{
    const uint32_t kind = c->virgl_retire.kind;
    if (kind == VR_PROOF_DUMB) {
#ifdef PS5WL_GPUD_SCANOUT_REG
        return scanout_retire_aliases(c, c->virgl_retire.id, 0);
#else
        return VR_PROOF_REFUSED;
#endif
    }

    /* The closing proof destroys the context: it waits for everything the stream started.  The others (importer detach, backing detach,
     * final owner release) wait for the work started before their request arrived. */
    const uint32_t ready = kind == VR_PROOF_CLOSE ? virgl_native_ready(c) : virgl_native_ready_snap(c, c->virgl_retire.snap);
    if (ready != VR_PROOF_DONE)
        return ready;
    if (kind == VR_PROOF_CLOSE) {
        /* Limit metadata work per turn. Last-reference unmap failures
         * deliberately prevent a positive close certificate. */
        for (unsigned left = 32; c->virgl_refs && left; --left) {
            struct virgl_ref *ref = c->virgl_refs;
            uint32_t status = virgl_retire_ref(c, ref, ref->resource->references == 1);

            if (status != VR_PROOF_DONE)
                return status;
        }
        if (c->virgl_refs)
            return VR_PROOF_PENDING;
#ifdef PS5WL_GPUD_SCANOUT_REG
        scanout_disown(c);
#endif
        virgl_destroy_guest_context(c);
        util_hash_table_destroy(c->virgl_owned);
        c->virgl_owned = NULL;
        c->virgl_ctx = 0;
        return VR_PROOF_DONE;
    }
    struct virgl_ref *ref = virgl_owned_ref(c, c->virgl_retire.id);
    if (!ref || (c->virgl_retire.serial && c->virgl_retire.serial != ref->resource->serial))
        return VR_PROOF_REFUSED;
    struct gpud_virgl_resource *r = ref->resource;
    c->virgl_retire.serial = r->serial;
    if (kind == VR_PROOF_REF)
        return virgl_retire_import(c, r->id);
    if (kind == VR_PROOF_OWNER)
        return virgl_retire_owner(c, ref);
    if (r->unproved_writer)
        return VR_PROOF_REFUSED;
    r->retiring = true;
    if (virgl_resource_in_native_use(r) || r->backing_busy || r->scanout_exports_inflight)
        return VR_PROOF_PENDING;
    if (r->references > 1 || r->binding_refs) {
        const uint32_t status = virgl_backing_ready(c, r);
        if (status != VR_PROOF_DONE)
            return status;
    }
#ifdef PS5WL_GPUD_SCANOUT_REG
    const uint32_t alias = scanout_retire_aliases(c, r->id, r->serial);
    if (alias != VR_PROOF_DONE)
        return alias;
#endif
    if (virgl_detach_backing(r, true) != 0)
        return VR_PROOF_REFUSED;        /* a partial/refused native UNMAP certifies nothing */
#ifdef PS5WL_GPUD_INPLACE
    virgl_inplace_discard_partial(r);
#endif
    r->retiring = false;
    return VR_PROOF_DONE;
}

/* Under virgl_proof_lock: a proof worker looks at the connection's pending proofs. */
static void virgl_proof_queue(struct client *c)
{
    if (c->virgl_proof_queued || c->virgl_proof_running) return;
    c->virgl_proof_next = NULL;
    *virgl_proof_tail = c;
    virgl_proof_tail = &c->virgl_proof_next;
    c->virgl_proof_queued = true;
    pthread_cond_broadcast(&virgl_proof_cond);
}

/* Native destruction or UNMAP may sleep. Allow independent connections
 * to retire concurrently, with one embedded record per connection and
 * bounded worker credit. The queue lock owns no native work. */
static void *virgl_proof_main(void *unused)
{
    static bool ticking;                 /* under virgl_proof_lock: one worker looks after the released pages */
    static uint64_t tick_at;
    (void)unused;
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    pthread_mutex_lock(&virgl_proof_lock);
    while (!virgl_proof_stop) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("gpud-proof");
#endif
        if (virgl_released_watch && !ticking) {
            const uint64_t now = now_ms();
            if (now >= tick_at) {
                ticking = true;
                virgl_released_watch = false;    /* set again by a release meanwhile */
                pthread_mutex_unlock(&virgl_proof_lock);
                const bool pending = virgl_released_tick();
                pthread_mutex_lock(&virgl_proof_lock);
                ticking = false;
                virgl_released_watch |= pending;
                tick_at = now_ms() + VIRGL_RELEASED_TICK_MS;
                continue;
            }
            if (!virgl_proof_head) {
                struct timespec until;
                clock_gettime(CLOCK_REALTIME, &until);
                until.tv_nsec += (long)(tick_at - now) * 1000000;
                until.tv_sec += until.tv_nsec / 1000000000;
                until.tv_nsec %= 1000000000;
                pthread_cond_timedwait(&virgl_proof_cond, &virgl_proof_lock, &until);
                continue;
            }
        }
        if (!virgl_proof_head) {
            pthread_cond_wait(&virgl_proof_cond, &virgl_proof_lock);
            continue;
        }
        struct client *c = virgl_proof_head;
        virgl_proof_head = c->virgl_proof_next;
        if (!virgl_proof_head) virgl_proof_tail = &virgl_proof_head;
        c->virgl_proof_queued = false;
        c->virgl_proof_running = true;
        uint32_t status = c->virgl_retire.status;
        const bool single = c->virgl_retire.nonce && status == VR_PROOF_PENDING;
        struct virgl_rlist_entry list[VIRGL_RETIRE_LIST_MAX];
        const unsigned listed = c->virgl_rlist_n;
        memcpy(list, c->virgl_rlist, listed * sizeof(list[0]));
        bool more = false;
        pthread_mutex_unlock(&virgl_proof_lock);

        if (!pthread_mutex_trylock(&c->virgl_owner_lock)) {
            (void)virgl_renderer_thread_gl_prepare();     /* a host context from the pool, taken off the lock: a context's destroy binds one (vrend), and with one it can let the lock go for that */
            /* The retire step runs on the connection's own context, bound before the lock and released after it (the owner is idle: it holds nothing while we hold its lock); with none,
             * on this thread's own host context. */
            const bool own = c->virgl_gl && virgl_renderer_bind_gl_handle(c->virgl_gl);
            if (own) virgl_prebound_gl = c->virgl_gl;
            if (virgl_enter(true, !own)) {
                more = virgl_rlist_step(c, list, listed);
                if (single) status = virgl_retire_step(c);
                virgl_end();
            }
            if (own) {
                virgl_prebound_gl = NULL;
                virgl_unbind_current();
            }
            virgl_renderer_thread_gl_release();
            pthread_mutex_unlock(&c->virgl_owner_lock);
        }

        pthread_mutex_lock(&virgl_released_lock);
        const bool released = virgl_released != NULL;
        pthread_mutex_unlock(&virgl_released_lock);
        pthread_mutex_lock(&virgl_proof_lock);
        virgl_released_watch |= released;
        if (single) c->virgl_retire.status = status;
        /* the list may have been replaced meanwhile: an entry is known by its number */
        for (unsigned i = 0, at = 0; i < listed; i++) {
            while (at < c->virgl_rlist_n && c->virgl_rlist[at].number < list[i].number) at++;
            if (at < c->virgl_rlist_n && c->virgl_rlist[at].number == list[i].number)
                c->virgl_rlist[at].status = list[i].status;
        }
        c->virgl_proof_running = false;
        if (more && !virgl_proof_stop) virgl_proof_queue(c);
        pthread_cond_broadcast(&virgl_proof_cond);
    }
    virgl_proof_done++;
    pthread_cond_broadcast(&virgl_proof_cond);
    pthread_mutex_unlock(&virgl_proof_lock);
    return NULL;
}

static bool virgl_proof_enable(void)
{
    pthread_mutex_lock(&virgl_proof_lock);
    while (!virgl_proof_stop && virgl_proof_started < VIRGL_PROOF_WORKERS) {
        if (pthread_create(&virgl_proof_workers[virgl_proof_started], NULL, virgl_proof_main, NULL))
            break;
        virgl_proof_started++;
    }
    bool enabled = virgl_proof_started && !virgl_proof_stop;
    pthread_mutex_unlock(&virgl_proof_lock);
    return enabled;
}

static void virgl_proof_disown(struct client *c)
{
    if (!c->virgl_retire_enabled) return;
    pthread_mutex_lock(&virgl_proof_lock);
    if (c->virgl_proof_queued) {
        struct client **at = &virgl_proof_head;
        while (*at != c) at = &(*at)->virgl_proof_next;
        *at = c->virgl_proof_next;
        if (!*at) virgl_proof_tail = at;
        c->virgl_proof_queued = false;
    }
    while (c->virgl_proof_running)
        pthread_cond_wait(&virgl_proof_cond, &virgl_proof_lock);
    pthread_mutex_unlock(&virgl_proof_lock);
}

/* A client cannot leave the registry until its embedded record is disowned. */
static bool virgl_proof_shutdown(const struct timespec *until)
{
    pthread_mutex_lock(&virgl_proof_lock);
    if (!virgl_proof_started) {
        pthread_mutex_unlock(&virgl_proof_lock);
        return true;
    }
    virgl_proof_stop = true;
    pthread_cond_broadcast(&virgl_proof_cond);
    int error = 0;
    const unsigned started = virgl_proof_started;
    while (virgl_proof_done != started && !error)
        error = pthread_cond_timedwait(&virgl_proof_cond, &virgl_proof_lock, until);
    const bool done = virgl_proof_done == started;
    pthread_mutex_unlock(&virgl_proof_lock);
    if (!done) return false;
    for (unsigned i = 0; i < started; ++i)
        pthread_join(virgl_proof_workers[i], NULL);
    pthread_mutex_lock(&virgl_proof_lock);
    virgl_proof_started = virgl_proof_done = 0;
    virgl_proof_stop = false;
    pthread_mutex_unlock(&virgl_proof_lock);
    return true;
}

/* The stream's position when a RETIRE_LIST frame arrived.  One too old to be remembered counts as the oldest that is: later, never earlier. */
static uint64_t virgl_rlist_position(const struct client *c, uint32_t frame)
{
    const unsigned newest = c->virgl_rlist_seqs - 1, oldest = c->virgl_rlist_seqs > VIRGL_RLIST_SEQS ? c->virgl_rlist_seqs - VIRGL_RLIST_SEQS : 0;
    unsigned at = newest;
    while (at > oldest && c->virgl_rlist_seq[at % VIRGL_RLIST_SEQS].frame > frame) at--;
    return c->virgl_rlist_seq[at % VIRGL_RLIST_SEQS].seq;
}

/* The list as the core has it now: entries it had before keep their snapshot and their answer, new ones take theirs from the frame they name (the stream is ordered:
 * the work before that frame has run), those it no longer names are forgotten.  Numbers rise within a list and from one list's new entries to the next's.  Answered at once, like RESOURCE_RETIRE.
 * GUEST_BLOB, PAGES and LOST ask about pages, not about this stream: any connection, nothing is kept. */
static bool virgl_rlist_command(struct client *c, const uint32_t *p, uint32_t n)
{
    if (n < 6 || !p[0] || p[0] > VIRGL_RETIRE_LIST_MAX || n != 3 + 3 * p[0])
        return false;
    const uint32_t kind = p[2];
    const bool pages = kind == VR_PROOF_GUEST_BLOB || kind == VR_PROOF_PAGES || kind == VR_PROOF_LOST;
    if (!pages && ((kind != VR_PROOF_REF && kind != VR_PROOF_OWNER) || !c->virgl_retire_enabled || !c->virgl_ctx))
        return false;
    struct virgl_rlist_entry list[VIRGL_RETIRE_LIST_MAX];
    uint64_t done = 0, refused = 0;
    bool pending = false;
    for (unsigned i = 0; i < p[0]; i++)
        if (!p[3 + 3 * i] || !p[4 + 3 * i] || (i && p[4 + 3 * i] <= p[1 + 3 * i])) return false;
    if (pages) {
        for (unsigned i = 0; i < p[0]; i++) {
            const uint32_t id = p[3 + 3 * i], status = kind == VR_PROOF_PAGES ? virgl_pages_status(id) :
                                                       kind == VR_PROOF_LOST ? virgl_lost_status(id) : gpud_core_retire_blob(id);
            done |= (uint64_t)(status == VR_PROOF_DONE) << i;
            refused |= (uint64_t)(status == VR_PROOF_REFUSED) << i;
        }
        goto answer;
    }

    pthread_mutex_lock(&virgl_proof_lock);
    if (!c->virgl_rlist_seqs || c->virgl_rlist_seq[(c->virgl_rlist_seqs - 1) % VIRGL_RLIST_SEQS].seq != c->virgl_work_seq) {
        c->virgl_rlist_seq[c->virgl_rlist_seqs % VIRGL_RLIST_SEQS].frame = p[1];
        c->virgl_rlist_seq[c->virgl_rlist_seqs++ % VIRGL_RLIST_SEQS].seq = c->virgl_work_seq;
    }
    for (unsigned i = 0, at = 0; i < p[0]; i++) {
        const uint32_t id = p[3 + 3 * i], number = p[4 + 3 * i];
        while (at < c->virgl_rlist_n && c->virgl_rlist[at].number < number) at++;
        if (at < c->virgl_rlist_n && c->virgl_rlist[at].number == number && c->virgl_rlist[at].id == id)
            list[i] = c->virgl_rlist[at];
        else
            list[i] = (struct virgl_rlist_entry){ .kind = kind, .id = id, .number = number, .status = VR_PROOF_PENDING, .snap = virgl_rlist_position(c, p[5 + 3 * i]) };
        done |= (uint64_t)(list[i].status == VR_PROOF_DONE) << i;
        refused |= (uint64_t)(list[i].status == VR_PROOF_REFUSED) << i;
        pending |= list[i].status == VR_PROOF_PENDING;
    }
    memcpy(c->virgl_rlist, list, p[0] * sizeof(list[0]));
    c->virgl_rlist_n = p[0];
    if (pending) virgl_proof_queue(c);
    pthread_mutex_unlock(&virgl_proof_lock);
answer:
    return reply(c, VCMD_RETIRE_LIST, (const uint32_t[]){p[0], p[1], (uint32_t)done, (uint32_t)(done >> 32), (uint32_t)refused, (uint32_t)(refused >> 32)}, 6);
}

/* Idempotent while the stream retains the nonce, including after CLOSE
 * dropped the renderer context. A busy lock, GPU point or scanout owner
 * returns PENDING; do not wait for those dependencies in the dispatcher. */
static bool virgl_retire_command(struct client *c, const uint32_t *p, uint32_t n)
{
    if (!c->virgl_retire_enabled || n != 4)
        return false;
    uint32_t kind = p[0], id = p[1];
    uint64_t nonce = u64(p + 2);
    uint32_t result = VR_PROOF_REFUSED;

    pthread_mutex_lock(&virgl_proof_lock);

    if (!nonce || kind < VR_PROOF_REF || kind > VR_PROOF_DUMB ||
        (id == 0) != (kind == VR_PROOF_CLOSE))
        goto reply_result;
    if (nonce == c->virgl_retire.nonce) {
        if (kind != c->virgl_retire.kind || id != c->virgl_retire.id)
            goto reply_result;
    } else {
        if (nonce < c->virgl_retire.nonce || !c->virgl_ctx ||
            (c->virgl_retire.nonce && c->virgl_retire.status == VR_PROOF_PENDING))
            goto reply_result;
        c->virgl_retire.nonce = nonce;
        c->virgl_retire.kind = kind;
        c->virgl_retire.id = id;
        c->virgl_retire.serial = 0;
        c->virgl_retire.snap = c->virgl_work_seq;
        c->virgl_retire.status = VR_PROOF_PENDING;
    }
    if (c->virgl_retire.status == VR_PROOF_PENDING) virgl_proof_queue(c);
    result = c->virgl_retire.status;
reply_result:
    pthread_mutex_unlock(&virgl_proof_lock);
    return reply(c, VCMD_RESOURCE_RETIRE, (const uint32_t[]){result, kind, id, p[2], p[3]}, 5);
}
#endif

/* ---- guest pages for the GPU (gpud_guest.h) ---- */
#ifdef PS5WL_GPUD
static uint32_t virgl_guest_pages_release(void);
#endif

/* The run chunks of CREATE_GLOBAL_STORAGE / RESOURCE_CREATE_BLOB_PAGES / POOL_GIVE: `lead` words of the command, then
 * [total, start, n, runs...].  The leading words repeat in every chunk.  0 = the set is complete (c->runs_rx), EINPROGRESS = more chunks
 * follow, else an errno (the set is dropped). */
static uint32_t guest_runs_chunk(struct client *c, uint32_t cmd, const uint32_t *p, uint32_t n, unsigned lead)
{
    if (n < lead + 3) {
        gpud_guest_runs_reset(&c->runs_rx);
        return EINVAL;
    }
    if (!p[lead + 1]) {
        c->runs_cmd = cmd;
        memcpy(c->runs_args, p, lead * sizeof(*p));
    } else if (c->runs_cmd != cmd || memcmp(c->runs_args, p, lead * sizeof(*p))) {
        gpud_guest_runs_reset(&c->runs_rx);
        return EINVAL;
    }
    return (uint32_t)gpud_guest_runs_add(&c->runs_rx, p + lead, n - lead);
}

/* A blob of `bytes` takes ticket `id` and its part of the promise. */
static bool blob_ticket_take(struct client *c, uint32_t id, uint64_t bytes)
{
    if (bytes > c->ticket_bytes) return false;
    for (uint32_t i = 0; i < c->ntickets; i++)
        if (c->tickets[i] == id) {
            c->tickets[i] = c->tickets[--c->ntickets];
            return true;
        }
    return false;
}

/* Fill the connection's tickets up again: [n, first, units].  Without room for more blobs it gets none and the guest waits for each answer. */
static void blob_tickets_grant(struct client *c, uint32_t out[3])
{
    const uint64_t bytes = gpud_guest_promise(c->ticket_bytes, BLOB_TICKET_BYTES);
    out[2] = (uint32_t)((bytes - c->ticket_bytes) / BLOB_TICKET_UNIT);
    c->ticket_bytes = bytes;
    if (!bytes || c->ntickets == BLOB_TICKETS || c->resources + BLOB_TICKETS > RESOURCE_LIMIT) return;
    const uint32_t n = BLOB_TICKETS - c->ntickets, first = gpud_core_new_resource_ids(n);
    if (!first) return;
    for (uint32_t i = 0; i < n; i++) c->tickets[c->ntickets++] = first + i;
    out[0] = n;
    out[1] = first;
}

/* The last chunk of a run set: start + n == total. */
static bool guest_runs_last(const uint32_t *p, uint32_t n, unsigned lead)
{
    return n >= lead + 3 && p[lead + 1] + p[lead + 2] == p[lead];
}

/* RESOURCE_CREATE_BLOB_PAGES [type, flags, size_lo, size_hi, blob_id_lo, blob_id_hi, runs...] on a Venus connection: a HOST3D blob over the
 * guest's pages (blob_id != 0: device memory the guest's Venus imports; 0: ring and reply memory).  lead 7: with a ticket. */
static uint32_t venus_blob_pages(struct client *c, uint32_t cmd, unsigned lead, const uint32_t *p, uint32_t n, uint32_t *id_out)
{
    uint32_t status = guest_runs_chunk(c, cmd, p, n, lead);
    if (status) return status;
    const uint64_t size = u64(c->runs_args + 2);
    const uint32_t ticket = lead == 7 ? c->runs_args[6] : 0;
    uint64_t taken = 0;
    if (ticket) {
        for (uint32_t i = 0; i < c->runs_rx.total; i++) taken += c->runs_rx.runs[i].length;
        taken = (taken + BLOB_TICKET_UNIT - 1) / BLOB_TICKET_UNIT * BLOB_TICKET_UNIT;
        if (!blob_ticket_take(c, ticket, taken)) {
            gpud_guest_runs_reset(&c->runs_rx);
            return EINVAL;
        }
    }
    struct gpud_guest_map *map = NULL;
    /* the index entry first: once the render server has the resource, nothing may fail and report the mapped pages as not mapped */
    struct owned *o = calloc(1, sizeof(*o));
    if (!o)
        status = ENOMEM;
    else if (!c->ctx || c->runs_args[0] != VCMD_BLOB_TYPE_HOST3D || (c->runs_args[1] & ~7u) || !size)
        status = EINVAL;
    else if (ticket)
        status = (uint32_t)gpud_guest_map_create_promised(c->runs_rx.runs, c->runs_rx.total, c->ticket_bytes, &map);
    else
        status = (uint32_t)gpud_guest_map_create(c->runs_rx.runs, c->runs_rx.total, true, &map);
    c->ticket_bytes = gpud_guest_promise(c->ticket_bytes, c->ticket_bytes - taken);
    gpud_guest_runs_reset(&c->runs_rx);
    if (status) {
        free(o);
        return status;
    }
    const uint32_t id = c->resources >= RESOURCE_LIMIT ? 0 : ticket ? ticket : gpud_core_new_resource_id();
    status = id ? (uint32_t)gpud_core_blob_pages(c->ctx, id, size, map, true) : ENOMEM;
    /* our hold goes: from here the render server's resource and the VkDeviceMemory importing it hold the pages */
    if (!status) {
        gpud_guest_map_drop(map);
    } else {
        if (gpud_core_release_pages(map)) status = EIO;
        free(o);
        return status;
    }
    c->resources++;
    const struct stat identity = guest_identity(id);   /* a GL reader of these pages waits for this context's work (virgl_venus_wait_producer) */
    owned_link(c, o, id, &identity);
    *id_out = id;
    return 0;
}

/* RESOURCE_IMPORT [id, size_lo, size_hi, 1]: another Venus context's guest-page blob, by its id, without a descriptor. */
static uint32_t venus_import_pages(struct client *c, uint32_t id, uint64_t size)
{
    if (!c->ctx || !id || !size || c->resources >= RESOURCE_LIMIT) return EINVAL;
    struct gpud_guest_map *creator = gpud_core_guest_blob(id);
    if (!creator) return ENOENT;
    struct gpud_guest_map *view = NULL;
    uint32_t status = size > gpud_guest_map_bytes(creator) ? EINVAL : (uint32_t)gpud_guest_map_child(creator, &view);
    gpud_guest_map_drop(creator);
    if (status) return status;
    struct owned *o = calloc(1, sizeof(*o));
    status = o ? (uint32_t)gpud_core_blob_pages(c->ctx, id, size, view, false) : ENOMEM;
    gpud_guest_map_drop(view);
    if (status) {
        free(o);
        return status;
    }
    c->resources++;
    const struct stat identity = guest_identity(id);
    owned_link(c, o, id, &identity);
    return 0;
}

/* The Venus capset is offered once the guest set a Vulkan heap above 0 (a heap of 0 promises Venus nothing; on the PS5 nothing is offered
 * before SET_LIMITS); the test bed without SET_LIMITS keeps the host's heap. */
static bool venus_offered(void)
{
    uint64_t heap;
    if (gpud_guest_limits(&heap, NULL)) return heap != 0;
#ifdef PS5WL_PS5
    return false;
#else
    return true;
#endif
}

/* POOL_SUBSCRIBE: this connection carries only the arena's wanted chunk count from now on, once at once, again on every change and again
 * every 250 ms while the arena does not hold that many (a GIVE failed or a TAKE was busy: the guest tries again), until the core closes
 * it. */
static bool guest_pool_subscription(struct client *c)
{
    uint32_t wanted = gpud_guest_pool_wanted();
    if (!reply(c, VCMD_POOL_SUBSCRIBE, &wanted, 1)) return false;
    for (;;) {
        bool settled;
#ifdef PS5WL_PS5
        /* The wait lasts the whole session: the worker is idle in it, not inside a request (the stall watcher). A reply that does not
         * return is inside one. */
        gpud_worker_phase(c, GPUD_WORKER_POLL, VCMD_POOL_SUBSCRIBE);
#endif
        const uint32_t now = gpud_guest_pool_wait_wanted(wanted, 250, &settled);
        if (now != wanted || !settled) {
            wanted = now;
#ifdef PS5WL_PS5
            gpud_worker_phase(c, GPUD_WORKER_COMMAND, VCMD_POOL_SUBSCRIBE);
#endif
            if (!reply(c, VCMD_POOL_SUBSCRIBE, &wanted, 1)) return false;
        }
        struct pollfd pfd = {c->fd, POLLIN, 0};
        if (poll(&pfd, 1, 0) > 0) {
            c->fail_why = "pool subscription closed";
            return false;
        }
    }
}

static bool command(struct client *c, uint32_t cmd, uint32_t *p, uint32_t n)
{
    uint32_t r[2] = {0};
    if (cmd == VCMD_CREATE_RENDERER) {
        if (c->created || !n || n > sizeof(c->name) || ((char *)p)[n-1]) return false;
        memcpy(c->name, p, n); c->created = true;
#ifdef PS5WL_PS5
        ps5log("gpud vtest CREATE_RENDERER client=%s", c->name);
#endif
        return true;
    }
    if (!c->created) return false;
#ifdef PS5WL_GPUD
    if (c->virgl_retire.kind == VR_PROOF_CLOSE && cmd != VCMD_RESOURCE_RETIRE)
        return false;
#endif
    switch (cmd) {
    case VCMD_PING_PROTOCOL_VERSION: return !n && reply(c, cmd, NULL, 0);
    case VCMD_RESOURCE_BUSY_WAIT:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) {
            if (n != 2 || p[0] || p[1] > 1) return false;
            CLIENT_LOCK(c);
            r[0] = c->pending_count != 0;
            CLIENT_UNLOCK(c);
            return reply(c, cmd, r, 1);
        }
#endif
        return n == 2 && !p[0] && !p[1] && reply(c, cmd, r, 1);
    case VCMD_PROTOCOL_VERSION:
        if (n != 1 || p[0] != 4) return false;
        c->version = true;
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        ps5log("gpud vtest PROTOCOL_VERSION client=%s", c->name);
#endif
        return reply(c, cmd, p, 1);
    case VCMD_GET_PARAM:
        if (n != 1 || !c->version) return false;
        r[0] = p[0] == VCMD_PARAM_MAX_TIMELINE_COUNT || p[0] == GPUD_VCMD_PARAM_RESOURCE_IMPORT || p[0] == VCMD_PARAM_PROGRAM;
        r[0] |= (p[0] == VCMD_PARAM_GUEST_GPU || p[0] == VCMD_PARAM_BLOB_TICKETS) && gpud_guest_backend_ready();
#ifdef PS5WL_GPUD
        r[0] |= p[0] == VCMD_PARAM_SUBMIT_STATUS;
        if (p[0] == VCMD_PARAM_TRANSFER_STATUS)
            r[0] = c->transfer_status_enabled = true;
        if (p[0] == VCMD_PARAM_RETIRE_PROOF)
            r[0] = c->virgl_retire_enabled = virgl_proof_enable();
        r[0] |= p[0] == VCMD_PARAM_RETIRE_LIST || p[0] == VCMD_PARAM_RETIRE_LOST;
#ifdef PS5WL_GPUD_INPLACE
        if (p[0] == VCMD_PARAM_ATTACH_RUNS)
            r[0] = atomic_load_explicit(&virgl_rammap_ready, memory_order_acquire) &&
                   !atomic_load(&virgl_rammap_quiescing);
#endif
#ifdef PS5WL_PS5
        if (p[0] == VCMD_PARAM_SCANOUT_EXPORT) {
            /* The core's BOOT gate and anchor probe ask on connections that
             * have no virgl context yet. */
            r[0] = atomic_load(&virgl_init_phase) == VIRGL_AVAILABLE && scanout_mesa_release != NULL;
            /* 2 = 3D images AND dumb (2D) windows: the core then exports a
             * dumb BO's backing runs (SCANOUT_DUMB_BEGIN/RUNS). */
            if (r[0] && gpud_guest_backend_ready() &&
                !atomic_load(&virgl_rammap_quiescing)) r[0] = 2;
        }
#endif
#if defined(PS5WL_GPUD_INPLACE_TEST) && !defined(PS5WL_PS5)
        if (p[0] == VCMD_PARAM_SCANOUT_EXPORT)
            r[0] = gpud_guest_backend_ready() ? 2 : 0;
#endif
#endif
        r[1] = p[0] == VCMD_PARAM_MAX_TIMELINE_COUNT ? 64 : p[0] == VCMD_PARAM_BLOB_TICKETS && r[0] ? BLOB_TICKETS : r[0];
        if (p[0] == VCMD_PARAM_GUEST_GPU && r[0]) r[1] = 2;   /* [1, 2]: pool chunks are 2 MiB, and an empty one can be asked for */
#ifdef PS5WL_GPUD
        if (p[0] == VCMD_PARAM_RETIRE_PROOF && r[0])
            r[1] = VCMD_RETIRE_PROOF_VERSION;      /* [1, 3]: proofs wait for the work started before their request (virgl_native_ready_snap); guest storage has its own (PAGES) */
        if (p[0] == VCMD_PARAM_RETIRE_LIST)
            r[1] = VIRGL_RETIRE_LIST_MAX;
#endif
#ifdef PS5WL_GPUD_SCANOUT_REG
        /* GET_PARAM(0x10A4) -> [valid, value]: value 2 = 3D images and dumb windows. */
        if (p[0] == VCMD_PARAM_SCANOUT_EXPORT && r[0] > 1) r[0] = 1;
#endif
        return reply(c, cmd, r, 2);
    case VCMD_GET_CAPSET: {
        if (n != 2) return false;
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        if (p[0] == 1 || p[0] == 2)
            ps5log("gpud vtest GET_CAPSET virgl request id=%u version=%u thread=%p stack=%p",
                   p[0], p[1], (void *)(uintptr_t)pthread_self(), (void *)&p);
#endif
#ifdef PS5WL_GPUD
        if (virgl_exposed() && (p[0] == 1 || p[0] == 2) && p[1] == 0 && virgl_initialize()) {
            const unsigned index = p[0] - 1;
            uint64_t gl_vram;
            if (index != 1 || !gpud_guest_limits(NULL, &gl_vram))
                return reply(c, cmd, virgl_caps[index].reply, virgl_caps[index].words);
            /* The video memory OpenGL reports is the core's SET_LIMITS gl_vram (MiB in the capset), not the host's. */
            const size_t words = virgl_caps[index].words;
            uint32_t *caps = malloc(words * sizeof(*caps));
            if (!caps) return false;
            memcpy(caps, virgl_caps[index].reply, words * sizeof(*caps));
            union virgl_caps *v = (void *)(caps + 1);
            v->v2.max_video_memory = (uint32_t)(gl_vram >> 20);
            v->v2.capability_bits_v2 |= VIRGL_CAP_V2_VIDEO_MEMORY;
            const bool ok = reply(c, cmd, caps, (uint32_t)words);
            free(caps);
            return ok;
        }
#endif
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        uint64_t begin = now_ms();
        ps5log("gpud vtest GET_CAPSET begin client=%s id=%u version=%u",
               c->name, p[0], p[1]);
#endif
        size_t bytes = gpud_core_capset(NULL);
        uint32_t *caps = calloc(1, bytes + 4);
        if (!caps) return false;
        caps[0] = p[0] == 4 && p[1] == 0 && venus_offered();
        if (caps[0]) gpud_core_capset(caps + 1);
        bool ok = reply(c, cmd, caps, caps[0] ? 1 + bytes / 4 : 1);
        free(caps);
#ifdef PS5WL_PS5
        if (!ok)
            ps5log("gpud vtest GET_CAPSET reply failed client=%s id=%u version=%u",
                   c->name, p[0], p[1]);
#if PS5WL_GPUD_VTEST_TRACE
        ps5log("gpud vtest GET_CAPSET end client=%s bytes=%zu ok=%u elapsed_ms=%llu",
               c->name, bytes, ok, (unsigned long long)(now_ms() - begin));
#endif
#endif
        return ok;
    }
    case VCMD_CONTEXT_INIT:
        if ((n != 1 && (n != 3 || p[0] != 4)) || !c->version) return false;
        /* as upstream vtest_context_init: initialising again with the context's own capset is a no-op, another capset is an error */
        if (c->ctx) return p[0] == 4;
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) return p[0] == c->virgl_capset;
#endif
#ifdef PS5WL_GPUD
        if (virgl_exposed() && (p[0] == 1 || p[0] == 2)) {
            if (!virgl_initialize()) {
#ifdef PS5WL_PS5
                ps5log("gpud vtest CONTEXT_INIT failed fd=%d name=%s capset=%u stage=renderer-init",
                       c->fd, c->name, p[0]);
#endif
                return false;
            }
            c->virgl_owned = util_hash_table_create(virgl_id_hash, virgl_id_equal, virgl_weak_destroy);
            if (!c->virgl_owned) {
#ifdef PS5WL_PS5
                ps5log("gpud vtest CONTEXT_INIT failed fd=%d name=%s capset=%u stage=resources errno=%d",
                       c->fd, c->name, p[0], ENOMEM);
#endif
                return false;
            }
            if (!virgl_make_query_pipe(c)) {
                util_hash_table_destroy(c->virgl_owned);
                c->virgl_owned = NULL;
                return false;
            }
            /* The private EGL context just needs the live display and share
             * root. The client is joined before renderer teardown. */
            virgl_renderer_gl_context prepared = virgl_renderer_prepare_guest_gl(c->name);
            virgl_owner_enter(c);     /* for the unbind of the new context: after the lock, by virgl_owner_leave */
            virgl_begin_guest();      /* nothing to bind: the new context binds itself in publish */
            uint32_t id = virgl_next_ctx < 0x80000000u ? virgl_next_ctx++ : 0;
            virgl_unlock_armed = true;       /* the new context's first bind lends the lock (vrend 0185); the context is private until published */
            int rc = virgl_renderer_publish_guest_gl(id, p[0], strlen(c->name),
                                                     c->name, prepared);
            virgl_unlock_armed = false;
            if (rc) {
                virgl_end();
                virgl_owner_leave(c);
                util_hash_table_destroy(c->virgl_owned);
                c->virgl_owned = NULL;
#ifdef PS5WL_PS5
                ps5log("gpud vtest CONTEXT_INIT failed fd=%d name=%s capset=%u ctx=%u stage=vrend-create rc=%d",
                       c->fd, c->name, p[0], id, rc);
#endif
                return false;
            }
            c->virgl_ctx = id;
            c->virgl_gl = virgl_renderer_context_gl_handle(id);
            c->virgl_capset = p[0];
            virgl_contexts_created++;
            GPUD_PF_START(at);
            GPUD_PF_MARK(GPUD_VTEST_CONTEXT, at, gpud_pf_request(), gpud_pf_vctx(c), p[0]);
            /* publish left the new context current: virgl_end must not release it under the lock (that eglMakeCurrent waited 2.5-4.3 s
             * in the driver on pf253, with every other GL client behind the lock) */
            virgl_prebound_gl = c->virgl_gl;
#if defined(PS5WL_GPUD_TEST_SLOW_GL_FENCE) && !defined(PS5WL_PS5)
            virgl_test_slow_unbind = !strcmp(c->name, "slow-native-context-unbind");
#endif
            virgl_flush_all_deferred_locked(c);
            virgl_end();
            virgl_owner_leave(c);
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
            ps5log("gpud vtest CONTEXT_INIT ok fd=%d name=%s capset=%u ctx=%u",
                   c->fd, c->name, p[0], id);
#endif
            return true;
        }
#endif
        if (p[0] != 4 || !venus_offered()) return false;
        c->ctx = gpud_core_context_create(c->name, retire, venus_context_lost, c);
        if (c->ctx && n == 3) vkr_renderer_set_program(c->ctx, p[1] | (uint64_t)p[2] << 32);
        {
            GPUD_PF_START(at);
            GPUD_PF_MARK(GPUD_VTEST_CONTEXT, at, gpud_pf_request(), gpud_pf_vctx(c), p[0]);
        }
#ifdef PS5WL_PS5
        if (capture && c->ctx) {
            ps5wl_gpu_trace_bind_venus_context(capture, c->ctx, c->capture_id);
            /* Guest/direct-pool writes and vkr ring reads are not observable
             * at this vtest boundary. Even a future ring hook alone cannot
             * certify the input backing: fail closed, keep gpud functional. */
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture Venus direct-pool guest bytes inaccessible");
        }
#endif
        if (c->ctx) venus_log_sched("vtest", c->ctx, 0, 0);
#ifdef PS5WL_PS5
        if (!c->ctx || PS5WL_GPUD_VTEST_TRACE)
            ps5log("gpud vtest CONTEXT_INIT %s fd=%d name=%s capset=4 ctx=%u",
                   c->ctx ? "ok" : "failed", c->fd, c->name, c->ctx);
#endif
        return c->ctx != 0;
    case VCMD_RESOURCE_CREATE_BLOB: {
#if PS5WL_GPUD && PS5WL_GPUD_HOST3D
        if (c->virgl_ctx) {
            if (n != 7) return false;
            int fd = -1;
            GPUD_PF_START(at);
            uint32_t status = virgl_create_blob(c, p, &fd);
            GPUD_PF_END(GPUD_BLOB_CREATE, at, gpud_pf_request(), gpud_pf_pair(p[6], status == 0), u64(p + 2));
            if (status) {
                uint32_t error[2] = {0, status};
                return reply(c, cmd, error, 2); /* No record/fd; context stays live. */
            }
            bool ok = reply(c, cmd, &p[6], 1);
            if (ok && fd >= 0) ok = send_fd(c, fd, p[6], false);
            if (fd >= 0) close(fd);
            return ok;
        }
#endif
        /* A valid Venus request may still run out of pool/SHM backing.
         * Return a resource-local refusal, never EOF the whole context.
         * The core's six-word blob wire accepts [0, errno] on 13n onward. */
        if (n != 6 || !c->ctx || p[0] != VCMD_BLOB_TYPE_HOST3D ||
            !u64(p+2) || u64(p+2) > UINT64_MAX - 16383 ||
            (p[1] & ~7u)) {
            const uint32_t error[2] = {0, EINVAL};
            sync_trace("venus blob refuse ctx=%u reason=invalid-request words=%u type=%u status=%u",
                       c->ctx, n, n ? p[0] : 0, error[1]);
            return reply(c, cmd, error, 2);
        }
        if (c->resources >= RESOURCE_LIMIT) {
            const uint32_t error[2] = {0, ENOMEM};
            sync_trace("venus blob refuse ctx=%u reason=resource-limit live=%u limit=%u status=%u",
                       c->ctx, c->resources, RESOURCE_LIMIT, error[1]);
            return reply(c, cmd, error, 2);
        }
        uint32_t id = gpud_core_new_resource_id();           /* S1: unique across all connections */
        if (!id) {
            const uint32_t error[2] = {0, ENOMEM};
            sync_trace("venus blob refuse ctx=%u reason=resource-ids-exhausted status=%u",
                       c->ctx, error[1]);
            return reply(c, cmd, error, 2);
        }
        GPUD_PF_START(resource_at);
        GPUD_PF_MARK(GPUD_VTEST_RESOURCE, resource_at, gpud_pf_request(), id, u64(p + 4));
        struct gpud_blob backing;
        if (!gpud_core_blob(c->ctx, id, u64(p+4), u64(p+2), p[1], &backing)) {
            const uint32_t error[2] = {0, ENOMEM};
            sync_trace("venus blob refuse ctx=%u id=%u size=%llu flags=0x%x reason=backing-unavailable status=%u",
                       c->ctx, id, (unsigned long long)u64(p+2), p[1], error[1]);
            return reply(c, cmd, error, 2);
        }
        c->resources++;
        if (backing.fd >= 0) {
            struct stat st;
            if (fstat(backing.fd, &st) || !owned_add(c, id, &st)) {
                close(backing.fd);
                return false; /* do not export untracked backing */
            }
        }
        bool ok = reply(c, cmd, &id, 1);
        if (ok && backing.fd >= 0) ok = send_fd(c, backing.fd, id, false);
        if (backing.fd >= 0) close(backing.fd);
        return ok;
    }
    case VCMD_SET_LIMITS:
        if (n != 4) return false;
        gpud_guest_set_limits(u64(p), u64(p + 2));
        return reply(c, cmd, r, 1);
    case VCMD_POOL_GIVE:
        r[0] = guest_runs_chunk(c, cmd, p, n, 1);
        if (r[0] == EINPROGRESS) {
            r[0] = 0;
        } else if (!r[0]) {
            r[0] = (uint32_t)gpud_guest_pool_give(c->runs_args[0], c->runs_rx.runs, c->runs_rx.total);
            gpud_guest_runs_reset(&c->runs_rx);
        }
#ifdef PS5WL_PS5
        /* The guest's GPU driver does not start without its first chunks, and the core tells it only "out of memory". */
        if (r[0]) ps5log("gpud pool chunk refused index=%u errno=%u", n ? p[0] : 0, r[0]);
#endif
        return reply(c, cmd, r, 1);
    case VCMD_POOL_TAKE:
        if (n != 2) return false;
        r[1] = p[0];
        r[0] = (uint32_t)gpud_guest_pool_take(&r[1], p[1]);
        return reply(c, cmd, r, 2);
    case VCMD_POOL_SUBSCRIBE:
        return !n && guest_pool_subscription(c);
    case VCMD_GUEST_PAGES_RELEASE: {
        if (n) return false;
        uint32_t status = 0;
#ifdef PS5WL_GPUD
        status = virgl_guest_pages_release();
#endif
        if (gpud_guest_changing()) status = EBUSY;   /* a mapping in progress: its bytes are counted, its outcome not known yet */
        if (!status) gpud_guest_heap_keep();   /* what the process's own heap still has in the guest's chunks stays; the next TAKE of each succeeds */
        const uint64_t bytes = gpud_guest_mapped_bytes();
        const uint32_t out[3] = {status, (uint32_t)bytes, (uint32_t)(bytes >> 32)};
        return reply(c, cmd, out, 3);
    }
    case VCMD_RESOURCE_CREATE_BLOB_PAGES: {
        uint32_t out[2] = {0};
        out[0] = venus_blob_pages(c, cmd, 6, p, n, &out[1]);
        if (out[0] == EINPROGRESS) out[0] = 0;
        return reply(c, cmd, out, guest_runs_last(p, n, 6) ? 2 : 1);
    }
    case VCMD_RESOURCE_CREATE_BLOB_TICKET: {
        uint32_t out[5] = {0};
        out[0] = venus_blob_pages(c, cmd, 7, p, n, &out[1]);
        if (out[0] == EINPROGRESS) out[0] = 0;
        const bool last = guest_runs_last(p, n, 7);
        if (last && !out[0]) blob_tickets_grant(c, out + 2);
        return reply(c, cmd, out, last ? 5 : 1);
    }
    case VCMD_SIZE_3D: {
        if (n != 11) return false;
        uint32_t out[4] = {ENODEV};
#ifdef PS5WL_GPUD
        out[0] = virgl_size_3d(p, out + 1);
#endif
        return reply(c, cmd, out, 4);
    }
    case VCMD_CREATE_GLOBAL_STORAGE:
#ifdef PS5WL_GPUD
        r[0] = guest_runs_chunk(c, cmd, p, n, 11);
        if (r[0] == EINPROGRESS) r[0] = 0;
        else if (!r[0]) r[0] = virgl_create_global_storage(c);
#else
        r[0] = ENODEV;
#endif
        return reply(c, cmd, r, 1);
    case GPUD_VCMD_RESOURCE_IMPORT: {
        if (n != 4 || !c->version) return false;
        if (p[3] == 1) {
            /* a guest-page blob of another context: no descriptor follows */
#ifdef PS5WL_GPUD
            if (c->virgl_ctx)
                r[0] = virgl_import_venus_pages(c, p[0], u64(p + 1));
            else
#endif
            r[0] = c->ctx ? venus_import_pages(c, p[0], u64(p + 1)) : EINVAL;
            return reply(c, cmd, r, 1);
        }
#ifdef PS5WL_GPUD
        if (!c->ctx && !c->virgl_ctx) return false;
#else
        if (!c->ctx) return false;
#endif
        /* Always consume the descriptor before replying, even on a semantic
         * failure. A missing descriptor is a broken wire, not an import error. */
        GPUD_PF_START(at);
        int fd = recv_fd(c);
        if (fd < 0) return false;
#ifdef PS5WL_PS5
        if (capture) ps5wl_gpu_trace_incomplete(capture,
            "gpu wire capture imported FD live guest writes inaccessible");
#endif
        uint64_t size = u64(p+1);
        struct stat st;
        r[0] = EINVAL;
        if (p[0] && size && !p[3] && c->resources < RESOURCE_LIMIT &&
            !fstat(fd, &st) && st.st_size >= 0 && (uint64_t)st.st_size >= size) {
#ifdef PS5WL_GPUD
            if (c->virgl_ctx) {
                r[0] = virgl_import_venus_shm(c, p[0], size, &st, &fd);
            } else
#endif
            {
                r[0] = gpud_core_import(c->ctx, p[0], fd, (uint64_t)st.st_size);
                fd = -1;
                if (!r[0]) {
                    c->resources++;
                    if (!owned_add(c, p[0], &st)) return false;
                }
            }
        }
        if (fd >= 0) close(fd);
        GPUD_PF_END(GPUD_BLOB_IMPORT, at, gpud_pf_request(), gpud_pf_pair(p[0], r[0]), size);
        return reply(c, cmd, r, 1);          /* logical errors keep the client */
    }
#ifdef PS5WL_GPUD
    case VCMD_RESOURCE_CREATE_GLOBAL:
        if (n != 11) return false;
        r[0] = virgl_create_global(c, p, NULL);
#if PS5WL_GPUD_LOG_FWD
        if (r[0]) gpud_refusal_note("CREATE_GLOBAL", r[0], c, p[0], p, n);
#endif
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_ATTACH_GLOBAL:
        if (n != 1) return false;
        r[0] = virgl_attach_global(c, p[0]);
#if PS5WL_GPUD_LOG_FWD
        if (r[0]) gpud_refusal_note("ATTACH_GLOBAL", r[0], c, p[0], p, n);
#endif
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_TRANSFER_LAYOUT: {
        if (n != 10 || !c->virgl_ctx) return false;
        uint32_t layout[6] = {0};
        const struct gpud_virgl_resource *res = virgl_owned(c, p[0]);
        if (res && res->venus_import) {
            struct gpud_virgl_resource shape;
            virgl_begin();
            virgl_layout(virgl_import_shape(res, &shape), p, layout);
            virgl_end();
        } else {
            virgl_layout(res, p, layout);
        }
        return reply(c, cmd, layout, 6);
    }
#ifdef PS5WL_GPUD_INPLACE
    case VCMD_RESOURCE_ATTACH_RUNS:
        /* A rejected resource does NOT close the connection. Core returns a
         * guest error for this resource; it never retries through staging. */
        r[0] = virgl_attach_runs(c, p, n);
#if PS5WL_GPUD_LOG_FWD
        if (r[0]) gpud_refusal_note("ATTACH_RUNS", r[0], c, n >= 1 ? p[0] : 0, p, n);
#endif
        return reply(c, cmd, r, 1);
#endif
#ifdef PS5WL_PS5
    case VCMD_RESOURCE_ATTACH_BACKING:
    case VCMD_RESOURCE_DETACH_BACKING:
    case VCMD_RESOURCE_STAGING_PUSH:
    case VCMD_RESOURCE_STAGING_PULL:
    case VCMD_RESOURCE_STAGING_RELEASE:
        /* Old copy-based commands must not be usable on the PS5, including
         * if an older core accidentally connects to this newer gpud. */
        r[0] = EOPNOTSUPP;
        return reply(c, cmd, r, 1);
#else
    case VCMD_RESOURCE_ATTACH_BACKING:
        if (n != 3) return false;
        r[0] = virgl_attach_backing(c, p[0], u64(p + 1));
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_DETACH_BACKING:
        if (n != 1) return false;
        r[0] = virgl_detach_owned_backing(c, p[0]);
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_STAGING_PUSH:
        if (n < 4 || p[3] > VIRGL_STAGING_MAX ||
            (uint64_t)(n - 4) * 4 < p[3] ||
            (uint64_t)(n - 4) * 4 >= (uint64_t)p[3] + 4) return false;
        r[0] = virgl_staging_push(c, p);
        return reply(c, cmd, r, 1);
    case VCMD_RESOURCE_STAGING_PULL:
        if (n != 4) return false;
        return virgl_staging_pull(c, cmd, p);
    case VCMD_RESOURCE_STAGING_RELEASE:
        if (n != 4) return false;
        r[0] = virgl_staging_release(c, p);
        return reply(c, cmd, r, 1);
#endif
#endif /* PS5WL_GPUD: global resource commands */
    case VCMD_TRANSFER_GET:
    case VCMD_TRANSFER_PUT:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) {
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
            ph_trace_begin(c->virgl_ctx, c->ctx, cmd, n);
            bool ok = virgl_transfer(c, cmd, p, n);
            ph_trace_commit(c->name, ph_trace_close());
            return ok;
#else
            return virgl_transfer(c, cmd, p, n);
#endif
        }
#endif
        return false;
    case VCMD_SUBMIT_CMD:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx && n > 0) {
            virgl_begin_guest();
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_VREND_SUBMIT);
#endif
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
            ph_trace_begin(c->virgl_ctx, c->ctx, cmd, n);
#endif
            int rc = virgl_submit_cmd_unlocked_compile(c, p, n);
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
            uint64_t trace_end = ph_trace_close();
#endif
#if PS5WL_GPUD_SLOW_REQUEST
            slow_stage_set(SLOW_VREND);
#endif
            virgl_end();
#if PS5WL_GPUD_PHASE_HIST && defined(PS5WL_PS5)
            ph_trace_commit(c->name, trace_end);
#endif
            return !rc;
        }
#endif
        return false;
#ifdef PS5WL_GPUD
    case VCMD_RETIRE_LIST: return virgl_rlist_command(c, p, n);
#endif
    case VCMD_RESOURCE_RETIRE:
        if (n == 4 && p[0] == VR_PROOF_GUEST_BLOB) {
            /* [6, id, nonce]: a guest-page Venus blob's pages, by id, on any connection (the core asks on its memory connection) */
            const uint32_t status = p[1] && u64(p + 2) ? gpud_core_retire_blob(p[1]) : GPUD_GUEST_RETIRE_REFUSED;
            return reply(c, cmd, (const uint32_t[]){status, p[0], p[1], p[2], p[3]}, 5);
        }
#ifdef PS5WL_GPUD
        if (n == 4 && p[0] == VR_PROOF_PAGES) {
            const uint32_t status = p[1] && u64(p + 2) ? virgl_pages_status(p[1]) : VR_PROOF_REFUSED;
            return reply(c, cmd, (const uint32_t[]){status, p[0], p[1], p[2], p[3]}, 5);
        }
        if (n == 4 && p[0] == VR_PROOF_LOST) {
            const uint32_t status = p[1] && u64(p + 2) ? virgl_lost_status(p[1]) : VR_PROOF_REFUSED;
            return reply(c, cmd, (const uint32_t[]){status, p[0], p[1], p[2], p[3]}, 5);
        }
        if (c->virgl_ctx || !c->ctx) return virgl_retire_command(c, p, n);
#endif
        return false;
    case VCMD_CONTEXT_CLOSING:
        /* no payload, no reply: the guest's file is closing, its devices go before its UNREFs arrive */
        if (n || !c->ctx) return false;
        gpud_core_context_closing(c->ctx);
        return true;
#ifdef PS5WL_GPUD
    case VCMD_GET_LAST_SUBMIT_STATUS:
        /* Wire: [0, 0x109] -> [1, 0x109, positive_errno].
         * Only the virgl context that submitted may consume its status. */
        if (n || !c->virgl_ctx) {
            /* A malformed status query is a per-command error, not a
             * transport failure: leave a still-live virgl socket usable. */
            r[0] = EPROTO;
#ifdef PS5WL_PS5
            ps5log("gpud vtest submit-status protocol-error fd=%d ctx=%u words=%u status=%u",
                   c->fd, c->virgl_ctx, n, r[0]);
#endif
            return reply(c, cmd, r, 1);
        }
        r[0] = c->last_submit_status;
        if (r[0] && (++c->submit_status_errors <= 8 ||
                     c->submit_status_errors % 256 == 0))
            sync_trace("virgl submit-status ctx=%u status=%u previous_words=%u first_cmd=%#x renderer_rc=%d repeat=%u",
                       c->virgl_ctx, r[0], c->last_submit_words,
                       c->last_submit_command, c->last_submit_renderer_rc,
                       c->submit_status_errors);
        c->last_submit_status = 0;
        return reply(c, cmd, r, 1);
#ifdef PS5WL_GPUD_SCANOUT_REG
    case VCMD_SCANOUT_DUMB_BEGIN: {
        uint32_t out[3] = {0};
        uint32_t status = scanout_dumb_begin(c, p, n, out);
        if (status) {
            out[0] = status;
            ps5log("gpud dumb scanout begin refused client=%s status=%u (never copied)", c->name, status);
            return reply(c, cmd, out, 1);
        }
        GPUD_PF_START(at);
        GPUD_PF_MARK(GPUD_VTEST_SCANOUT, at, gpud_pf_request(), n == 6 ? p[5] : 0, u64(out + 1));
        return reply(c, cmd, out, 3);
    }
    case VCMD_SCANOUT_DUMB_RUNS: {
        uint32_t out[4 + PS5WL_SCANOUT_DESC_WORDS] = {0};
        bool last = false;
        uint32_t status = scanout_dumb_runs(c, p, n, out, &last);
        if (status) {
            out[0] = status;
            ps5log("gpud dumb scanout runs refused client=%s status=%u (never copied)", c->name, status);
            return reply(c, cmd, out, 1);
        }
        return reply(c, cmd, out, last ? 2 + out[1] : 1);
    }
    case VCMD_SCANOUT_RELEASE:
        r[0] = n != 2 ? EINVAL : scanout_release_handle(c, u64(p));
        if (n == 2) {
            GPUD_PF_START(at);
            GPUD_PF_MARK(GPUD_VTEST_SCANOUT, at, gpud_pf_request(), 0, u64(p));
        }
        return reply(c, cmd, r, 1);
#endif
#ifdef PS5WL_PS5
    case VCMD_SCANOUT_BLOB_EXPORT: {
        uint32_t out[4 + PS5WL_SCANOUT_DESC_WORDS] = {0};
        GPUD_PF_START(at);
        uint32_t status = n == 10 ? scanout_blob_export(c, p, out) : EINVAL;
        GPUD_PF_END(GPUD_VTEST_BLOB_SCANOUT, at, gpud_pf_request(),
                    n == 10 ? p[0] : 0, status ? status : u64(out + 2));
        if (status) {
            out[0] = status;
            out[1] = 0;
            ps5log("gpud Venus blob scanout export refused client=%s ctx=%u res=%u status=%u (never copied)",
                   c->name, c->ctx, n == 10 ? p[0] : 0, status);
        }
        return reply(c, cmd, out, 2 + out[1]);
    }
    case VCMD_SCANOUT_EXPORT: {
        uint32_t out[4 + PS5WL_SCANOUT_DESC_WORDS] = {0};
        uint32_t status = n != 1 ? EINVAL :
                          virgl_scanout_export(c, p[0], out);
        if (status) {
            out[0] = status;
            out[1] = 0;
            ps5log("gpud scanout export refused client=%s res=%u status=%u (never copied)",
                   c->name, n == 1 ? p[0] : 0u, status);
        } else {
            GPUD_PF_START(at);
            GPUD_PF_MARK(GPUD_VTEST_SCANOUT, at, gpud_pf_request(), p[0], u64(out + 2));
        }
        return reply(c, cmd, out, 2 + out[1]);
    }
#endif
#endif
    case VCMD_RESOURCE_UNREF:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) {
            if (n != 1 || !virgl_owned(c, p[0])) return false;
            virgl_begin();
            struct virgl_ref *ref = virgl_owned_ref(c, p[0]);
            if (ref) virgl_drop_ref(c, ref, true, false, false); /* no native proof on legacy UNREF */
            virgl_end();
            return true;
        }
#endif
        if (n != 1 || !c->ctx || !p[0] || !gpud_core_unref(c->ctx, p[0])) return false;
        if (c->resources) c->resources--;
        owned_remove(c, p[0]);
        return true;
    case VCMD_SUBMIT_CMD2:
#ifdef PS5WL_GPUD
        if (c->virgl_ctx) c->defer_next = virgl_next_request_is_submit(c);
#endif
        return submit(c, p, n);
    case VCMD_SYNC_CREATE: {
        if (n != 2) return false;
        CLIENT_LOCK(c);
        /* Ids are handed out in order; once LIMIT ids exist, a released one (SYNC_UNREF) that no pending submit or wait still names is
         * reused, as upstream vtest recycles its sync objects. A Venus client creates and destroys syncs for every VkFence/VkSemaphore
         * over its whole life: never reusing them dropped the connection after 4096. */
        uint32_t id = c->sync_count < LIMIT ? c->sync_count++ : sync_reusable(c);
        if (id) c->syncs[id] = (struct sync){u64(p), true};
        CLIENT_UNLOCK(c);
        if (!id) return false;
        GPUD_PF_START(at);
        GPUD_PF_MARK(GPUD_SYNC_VALUE, at, gpud_pf_request(), id, u64(p));
        r[0] = id;
        return reply(c, cmd, r, 1);
    }
    case VCMD_SYNC_UNREF: case VCMD_SYNC_READ: case VCMD_SYNC_WRITE: {
        if (n != (cmd == VCMD_SYNC_WRITE ? 3u : 1u)) return false;
        CLIENT_LOCK(c);
        bool ok = valid_sync(c, p[0]);
        uint64_t value = 0;
        if (ok) {
            if (cmd == VCMD_SYNC_WRITE)
                c->syncs[p[0]].value = u64(p+1);
            else if (cmd == VCMD_SYNC_UNREF)
                c->syncs[p[0]].live = false;
            value = c->syncs[p[0]].value;
            GPUD_PF_START(at);
            GPUD_PF_MARK(GPUD_SYNC_VALUE, at, gpud_pf_request(), p[0], value);
            if (cmd == VCMD_SYNC_WRITE) check_waits(c, 0);
        }
        CLIENT_UNLOCK(c);
        return ok && (cmd != VCMD_SYNC_READ || reply(c, cmd, &value, 2));
    }
    case VCMD_SYNC_WAIT: {
        if (n < 2 || (n-2)%3 || (n-2)/3 > LIMIT || p[0] & ~VCMD_SYNC_WAIT_FLAG_ANY) return false;
        unsigned count = (n-2)/3;
        struct waiting *w = calloc(1, sizeof(*w) + count * sizeof(struct point));
        if (!w) return false;
        int fds[2];
        GPUD_PF_START(at);
        if (pipe(fds)) { free(w); return false; }
        w->readfd = fds[0]; w->writefd = fds[1];
        fcntl(fds[0], F_SETFD, FD_CLOEXEC); fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#ifdef PS5WL_PS5
        if (capture && c->next_wait_slot == UINT64_MAX)
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture sync slot IDs exhausted");
#endif
#if defined(PS5WL_PS5) || PS5WL_PF
        w->capture_slot = ++c->next_wait_slot;
#endif
        w->any = p[0] & VCMD_SYNC_WAIT_FLAG_ANY; w->count = count;
        w->deadline = p[1] == UINT32_MAX ? UINT64_MAX : now_ms() + p[1];
#if PS5WL_PF
        w->pf_request = gpud_pf_request();
        w->pf_start = at;
#endif
        CLIENT_LOCK(c);
        bool ok = c->waiting_count < LIMIT;
        for (unsigned i = 0; i < count; i++) {
            uint32_t *s = &p[2+i*3];
            if (!valid_sync(c, s[0])) { ok = false; break; }
            w->points[i] = (struct point){s[0], u64(s+1)};
        }
        bool ready = !w->any;
        for (unsigned i = 0; ok && i < count; i++) {
            bool point_ready = c->syncs[w->points[i].id].value >= w->points[i].value;
            if (w->any) ready |= point_ready; else ready &= point_ready;
        }
        CLIENT_UNLOCK(c);
#if PS5WL_PF
        if (at && ok) {
            GPUD_PF_END(GPUD_VTEST_WAIT_FD, at, w->pf_request, gpud_pf_pair(count, p[1]), ready);
            for (unsigned i = 0; i < count; i++)
                GPUD_PF_MARK(GPUD_WAIT_POINT, at, w->pf_request, w->points[i].id, w->points[i].value);
        }
#endif
        /* The socket belongs to this worker. A fence callback may advance
         * the timeline while TX blocks; it doesn't own this reply or w. */
        if (ok && !ready && p[1] == 0) {
            /* a poll that is not ready: an fd that never becomes readable and never hangs up (VK_TIMEOUT in the guest) */
            if (!c->never_open && !pipe(c->never_fds)) {
                fcntl(c->never_fds[0], F_SETFD, FD_CLOEXEC); fcntl(c->never_fds[1], F_SETFD, FD_CLOEXEC);
                c->never_open = true;
            }
            sync_trace_verbose("wait-create ctx=%u points=%u any=%u timeout_ms=0 not-ready", c->ctx, count, w->any);
            ok = c->never_open && reply(c, cmd, NULL, 0) && send_fd(c, c->never_fds[0], w->capture_slot, true);
            close(fds[0]); close(fds[1]); free(w);
            return ok;
        }
        if (ok && ready) {
            /* Already reached: the fd must be readable when the guest receives it. The guest polls right after the reply (a zero-timeout
             * vkWaitSemaphores/vkGetFenceStatus); writing after send_fd let that poll run first and answer VK_TIMEOUT for a signalled
             * sync (dEQP-VK.synchronization.basic.timeline_semaphore.wait_for_*). Upstream writes before replying too. */
            char byte = 1;
            ssize_t written;
            GPUD_PF_START(signal_at);
            do { written = write(fds[1], &byte, 1); } while (written < 0 && errno == EINTR);
            gpud_pf_signal(w, signal_at, 0, written == 1);
            sync_trace_verbose("wait-create ctx=%u points=%u any=%u timeout_ms=%u ready", c->ctx, count, w->any, p[1]);
            ok = written == 1 && reply(c, cmd, NULL, 0) && send_fd(c, fds[0], w->capture_slot, true);
#ifdef PS5WL_PS5
            if (capture && ok)
                ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_FD_SIGNAL, VCMD_SYNC_WAIT,
                                     PS5WL_GPU_TRACE_TO_CLIENT | PS5WL_GPU_TRACE_FD_SYNC, w->capture_slot, 0, &byte, 1, NULL, 0);
#endif
            close(fds[0]); close(fds[1]); free(w);
            return ok;
        }
        if (ok) {
            /* Send before publishing: an immediate callback must not close the fd. */
            sync_trace_verbose("wait-create ctx=%u points=%u any=%u timeout_ms=%u",
                       c->ctx, count, w->any, p[1]);
            ok = reply(c, cmd, NULL, 0) && send_fd(c, fds[0], w->capture_slot, true);
            if (ok) {
                CLIENT_LOCK(c);
                w->next = c->waiting;
                c->waiting = w;
                c->waiting_count++;
                check_waits(c, 0); /* includes completions during the send */
                CLIENT_UNLOCK(c);
            }
        }
        if (!ok) { close(fds[0]); close(fds[1]); free(w); }
        return ok;
    }
    default: return false;
    }
}
/* The request buffer of one connection. Every request used to malloc its payload and free it when the command returned: a SUBMIT_CMD2
 * with a few thousand draws is hundreds of KiB, tens of times a second, and on the console's libc each of those became a region of its
 * own (R43t: the anonymous map grew by ~0.2 region per submit/transfer and was never returned). The buffer is kept between requests,
 * grown (never shrunk) to the largest request up to PAYLOAD_KEEP_BYTES, and freed with the connection; a request above that is a
 * one-off allocation freed when its command returns. The buffer is lent to one command at a time: command() never keeps a pointer into
 * the payload after it returns. */
#define PAYLOAD_KEEP_BYTES (1u << 20)
#define PAYLOAD_GRANULE (16u << 10)
struct payload_pool {
    uint32_t *buf;
    size_t cap;
    size_t oneoff_bytes;  /* size of the lent one-off block, 0 when the pooled buffer (or nothing) is lent */
};
static uint32_t *payload_get(struct payload_pool *pool, size_t bytes)
{
    if (!bytes) return NULL;
    if (bytes > PAYLOAD_KEEP_BYTES) {
        uint32_t *one = malloc(bytes);
        if (!one) return NULL;
        pool->oneoff_bytes = bytes;
        return one;
    }
    if (pool->cap < bytes) {
        size_t cap = (bytes + PAYLOAD_GRANULE - 1) & ~(size_t)(PAYLOAD_GRANULE - 1);
        uint32_t *grown = malloc(cap);
        if (!grown) return NULL;
        if (pool->buf) {
            free(pool->buf);
        }
        pool->buf = grown;
        pool->cap = cap;
    }
    return pool->buf;
}
static void payload_put(struct payload_pool *pool, uint32_t *payload)
{
    if (!payload || payload == pool->buf) return;
    pool->oneoff_bytes = 0;
    free(payload);
}
static void payload_pool_free(struct payload_pool *pool)
{
    if (!pool->buf) return;
    free(pool->buf);
    pool->buf = NULL;
    pool->cap = 0;
}
static void *client_main(void *opaque)
{
    struct client *c = opaque;
#if PS5WL_PF
    struct gpud_pf_thread *const pf_thread = gpud_pf_thread_start();
    uint64_t pf_read_ready = 0, pf_read_start = 0, pf_read_cpu = 0, pf_recv_before = 0;
#endif
    {   /* the thread's MXCSR before the default environment is set: the first few are logged (the console's threads start with FTZ/DAZ) */
        static atomic_uint fp_logged;
        const uint32_t mxcsr_before = ps5wl_fp_mode_default();
        if (atomic_fetch_add(&fp_logged, 1) < 6)
            ps5log("gpud fp-mode: client thread MXCSR before=0x%x after=0x%x (FTZ=0x8000 DAZ=0x40)", mxcsr_before, (unsigned)PS5WL_MXCSR_DEFAULT);
    }
#if PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    c->watch->thread = pthread_self();
    c->watch->tid = gss_self_tid();
    atomic_store(&c->watch->thread_set, true);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
    struct slow_request slow = {0};
    uint32_t request_cmd = 0;
    slow_current = &slow;
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    struct gpud_profile profile;
    gpud_profile_init(&profile, "gpud-vtest-client");
#endif
    uint32_t h[2], *payload = NULL;
    struct payload_pool payload_pool = {0};
    uint32_t last_cmd = 0, last_words = 0;
    uint64_t commands = 0, recv_bytes = 0;
    const char *close_reason = "unknown";
    int close_detail = 0;
    size_t got = 0, needed = sizeof(h);
    bool header = true;
#ifdef PS5WL_GPUD
    bool put_header = false, push_header = false;
    uint64_t virgl_query_due = 0;
    unsigned virgl_query_failures = 0;   /* owner polls in a row that retired nothing (gpud_query_retry.h) */
#if PS5WL_GPUD_PHASE_HIST
    uint64_t virgl_query_first_fail_ns = 0;
#endif
#endif
#if PS5WL_GPUD_VTEST_TRACE
    uint64_t last_started_ms = now_ms(), last_ended_ms = last_started_ms;
    bool idle_reported = false;
#endif
    for (;;) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("vtest-client");
#endif
        struct pollfd pfd[] = {
            {c->fd, POLLIN, 0},
#ifdef PS5WL_GPUD
            {c->virgl_query_wake[0], POLLIN, 0},
#endif
        };
#ifdef PS5WL_GPUD
        /* between requests: a fence left pending by a submit is issued unless the next request is itself a queued SUBMIT_CMD2 */
        if (c->deferred_fence && header && !got && !virgl_next_request_is_submit(c)) {
            virgl_owner_enter(c);
            if (c->virgl_ctx) virgl_fence_flush_deferred(c);
            virgl_owner_leave(c);
        }
#endif
#ifdef PS5WL_PS5
        gpud_worker_phase(c, GPUD_WORKER_POLL, last_cmd);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        struct gpud_profile_stamp start = gpud_profile_now();
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        if (slow.active) slow_stage_set(SLOW_SOCKET_WAIT);
#endif
        int timeout = wait_timeout(c);
#ifdef PS5WL_GPUD
        if (virgl_query_due) {
            const uint64_t now = now_ms();
            const int delay = virgl_query_due > now ? (int)(virgl_query_due - now) : 0;
            if (timeout < 0 || timeout > delay) timeout = delay;
        }
#endif
        int ready = poll(pfd, sizeof(pfd) / sizeof(pfd[0]), timeout);
#if PS5WL_PF
        if (ready > 0 && (pfd[0].revents & POLLIN) && header && !got && !pf_read_ready) {
            pf_read_ready = gpud_pf_begin();
            pf_recv_before = recv_bytes;
        }
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        if (slow.active) slow_stage_set(SLOW_DISPATCH);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        gpud_profile_add(&profile, GPUD_POLL, start, gpud_profile_now());
        gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 0);
#endif
        CLIENT_LOCK(c); check_waits(c, 0); CLIENT_UNLOCK(c);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { close_reason = "poll-error"; close_detail = errno; break; }
        if (pfd[0].revents & (POLLERR | POLLNVAL)) {
            close_reason = "poll-error"; close_detail = pfd[0].revents; break;
        }
        /* POLLIN and POLLHUP may arrive together: drain the last command
         * before declaring peer EOF, so an orderly half-close keeps its reply. */
        if ((pfd[0].revents & POLLHUP) && !(pfd[0].revents & POLLIN)) {
            close_reason = "peer-poll-hup"; close_detail = pfd[0].revents; break;
        }
#ifdef PS5WL_GPUD
        if ((pfd[1].revents & POLLIN) || (virgl_query_due && virgl_query_due <= now_ms())) {
            bool retry = false, peer_busy = false;
            const bool serviced = virgl_poll_client_queries(c, &retry, &peer_busy);
#if PS5WL_GPUD_PHASE_HIST
            if (!serviced) atomic_fetch_add_explicit(&ph_qpoll_busy, 1, memory_order_relaxed);
            else if (peer_busy) atomic_fetch_add_explicit(&ph_qpoll_peer, 1, memory_order_relaxed);
            else if (retry) atomic_fetch_add_explicit(&ph_qpoll_blocked, 1, memory_order_relaxed);
            else atomic_fetch_add_explicit(&ph_qpoll_ok, 1, memory_order_relaxed);
            if (serviced && !retry && virgl_query_failures) ph_record(&ph_qpoll_wait, ph_now_ns() - virgl_query_first_fail_ns);
            if (!virgl_query_failures && (!serviced || retry)) virgl_query_first_fail_ns = ph_now_ns();
#endif
            if (serviced && !retry) {
                virgl_query_failures = 0;
                virgl_query_due = 0;
            } else {
                /* the poll retired nothing: the renderer lock was not free or a peer's submit holds a resource this context shares (a short wait: the
                 * holder is in the middle of a submit) or a query had no result yet (a backed-off wait).  A fixed 20 ms here made every KWin
                 * composite beside a game two vblanks late. */
                virgl_query_failures += virgl_query_failures < 64;
                virgl_query_due = now_ms() + gpud_query_retry_ms(virgl_query_failures, !serviced || peer_busy);
            }
        }
#endif
        if (!(pfd[0].revents & POLLIN)) {
#if PS5WL_GPUD_VTEST_TRACE
            uint64_t idle_ms = now_ms() - last_ended_ms;
            if (c->ctx && commands && !idle_reported && idle_ms >= 5000) {
                CLIENT_LOCK(c);
                unsigned pending = c->pending_count, waits = c->waiting_count;
                CLIENT_UNLOCK(c);
                sync_trace("client-idle fd=%d name=%s ctx=%u cmd=%u words=%u start_ms=%llu end_ms=%llu idle_ms=%llu commands=%llu pending=%u waits=%u",
                           c->fd, c->name, c->ctx, last_cmd, last_words,
                           (unsigned long long)last_started_ms,
                           (unsigned long long)last_ended_ms,
                           (unsigned long long)idle_ms,
                           (unsigned long long)commands, pending, waits);
                idle_reported = true;
            }
#endif
            continue;
        }
#if PS5WL_GPUD_SLOW_REQUEST
        if (!slow.active) {
            slow_start(&slow); /* First available header byte, not idle poll. */
            request_cmd = 0;
        }
#endif
        char *dst = header ? (char *)h : (char *)payload;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        start = gpud_profile_now();
#endif
#ifdef PS5WL_PS5
        gpud_worker_phase(c, GPUD_WORKER_RECV, last_cmd);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_RECV);
#endif
#if PS5WL_PF
        if (pf_read_ready && !pf_read_start) {
            pf_read_start = ps5pf_now_ns();
            if (gpud_pf_same_window(pf_read_ready, pf_read_start))
                pf_read_cpu = venus_thread_cpu_ns();
        }
#endif
        ssize_t size = recv(c->fd, dst + got, needed - got, 0);
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        gpud_profile_add(&profile, GPUD_RECV, start, gpud_profile_now());
#endif
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) {
            close_reason = size == 0 ? "peer-recv-eof" : "recv-error";
            close_detail = size < 0 ? errno : 0;
            break;
        }
        recv_bytes += (uint64_t)size;
        got += size;
        if (got < needed) continue;
        if (header) {
            last_cmd = h[1]; last_words = h[0];
#if PS5WL_GPUD_SLOW_REQUEST
            request_cmd = h[1];
#endif
#ifdef PS5WL_GPUD
            if (h[0] > MAX_WORDS &&
                !(h[1] == VCMD_RESOURCE_STAGING_PUSH &&
                  h[0] <= 4u + VIRGL_STAGING_MAX / 4u)) {
                close_reason = "header-word-limit"; close_detail = E2BIG; break;
            }
            if ((h[1] == VCMD_TRANSFER_PUT && h[0] < 11) ||
                (h[1] == VCMD_RESOURCE_STAGING_PUSH && h[0] < 4)) {
                close_reason = "header-short-transfer"; close_detail = EPROTO; break;
            }
            put_header = h[1] == VCMD_TRANSFER_PUT;
            push_header = h[1] == VCMD_RESOURCE_STAGING_PUSH;
#else
            if (h[0] > MAX_WORDS) {
                close_reason = "header-word-limit"; close_detail = E2BIG; break;
            }
#endif
            size_t alloc = h[1] == VCMD_CREATE_RENDERER ? h[0] : (size_t)h[0] * 4;
            needed = alloc;
#ifdef PS5WL_GPUD
            if (put_header) needed = 11u * sizeof(uint32_t);
            if (push_header) needed = 4u * sizeof(uint32_t);
#endif
            payload = payload_get(&payload_pool, alloc);
            if (alloc && !payload) {
                close_reason = "payload-alloc"; close_detail = ENOMEM; break;
            }
            got = 0; header = false;
            if (needed) {
                /* A request's payload normally follows its header in the same write: take what is queued now without another poll. Nothing
                 * queued yet (or an interrupted call) goes back to the poll at the top. Only this request's own bytes are read, never more:
                 * a RESOURCE_IMPORT's descriptor message and the next-request peek rely on the bytes after it staying in the socket. */
#ifdef PS5WL_PS5
                gpud_worker_phase(c, GPUD_WORKER_RECV, last_cmd);
#endif
                const ssize_t more = recv(c->fd, payload, needed, MSG_DONTWAIT);
                if (more < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
                if (more <= 0) {
                    close_reason = more == 0 ? "peer-recv-eof" : "recv-error";
                    close_detail = more < 0 ? errno : 0;
                    break;
                }
                recv_bytes += (uint64_t)more;
                got = (size_t)more;
                if (got < needed) continue;
            }
        }
#ifdef PS5WL_GPUD
        if (put_header) {
            uint32_t bytes = payload[10];
            if (bytes > (size_t)(h[0] - 11) * 4 || h[0] != 11u + ((uint64_t)bytes + 3) / 4) {
                close_reason = "transfer-size"; close_detail = EPROTO; break;
            }
            needed = 11u * sizeof(uint32_t) + bytes;
            put_header = false;
            if (got < needed) continue;
        }
        if (push_header) {
            uint32_t bytes = payload[3];
            if (bytes > VIRGL_STAGING_MAX || (uint64_t)(h[0] - 4) * 4 < bytes ||
                (uint64_t)(h[0] - 4) * 4 >= (uint64_t)bytes + 4) {
                close_reason = "staging-push-size"; close_detail = EPROTO; break;
            }
            needed = 4u * sizeof(uint32_t) + bytes;
            push_header = false;
            if (got < needed) continue;
        }
#endif
#if PS5WL_PF
        const uint64_t pf_request = gpud_pf_pair((uint32_t)c->capture_id, (uint32_t)(commands + 1));
        if (pf_thread) pf_thread->request = pf_request;
        const uint64_t pf_request_start = pf_read_ready;
        if (pf_read_ready) {
            const uint64_t end = ps5pf_now_ns();
            if (pf_read_cpu && gpud_pf_same_window(pf_read_start, end)) {
                const uint64_t cpu_end = venus_thread_cpu_ns();
                if (cpu_end >= pf_read_cpu)
                    ps5pf_rec(GPUD_VTEST_READ_CPU, gpud_pf_current_tid(), pf_read_start, end,
                              pf_request, pf_read_cpu, cpu_end);
            }
            ps5pf_rec(GPUD_VTEST_READ, gpud_pf_current_tid(), pf_read_ready, end,
                      pf_request, pf_read_start, gpud_pf_pair(h[1], sizeof(h) + needed));
        }
        pf_read_ready = pf_read_start = pf_read_cpu = 0;
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        start = gpud_profile_now();
#endif
#if PS5WL_GPUD_VTEST_TRACE
        last_started_ms = now_ms();
        if (c->ctx && commands < 16)
            sync_trace("client-command begin fd=%d name=%s ctx=%u cmd=%u words=%u start_ms=%llu",
                       c->fd, c->name, c->ctx, h[1], h[0],
                       (unsigned long long)last_started_ms);
#endif
#ifdef PS5WL_PS5
        gpud_worker_phase(c, GPUD_WORKER_COMMAND, h[1]);
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        slow_stage_set(SLOW_DISPATCH);
#endif
#if defined(PS5WL_PS5) || (defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING)
        bool measure_command = false;
        uint64_t measure_wall = 0, measure_cpu = 0;
#ifdef PS5WL_PS5
        if (capture) {
            ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_REQUEST,
                                 h[1], PS5WL_GPU_TRACE_TO_GPUD, 0, 0,
                                 h, sizeof(h), payload, needed);
            measure_command = true;
        }
#endif
#if defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING
        if (replay_timing_callback) measure_command = true;
#endif
        if (measure_command) {
            measure_wall = capture_ns(CLOCK_MONOTONIC);
            measure_cpu = capture_ns(CLOCK_THREAD_CPUTIME_ID);
        }
#endif
#ifdef PS5WL_GPUD
        /* The proof request only exchanges a nonce/status with the worker;
         * never wait for native work to complete before returning PENDING. */
        const bool virgl_request = c->virgl_ctx && h[1] != VCMD_RESOURCE_RETIRE && h[1] != VCMD_RETIRE_LIST;
        if (virgl_request) virgl_owner_enter(c);
#endif
        GPUD_PF_START(pf_dispatch_start);
#if PS5WL_PF
        if (pf_dispatch_start) {
            uint32_t resource;
            if (request_resource_id(h[1], payload, h[0], &resource)) {
                uint64_t aux = 0;
                if (h[1] == VCMD_RESOURCE_CREATE_BLOB) aux = u64(payload + 4);
#ifdef PS5WL_GPUD
                if (h[1] == VCMD_RESOURCE_RETIRE) aux = u64(payload + 2);
#endif
                GPUD_PF_MARK(GPUD_VTEST_RESOURCE, pf_dispatch_start, pf_request, resource, aux);
            }
        }
        const uint64_t pf_work_cpu = pf_dispatch_start ? venus_thread_cpu_ns() : 0;
#endif
        bool ok = command(c, h[1], payload, h[0]);
#if PS5WL_PF
        if (pf_dispatch_start || pf_request_start) {
            const uint64_t end = ps5pf_now_ns();
            const uint64_t cpu_end = pf_work_cpu && gpud_pf_same_window(pf_dispatch_start, end) ?
                                    venus_thread_cpu_ns() : 0;
            if (cpu_end && cpu_end >= pf_work_cpu)
                ps5pf_rec(GPUD_VTEST_WORK_CPU, gpud_pf_current_tid(), pf_dispatch_start, end,
                          pf_request, pf_work_cpu, cpu_end);
            const uint32_t size_status = (uint32_t)(sizeof(h) + needed) | ((uint32_t)ok << 31);
            if (pf_dispatch_start)
                ps5pf_rec(GPUD_VTEST_DISPATCH, gpud_pf_current_tid(), pf_dispatch_start, end,
                          pf_request, gpud_pf_vctx(c), gpud_pf_pair(h[1], size_status));
            if (pf_request_start && !gpud_pf_same_window(pf_request_start, pf_dispatch_start))
                ps5pf_rec(GPUD_VTEST_TOTAL, gpud_pf_current_tid(), pf_request_start, end,
                          pf_request, gpud_pf_vctx(c), gpud_pf_pair(h[1], size_status));
        }
#endif
#ifdef PS5WL_GPUD
        if (virgl_request) virgl_owner_leave(c);
#endif
#if defined(PS5WL_PS5) || (defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING)
        if (measure_command) {
            uint64_t wall_end = capture_ns(CLOCK_MONOTONIC);
            uint64_t cpu_end = capture_ns(CLOCK_THREAD_CPUTIME_ID);
            if (!measure_wall || !measure_cpu || wall_end < measure_wall || cpu_end < measure_cpu) {
#ifdef PS5WL_PS5
                ps5wl_gpu_trace_incomplete(capture, "gpu wire capture command clock unavailable");
#endif
            } else {
                const uint64_t wall_ns = wall_end - measure_wall;
                const uint64_t cpu_ns = cpu_end - measure_cpu;
#ifdef PS5WL_PS5
                if (capture) {
                    const uint64_t times[2] = {wall_ns, cpu_ns};
                    ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_TIMING,
                                         h[1], 0, 0, 0, times, sizeof(times), NULL, 0);
                }
#endif
#if defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING
                if (replay_timing_callback)
                    replay_timing_callback(c->capture_id, h[1], wall_ns, cpu_ns,
                                           replay_timing_opaque);
#endif
            }
        }
#endif
#if PS5WL_GPUD_SLOW_REQUEST
        slow_finish(&slow, c, request_cmd, payload, h[0]);
#endif
#if PS5WL_GPUD_VTEST_TRACE
        last_ended_ms = now_ms();
        idle_reported = false;
        if (c->ctx && commands < 16)
            sync_trace("client-command end fd=%d name=%s ctx=%u cmd=%u words=%u end_ms=%llu ok=%u",
                       c->fd, c->name, c->ctx, h[1], h[0],
                       (unsigned long long)last_ended_ms, ok);
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        gpud_profile_add(&profile, GPUD_WORK, start, gpud_profile_now());
#endif
#if PS5WL_PF
        if (pf_thread) pf_thread->request = 0;
#endif
        if (!ok) {
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
            ps5log("gpud vtest handshake/command failed fd=%d name=%s cmd=%u length=%u version=%u ctx=%u virgl=%u why=%s",
                   c->fd, c->name, h[1], h[0], c->version, c->ctx, c->virgl_ctx, c->fail_why ? c->fail_why : "unspecified");
#elif defined(PS5WL_PS5)
            ps5log("gpud vtest handshake/command failed fd=%d name=%s cmd=%u length=%u version=%u ctx=%u why=%s",
                   c->fd, c->name, h[1], h[0], c->version, c->ctx, c->fail_why ? c->fail_why : "unspecified");
#else
            fprintf(stderr, "gpud vtest disconnect: command=%u length=%u\n", h[1], h[0]);
#endif
            close_reason = "command-handler";
            break;
        }
        commands++;
        payload_put(&payload_pool, payload); payload = NULL; header = true; got = 0; needed = sizeof(h);
    }
    GPUD_PF_END(GPUD_VTEST_READ_ABORT, pf_read_ready,
                gpud_pf_pair((uint32_t)c->capture_id, (uint32_t)(commands + 1)),
                recv_bytes - pf_recv_before, (uint32_t)close_detail);
#if PS5WL_GPUD_SLOW_REQUEST
    slow_finish(&slow, c, request_cmd, NULL, 0); /* Incomplete or aborted wire request. */
    slow_current = NULL;
#endif
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#endif
#ifdef PS5WL_PS5
    /* Capset-only probes and short clean closes are routine; abnormal closes
     * and workers with a substantive command history remain observable. */
    bool routine_eof = !strcmp(close_reason, "peer-recv-eof") ||
                       !strcmp(close_reason, "peer-poll-hup");
    bool record_exit = PS5WL_GPUD_VTEST_TRACE || !routine_eof || commands >= 32;
    gpud_worker_phase(c, GPUD_WORKER_TEARDOWN, last_cmd);
#endif
    payload_put(&payload_pool, payload);
    payload_pool_free(&payload_pool);
#ifdef PS5WL_GPUD
    virgl_proof_disown(c);
    size_t backing_live = 0, backing_total = 0;
    /* Exit census reads registry metadata, not EGL state. */
    if (c->virgl_ctx) {
    virgl_registry_lock();
    for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
        if (ref->resource->backing_attached) {
#ifdef PS5WL_PS5
            backing_live += ref->resource->inplace_bytes;
#else
            backing_live += ref->resource->staging.iov_len;
#endif
        }
    backing_total = virgl_backing_bytes;
    virgl_registry_unlock();
    }
#ifdef PS5WL_PS5
    if (backing_live) record_exit = true;
    unsigned pending_count, waiting_count;
    pthread_mutex_lock(&c->mutex);
    pending_count = c->pending_count;
    waiting_count = c->waiting_count;
    pthread_mutex_unlock(&c->mutex);
    if (!record_exit && (pending_count != 0 || waiting_count != 0)) {
        static _Atomic unsigned inflight_closes;
        const unsigned n = atomic_fetch_add(&inflight_closes, 1) + 1;

        /* A connection that ends with work in flight (the guest destroyed its context under a submit, or the core dropped it) is never routine: one line each for the first 32, then one per
         * power of two, so a game quitting is visible and a storm is not a flood. */
        record_exit = n <= 32 || (n & (n - 1)) == 0;
    }
    if (record_exit)
        ps5log("gpud vtest closing fd=%d name=%s ctx=%u virgl=%u capset=%u reason=%s why=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu rammap_refs=%zu rammap_total=%zu guest_ram_limit=%llu resources=%u sync_slots=%u pending=%u waits=%u",
               c->fd, c->name, c->ctx, c->virgl_ctx, c->virgl_capset,
               close_reason, c->fail_why ? c->fail_why : "none", close_detail, last_cmd, last_words,
               (unsigned long long)commands, (unsigned long long)recv_bytes,
               backing_live, backing_total, (unsigned long long)virgl_rammap_guest_bytes,
               c->resources, c->sync_count - 1, pending_count, waiting_count);
#elif defined(PS5WL_PS5)
    if (record_exit)
        ps5log("gpud vtest closing fd=%d name=%s ctx=%u reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu",
               c->fd, c->name, c->ctx, close_reason, close_detail, last_cmd,
               last_words, (unsigned long long)commands, (unsigned long long)recv_bytes);
#endif
#else
    fprintf(stderr, "gpud vtest closing fd=%d reason=%s detail=%d cmd=%u words=%u commands=%llu recv_bytes=%llu\n",
            c->fd, close_reason, close_detail, last_cmd, last_words,
            (unsigned long long)commands, (unsigned long long)recv_bytes);
#endif
#ifdef PS5WL_PS5
    if (capture) {
        if (!header || got)
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture truncated request");
        ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_CLOSE,
                             0, 0, 0, 0, NULL, 0, NULL, 0);
    }
    if (c->ctx) ps5wl_gpu_trace_unbind_venus_context(c->ctx);
#endif
    if (c->ctx) gpud_core_context_destroy(c->ctx);
#ifdef PS5WL_GPUD
    if (c->virgl_ctx) {
        virgl_owner_enter(c);
        (void)virgl_renderer_thread_gl_prepare();     /* off the lock: a host context from the pool for the destroy's rebind; given back below */
        const bool peer_idle = !c->virgl_retire_enabled ||
            (!c->virgl_refs && !c->virgl_shared_refs) || virgl_peer_idle(c);
        virgl_begin();
        if (!peer_idle) {
            for (struct virgl_ref *ref = c->virgl_refs; ref; ref = ref->next)
                ref->resource->retiring = ref->resource->unproved_writer = true;
            for (struct virgl_ref *ref = c->virgl_shared_refs; ref; ref = ref->shared_next)
                if (ref->binding_owner)
                    ref->resource->retiring = ref->resource->unproved_writer = true;
        }
#ifdef PS5WL_GPUD_SCANOUT_REG
        scanout_disown(c);
#endif
        while (c->virgl_refs)
            virgl_drop_ref(c, c->virgl_refs, false, true, c->virgl_retire_enabled && peer_idle);
        virgl_destroy_guest_context(c);
#if !defined(PS5WL_PS5)
        /* The native leak fixture samples actual teardown, not the guest
         * core's unrelated ctx_destroyed counter. Never log on PS5. */
        if (virgl_contexts_destroyed % 100 == 0 &&
            getenv("PS5WL_GPUD_TEST_VIRGL"))
            sync_trace("virgl context census created=%llu destroyed=%llu live=%llu",
                       (unsigned long long)virgl_contexts_created,
                       (unsigned long long)virgl_contexts_destroyed,
                       (unsigned long long)(virgl_contexts_created - virgl_contexts_destroyed));
#endif
#ifdef PS5WL_PS5
        size_t blob_live;
        pthread_mutex_lock(&virgl_blob_lock);
        blob_live = virgl_blob_bytes;
        pthread_mutex_unlock(&virgl_blob_lock);
        if (record_exit)
            ps5log("gpud virgl context destroyed ctx=%u name=%s rammap_guest_bytes=%zu blob_live=%zu",
                   c->virgl_ctx, c->name, virgl_backing_bytes, blob_live);
#endif
        util_hash_table_destroy(c->virgl_owned);
        c->virgl_owned = NULL;
        c->virgl_ctx = 0;
        virgl_end();
        virgl_owner_leave(c);
        virgl_renderer_thread_gl_release();
        pthread_mutex_lock(&virgl_proof_lock);
        virgl_released_watch = true;       /* its storage may be listed (virgl_release_storage) */
        pthread_cond_broadcast(&virgl_proof_cond);
        pthread_mutex_unlock(&virgl_proof_lock);
    }
#ifdef PS5WL_GPUD_SCANOUT_REG
    else {
        scanout_disown(c);   /* a Vulkan program that was on the display: the core does not release its images once this connection closes */
    }
#endif
#endif
    pthread_mutex_lock(&c->mutex);
#ifdef PS5WL_GPUD
    if (c->virgl_capset) atomic_fetch_sub(&virgl_pending_fences, c->pending_count);
#endif
    for (unsigned i = 0; i < OWNED_BUCKETS; i++)
        while (c->owned[i]) {
            struct owned *o = c->owned[i];
            c->owned[i] = o->next;
            owned_unindex(o);
        }
    struct idle_notice idle_notices[MAX_CLIENTS];
    unsigned idle_count = idle_update(c, true, idle_notices);
    while (c->pending) { struct pending *p = c->pending; c->pending = p->next; free(p); }
    pthread_mutex_unlock(&c->mutex);
    idle_notify(idle_notices, idle_count, c, 0);
    while (c->waiting) { struct waiting *w = c->waiting; c->waiting = w->next; close(w->readfd); close(w->writefd); free(w); }
    if (c->never_open) { close(c->never_fds[0]); close(c->never_fds[1]); c->never_open = false; }
#ifdef PS5WL_PS5
    if (record_exit)
        ps5log("gpud vtest worker exit fd=%d ctx=%u cmd=%u phase=%u phase_started_ms=%llu reason=%s detail=%d",
               c->fd, atomic_load(&c->watch->ctx), last_cmd,
               atomic_load(&c->watch->phase),
               (unsigned long long)atomic_load(&c->watch->phase_ms),
               close_reason, close_detail);
#if PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_GPUD)
    atomic_store(&c->watch->thread_set, false);
#endif
    atomic_store(&c->watch->active, false);
    atomic_fetch_add_explicit(&fe_closed, 1, memory_order_relaxed);
#endif
    pthread_mutex_lock(&clients_lock);
    struct client **p = &clients; while (*p != c) p = &(*p)->next;
    *p = c->next; close(c->fd); pthread_cond_broadcast(&clients_cond);
    pthread_mutex_unlock(&clients_lock);
#ifdef PS5WL_GPUD
    if (c->virgl_query_wake[0] >= 0) {
        close(c->virgl_query_wake[0]);
        close(c->virgl_query_wake[1]);
    }
    pthread_mutex_destroy(&c->virgl_owner_lock);
#endif
    gpud_guest_runs_reset(&c->runs_rx);
    gpud_guest_promise(c->ticket_bytes, 0);
    pthread_mutex_destroy(&c->mutex); free(c); return NULL;
}
#ifdef PS5WL_GPUD
/* Retires the OpenGL fences the guest waits for, on its own thread: neither a slow admission nor a failing accept can stop it. */
static void *fence_main(void *unused)
{
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    (void)ps5wl_fp_mode_default();
    (void)unused;
    bool virgl_poll_deferred = false;
    for (;;) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("gpud-fence");
#endif
        struct pollfd fds[] = {
            {listener_wake[0], POLLIN, 0}, {atomic_load(&virgl_poll_fd), POLLIN, 0},
        };
        /* Pipe wake is primary; 20 ms only guards discovery and lost wakes.
         * poll() sleeps even before the first virgl context opens. */
        int ready = poll(fds, sizeof(fds) / sizeof(fds[0]), 20);
        if (ready < 0) continue;
        if (fds[0].revents) break;
#if PS5WL_GPUD_PHASE_HIST
        /* What ended this poll: the vrend sync thread's pipe, the 20 ms
         * fallback with fences pending (a lost/late wake), the fallback idle,
         * or a socket event. */
        if (fds[1].revents & POLLIN) atomic_fetch_add_explicit(&ph_poll_pipe, 1, memory_order_relaxed);
        else if (!ready && atomic_load(&virgl_pending_fences))
            atomic_fetch_add_explicit(&ph_poll_timeout_pending, 1, memory_order_relaxed);
        else if (!ready) atomic_fetch_add_explicit(&ph_poll_timeout_idle, 1, memory_order_relaxed);
        else atomic_fetch_add_explicit(&ph_poll_other, 1, memory_order_relaxed);
#endif
        if (fds[1].fd >= 0 && ((fds[1].revents & POLLIN) ||
            (!ready && (virgl_poll_deferred || atomic_load(&virgl_pending_fences))))) {
#if PS5WL_GPUD_PHASE_HIST
            const uint64_t ph_poll_t0 = ph_now_ns();
#endif
            GPUD_PF_START(at);
#if PS5WL_PF
            const uint64_t cpu_start = at ? venus_thread_cpu_ns() : 0;
#endif
            uint32_t query_wakes[MAX_CLIENTS];
            size_t count;
            virgl_poll_deferred = virgl_renderer_poll_ready_guest_fences(query_wakes, MAX_CLIENTS, &count);
            virgl_wake_queries(query_wakes, count);
            if (virgl_poll_deferred && virgl_enter(true, true)) {
                virgl_poll_deferred = virgl_renderer_poll_context_query_fences(0);
                virgl_end();
            }
            GPUD_PF_END(GPUD_FENCE_WAKE, at, 0, gpud_pf_pair(fds[1].revents, 0), 0);
#if PS5WL_PF
            if (cpu_start) {
                const uint64_t end = ps5pf_now_ns();
                if (gpud_pf_same_window(at, end)) {
                    const uint64_t cpu_end = venus_thread_cpu_ns();
                    if (cpu_end >= cpu_start)
                        ps5pf_rec(GPUD_FENCE_CPU, gpud_pf_current_tid(), at, end, 0, cpu_start, cpu_end);
                }
            }
#endif
#if PS5WL_GPUD_PHASE_HIST
            ph_record(&ph_poll_rt, ph_now_ns() - ph_poll_t0);
#endif
        }
    }
    pthread_mutex_lock(&clients_lock);
    fence_done = true;
    pthread_cond_broadcast(&clients_cond);
    pthread_mutex_unlock(&clients_lock);
    return NULL;
}
#endif
static void *accept_main(void *unused)
{
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    (void)ps5wl_fp_mode_default();
    (void)unused;
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    struct gpud_profile profile;
    gpud_profile_init(&profile, "gpud-vtest-accept");
#endif
    for (;;) {
#if PS5WL_PF
        ps5pf_thread_cpu_tick("gpud-accept");
#endif
        struct pollfd fds[] = {
            {listener, POLLIN, 0}, {listener_wake[0], POLLIN, 0},
        };
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
        struct gpud_profile_stamp start = gpud_profile_now();
        int ready = poll(fds, sizeof(fds) / sizeof(fds[0]), 15000);
        gpud_profile_add(&profile, GPUD_POLL, start, gpud_profile_now());
        gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 0);
#else
        int ready = poll(fds, sizeof(fds) / sizeof(fds[0]), -1);
#endif
        /* A shortage (descriptors, socket or kernel memory) passes: only a lost listener ends the loop, or new contexts would connect and never be answered. */
        if (ready < 0) {
            if (errno != EINTR) (void)usleep(100000);
            continue;
        }
        if (fds[1].revents) break;
        if (!(fds[0].revents & POLLIN)) continue;
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EBADF || errno == EINVAL || errno == ENOTSOCK) break;
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED)
                (void)poll(&fds[1], 1, 100);   /* the connection stays queued; shutdown still wakes this */
            continue;
        }
        {
            static atomic_bool first_accept;
            if (!atomic_exchange(&first_accept, true)) gpud_note("vtest first accept fd=%d", fd);
        }
#if defined(PS5WL_PS5) || PS5WL_PF || (defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING)
        uint64_t accepted_capture_id = 0;
        bool observe_connection = false;
#if PS5WL_PF
        observe_connection = true;
#endif
#ifdef PS5WL_PS5
        if (capture) observe_connection = true;
#endif
#if defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING
        if (replay_timing_callback) observe_connection = true;
#endif
        if (observe_connection) {
            if (next_capture_id == UINT64_MAX) {
#ifdef PS5WL_PS5
                ps5wl_gpu_trace_incomplete(capture, "gpu wire capture connection IDs exhausted");
#endif
            } else {
                accepted_capture_id = ++next_capture_id;
#ifdef PS5WL_PS5
                if (capture) {
                    /* CREATE_RENDERER records the name later; OPEN is the
                     * actual accept boundary, including idle connections. */
                    ps5wl_gpu_trace_emit(capture, accepted_capture_id, PS5WL_GPU_TRACE_OPEN,
                                         0, 0, 0, 0, NULL, 0, NULL, 0);
                }
#endif
            }
        }
#endif
#if defined(PS5WL_PS5) && PS5WL_GPUD_VTEST_TRACE
        ps5log("gpud vtest accepted fd=%d", fd);
#endif
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        int flags = fcntl(fd, F_GETFL);
        if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        pthread_mutex_lock(&clients_lock);
#ifndef PS5WL_PS5
        /* Host-only deterministic contention: a second client sits in
         * admission while the compositor-equivalent idle probe runs. */
        static unsigned host_accept_count;
        const char *hold = getenv("GPUD_HOST_TEST_ACCEPT_LOCK_HOLD_MS");
        if (hold && ++host_accept_count == 2) {
            unsigned long ms = strtoul(hold, NULL, 10);
            const char *mark = getenv("GPUD_HOST_TEST_ACCEPT_LOCK_MARK");
            if (mark) {
                int marker = open(mark, O_WRONLY | O_CREAT | O_EXCL, 0600);
                if (marker >= 0) close(marker);
            }
            if (ms > 0 && ms <= 5000) {
                const struct timespec nap = {ms / 1000, (ms % 1000) * 1000000};
                nanosleep(&nap, NULL);
            }
        }
#endif
        unsigned peers = 0;
        for (struct client *peer = clients; peer; peer = peer->next) peers++;
        if (peers >= MAX_CLIENTS) {
#ifdef PS5WL_PS5
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture accepted client rejected by quota");
#endif
#ifdef PS5WL_PS5
            atomic_fetch_add_explicit(&fe_rejected, 1, memory_order_relaxed);
            ps5log("gpud vtest rejected fd=%d reason=connections peers=%u limit=%u",
                   fd, peers, MAX_CLIENTS);
#endif
            pthread_mutex_unlock(&clients_lock);
            close(fd); continue;
        }
#ifdef PS5WL_PS5
        struct gpud_worker_watch *watch = NULL;
        for (unsigned i = 0; i < MAX_CLIENTS; i++)
            if (!atomic_load(&worker_watch[i].active)) {
                watch = &worker_watch[i];
                break;
            }
        if (!watch) {
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture accepted client rejected by watch slots");
            pthread_mutex_unlock(&clients_lock);
            atomic_fetch_add_explicit(&fe_rejected, 1, memory_order_relaxed);
            ps5log("gpud vtest rejected fd=%d reason=worker-watch-slots", fd);
            close(fd);
            continue;
        }
#endif
        struct client *c = calloc(1, sizeof(*c));
        if (!c) {
#ifdef PS5WL_PS5
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture accepted client allocation failed");
#endif
#ifdef PS5WL_PS5
            atomic_fetch_add_explicit(&fe_rejected, 1, memory_order_relaxed);
            ps5log("gpud vtest rejected fd=%d reason=client-alloc errno=%d",
                   fd, ENOMEM);
#endif
            pthread_mutex_unlock(&clients_lock);
            close(fd); continue;
        }
        c->fd = fd; c->sync_count = 1; pthread_mutex_init(&c->mutex, NULL);
#ifdef PS5WL_GPUD
        pthread_mutex_init(&c->virgl_owner_lock, NULL);
        c->virgl_query_wake[0] = c->virgl_query_wake[1] = -1;
#endif
#if defined(PS5WL_PS5) || PS5WL_PF || (defined(PS5WL_GPUD_REPLAY_TIMING) && PS5WL_GPUD_REPLAY_TIMING)
        c->capture_id = accepted_capture_id;
#endif
#ifdef PS5WL_PS5
        c->watch = watch;
        atomic_store(&watch->fd, fd);
        atomic_store(&watch->ctx, 0);
        atomic_store(&watch->cmd, 0);
        atomic_store(&watch->phase_ms, 0);
        atomic_store(&watch->phase, 0);
        atomic_store(&watch->reported_ms, 0);
        atomic_store(&watch->active, true);
#endif
        c->next = clients; clients = c;
#ifdef PS5WL_PS5
        atomic_fetch_add_explicit(&fe_accepted, 1, memory_order_relaxed);
#endif
        pthread_t thread;
        /* Socket workers may decode large virgl streams and call Gallium. A
         * 2 MiB pooled direct-memory stack, adopted below so it is reused
         * once the worker returns (ps5wl_gpud.h), never cached in flexible. */
        int error = ps5wl_thread_create(&thread, client_main, c);
        if (error) {
#ifdef PS5WL_PS5
            if (capture && c->capture_id) {
                ps5wl_gpu_trace_emit(capture, c->capture_id, PS5WL_GPU_TRACE_CLOSE,
                                     0, 0, 0, 0, NULL, 0, NULL, 0);
                ps5wl_gpu_trace_incomplete(capture, "gpu wire capture client worker admission failed");
            }
            atomic_store(&watch->active, false);
            atomic_fetch_add_explicit(&fe_rejected, 1, memory_order_relaxed);
#endif
#ifdef PS5WL_GPUD
            pthread_mutex_destroy(&c->virgl_owner_lock);
#endif
            clients = c->next; close(fd); pthread_mutex_destroy(&c->mutex); free(c);
        } else ps5wl_thread_adopt(thread);
        pthread_mutex_unlock(&clients_lock);
#ifdef PS5WL_PS5
        if (error)
            ps5log("gpud vtest rejected fd=%d reason=thread-create rc=%d peers=%u stack_bytes=%u",
                   fd, error, peers + 1, 2u * 1024u * 1024u);
        else if (PS5WL_GPUD_VTEST_TRACE)
            ps5log("gpud vtest admitted fd=%d peers=%u limit=%u",
                   fd, peers + 1, MAX_CLIENTS);
#endif
    }
#if defined(PS5WL_PS5) && defined(PS5WL_PROFILE) && PS5WL_PROFILE
    gpud_profile_report(&profile, gpud_profile_clock(CLOCK_MONOTONIC), 1);
#endif
    pthread_mutex_lock(&clients_lock);
    accept_done = true;
    pthread_cond_broadcast(&clients_cond);
    pthread_mutex_unlock(&clients_lock);
    return NULL;
}

/* Returns an event FD only when the backing has a pending producer. Finish
 * subscriptions from the event loop; tick/timeout never polls all clients. */
static int idle_snapshot(dev_t dev, ino_t ino, struct idle_dep *deps)
{
    int n = 0;
    for (struct owned *o = *idle_bucket(dev, ino); o; o = o->indexed_next) {
        struct client *c = o->client;
        if (o->dev != dev || o->ino != ino || !c->idle_oldest) continue;
        if (c->idle_lost) return -EIO;
        if (!deps) { n = 1; continue; }
        int i = 0;
        while (i < n && deps[i].client != c) i++;
        if (i != n) continue;
        deps[n++] = (struct idle_dep){ .client = c, .through = c->idle_newest };
    }
    return n;
}

int ps5wl_gpud_resource_ready_v1(int fd, struct ps5wl_gpud_idle_watch **watch, int *event_fd)
{
    *watch = NULL;
    *event_fd = -1;
    struct stat st;
    if (fstat(fd, &st)) return -EBADF;
    pthread_mutex_lock(&idle_lock);
    int pending = idle_snapshot(st.st_dev, st.st_ino, NULL);
    pthread_mutex_unlock(&idle_lock);
    if (pending <= 0) return pending;
    struct ps5wl_gpud_idle_watch *w = malloc(sizeof(*w));
    if (!w) return -ENOMEM;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { free(w); return -errno; }
    if (fcntl(pair[0], F_SETFL, O_NONBLOCK) ||
        fcntl(pair[0], F_SETFD, FD_CLOEXEC) || fcntl(pair[1], F_SETFD, FD_CLOEXEC)) {
        int error = errno;
        close(pair[0]); close(pair[1]); free(w);
        return -error;
    }
    pthread_mutex_lock(&idle_lock);
    const int slots = idle_snapshot(st.st_dev, st.st_ino, w->deps);
    if (slots <= 0 || idle_watch_count == MAX_CLIENTS) {
        const int rc = slots > 0 ? -ENOSPC : slots;
        pthread_mutex_unlock(&idle_lock);
        close(pair[0]); close(pair[1]); free(w);
        return rc;
    }
    w->slots = w->remaining = (unsigned)slots;
    w->tx = pair[1];
    for (unsigned i = 0; i < w->slots; i++) {
        struct idle_dep *dep = &w->deps[i];
        dep->watch = w;
        dep->link = &dep->client->idle_watches;
        dep->next = *dep->link;
        if (dep->next) dep->next->link = &dep->next;
        *dep->link = dep;
    }
    idle_watch_count++;
    pthread_mutex_unlock(&idle_lock);
    *watch = w;
    *event_fd = pair[0];
    return 1;
}

/* The non-blocking half of ps5wl_gpud_resource_ready_v1 (see ps5wl_gpud.h): the same answer without waiting for idle_lock, a malloc or a socketpair. */
int ps5wl_gpud_resource_ready_try_v1(int fd)
{
    struct stat st;
    if (fstat(fd, &st)) return -EBADF;
    if (pthread_mutex_trylock(&idle_lock)) return -EAGAIN;
    const int pending = idle_snapshot(st.st_dev, st.st_ino, NULL);
    pthread_mutex_unlock(&idle_lock);
    return pending < 0 ? pending : pending > 0 ? 1 : 0;
}

void ps5wl_gpud_resource_ready_cancel_v1(struct ps5wl_gpud_idle_watch *w)
{
    pthread_mutex_lock(&idle_lock);
    int tx = w->tx;
    idle_unlink_all(w);
    idle_watch_count--;
    pthread_mutex_unlock(&idle_lock);
    if (tx >= 0) close(tx);
    free(w);
}
/* S2: see ps5wl_gpud.h.  Snapshot, per connection that holds the object, the last fence submitted so far, then wait until none of those fences is pending.  A connection that
 * goes away meanwhile is idle by definition (its context is destroyed, which drains the device). */
struct idle_mark { uint32_t ctx; uint64_t fence; uint32_t ring; };
/* The compositor calls this on its Wayland thread before presenting a shared
 * buffer. A 200 ms fence deadline must include time waiting for GPUD locks:
 * a client logging or creating a context may otherwise block the heartbeat
 * for >3 s before the original timeout even starts. No optimistic success. */
static int idle_lock_until(pthread_mutex_t *lock, uint64_t deadline)
{
    for (;;) {
        int rc = pthread_mutex_trylock(lock);
        if (!rc) return 0;
        if (rc != EBUSY) return -rc;
        if (now_ms() >= deadline) return -ETIMEDOUT;
        const struct timespec nap = {0, 500000};
        nanosleep(&nap, NULL);
    }
}
static int idle_mark_pending(const struct idle_mark *m, uint64_t deadline, bool *pending)
{
    *pending = false;
    int rc = idle_lock_until(&clients_lock, deadline);
    if (rc) return rc;
    for (struct client *c = clients; c; c = c->next) {
        if (c->ctx != m->ctx) continue;
        rc = idle_lock_until(&c->mutex, deadline);
        if (rc) break;
        for (struct pending *p = c->pending; p; p = p->next)
            if (p->fence <= m->fence) { *pending = true; break; }
        pthread_mutex_unlock(&c->mutex);
        break;
    }
    pthread_mutex_unlock(&clients_lock);
    return rc;
}

static int wait_resource_idle_impl(int fd, unsigned timeout_ms, bool require_owner, bool untimed)
{
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) return -EBADF;
    return wait_resource_idle_key(&st, timeout_ms, require_owner, untimed);
}

static int wait_resource_idle_key(const struct stat *key, unsigned timeout_ms, bool require_owner, bool untimed)
{
    const struct stat st = *key;
    struct idle_mark marks[64];
    unsigned count = 0;
    /* untimed: GPU work must never fail on a made-up deadline; log while waiting. */
    const uint64_t wait_start = now_ms();
    uint64_t next_log = wait_start + 5000;
    uint64_t deadline = untimed ? UINT64_MAX : wait_start + timeout_ms;
    int rc = idle_lock_until(&clients_lock, deadline);
    if (rc) return rc;
    for (struct client *c = clients; c && count < 64; c = c->next) {
        rc = idle_lock_until(&c->mutex, deadline);
        if (rc) {
            pthread_mutex_unlock(&clients_lock);
            return rc;
        }
        bool holds = false;
        for (unsigned i = 0; i < OWNED_BUCKETS && !holds; i++)
            for (struct owned *o = c->owned[i]; o && !holds; o = o->next)
                holds = o->dev == st.st_dev && o->ino == st.st_ino;
        if (holds) marks[count++] = (struct idle_mark){c->ctx, c->fence};
        pthread_mutex_unlock(&c->mutex);
    }
    pthread_mutex_unlock(&clients_lock);
    if (require_owner && !count)
        return -ENOENT;
    for (;;) {
        bool pending = false;
        for (unsigned i = 0; i < count; i++) {
            bool one = false;
            rc = idle_mark_pending(&marks[i], deadline, &one);
            if (rc) return rc;
            if (one) pending = true;
        }
        if (!pending) return 0;
        const uint64_t now = now_ms();
        if (now >= deadline) return -ETIMEDOUT;
        if (untimed && now >= next_log) {
            ps5log("gpud Venus linear alias waiting %u ms", (unsigned)(now - wait_start));
            next_log += 5000;
        }
        const struct timespec nap = {0, 500000};
        nanosleep(&nap, NULL);
    }
}
int ps5wl_gpud_wait_resource_idle(int fd, unsigned timeout_ms)
{
    return wait_resource_idle_impl(fd, timeout_ms, false, false);
}
int gpud_vtest_start(const char *path)
{
#ifdef PS5WL_PS5
    const char *census = getenv("PS5WL_GPUD_CTX_CENSUS");
    virgl_census_enabled = census && strcmp(census, "1") == 0;
    struct rlimit nofile;
    pthread_attr_t attr;
    size_t thread_stack_bytes = 0;
    if (!pthread_attr_init(&attr)) {
        (void)pthread_attr_getstacksize(&attr, &thread_stack_bytes);
        pthread_attr_destroy(&attr);
    }
    if (!getrlimit(RLIMIT_NOFILE, &nofile))
        ps5log("gpud vtest budget max_clients=%u client_bytes=%zu thread_stack_bytes=%zu nofile_soft=%llu nofile_hard=%llu",
               MAX_CLIENTS, sizeof(struct client), thread_stack_bytes,
               (unsigned long long)nofile.rlim_cur, (unsigned long long)nofile.rlim_max);
    else
        ps5log("gpud vtest budget max_clients=%u client_bytes=%zu thread_stack_bytes=%zu nofile_errno=%d",
               MAX_CLIENTS, sizeof(struct client), thread_stack_bytes, errno);
#endif
    if (strlen(path) >= sizeof(socket_path)) return -ENAMETOOLONG;
    strcpy(socket_path, path);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) return -errno;
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    fcntl(listener, F_SETFL, O_NONBLOCK);
    if (gpud_unix_bind(listener, path, SOCK_STREAM) || listen(listener, MAX_CLIENTS)) {
        int error = errno; close(listener); listener = -1; return -error;
    }
    gpud_note("vtest listening path=%s", path);
    if (pipe(listener_wake)) {
        int error = errno; close(listener); listener = -1; unlink(path); return -error;
    }
    fcntl(listener_wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(listener_wake[1], F_SETFD, FD_CLOEXEC);
    int wake_flags = fcntl(listener_wake[1], F_GETFL);
    if (wake_flags >= 0) fcntl(listener_wake[1], F_SETFL, wake_flags | O_NONBLOCK);
#ifdef PS5WL_PS5
    int capture_error = capture_initialize();
    if (capture_error) {
        close(listener_wake[0]); close(listener_wake[1]);
        close(listener); listener = -1; unlink(path);
        ps5log("gpu wire capture refused status=%d", capture_error);
        return capture_error;
    }
#ifdef PS5WL_GPU_TIMELINE
    ps5wl_gpu_timeline_prepare();
#endif
#endif
    pthread_mutex_lock(&clients_lock);
    accept_done = false;
    pthread_mutex_unlock(&clients_lock);
#if defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    {   /* the inputs Mesa's util_cpu_detect uses for nr_cpus: Zink's driver thread / threaded compile are off when it is 1 */
        int hw_ncpu = -1;
        size_t hw_len = sizeof(hw_ncpu);
        int hw_mib[2] = { CTL_HW, HW_NCPU };
        if (sysctl(hw_mib, 2, &hw_ncpu, &hw_len, NULL, 0)) hw_ncpu = -errno;
        ps5log("gpud host cpus: sysconf(NPROCESSORS_ONLN)=%ld sysconf(NPROCESSORS_CONF)=%ld sysctl hw.ncpu=%d", sysconf(_SC_NPROCESSORS_ONLN),
               sysconf(_SC_NPROCESSORS_CONF), hw_ncpu);
    }
#endif
#if PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    if (!gss_install()) {
        ps5log("gpud stall-sample disabled: SIGUSR1 consumer, blocked mask or sigaction failure");
    } else {
        gss_thread_name_fn = stall_thread_name;
        ps5log("gpud stall-sample enabled: SIGUSR1, a worker blocked >=%u ms in one request or a global lock held that long is sampled (rip, frames, stack scan); a Venus ring asleep on one wait object for a second has its owner sampled (stall-wait, stall-owner)",
               GPUD_STALL_SAMPLE_MS);
    }
#endif
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && !PS5WL_GPUD_STALL_SAMPLE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    if (!gpud_submit_pc_install())
        ps5log("gpud submit-pc disabled: SIGUSR1 consumer, blocked mask or sigaction failure");
    else
        ps5log("gpud submit-pc enabled: SIGUSR1, 1Hz worker samples, max=32 per submit");
#endif
    int error = pthread_create(&accept_thread, NULL, accept_main, NULL);
    if (error) {
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
        gpud_submit_pc_uninstall();
#endif
#ifdef PS5WL_PS5
        if (capture) {
            ps5wl_gpu_trace_incomplete(capture, "gpu wire capture accept worker failed");
            ps5wl_gpu_trace_finish(capture);
            capture = NULL;
        }
#endif
        close(listener); listener = -1; close(listener_wake[0]); close(listener_wake[1]); unlink(path);
#ifdef PS5WL_GPU_TIMELINE
        ps5wl_gpu_timeline_shutdown();
#endif
        return -error;
    }
    accepting = true;
#ifdef PS5WL_GPUD
    pthread_mutex_lock(&clients_lock);
    fence_done = false;
    pthread_mutex_unlock(&clients_lock);
    error = pthread_create(&fence_thread, NULL, fence_main, NULL);
    if (error) {
        pthread_mutex_lock(&clients_lock);
        fence_done = true;
        pthread_mutex_unlock(&clients_lock);
        int stopped = gpud_vtest_shutdown(1000);
        return stopped ? stopped : -error;
    }
    fence_started = true;
#endif
#if PS5WL_GPUD_PHASE_HIST && !defined(PS5WL_PS5)
    if (!pthread_create(&ph_host_thread, NULL, ph_host_main, NULL)) atomic_store(&ph_host_started, true);
#endif
#ifdef PS5WL_PS5
    pthread_mutex_lock(&watchdog_lock);
    watchdog_stop = watchdog_done = false;
    pthread_mutex_unlock(&watchdog_lock);
    error = pthread_create(&watchdog_thread, NULL, gpud_watchdog_main, NULL);
    if (error) {
        ps5wl_gpu_trace_incomplete(capture, "gpu wire capture watchdog worker failed");
        int stopped = gpud_vtest_shutdown(1000);
        return stopped ? stopped : -error;
    }
    watchdog_started = true;
#endif
    return 0;
}
int gpud_vtest_shutdown(unsigned timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++; until.tv_nsec -= 1000000000L;
    }
    if (accepting) {
        const char byte = 1;
        ssize_t n;
        do { n = write(listener_wake[1], &byte, 1); } while (n < 0 && errno == EINTR);
        /* EAGAIN means a prior wake byte is already pending. */
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return -errno;
        pthread_mutex_lock(&clients_lock);
        int error = 0;
#ifdef PS5WL_GPUD
        while ((!accept_done || !fence_done) && !error)
            error = pthread_cond_timedwait(&clients_cond, &clients_lock, &until);
        bool done = accept_done && fence_done;
#else
        while (!accept_done && !error)
            error = pthread_cond_timedwait(&clients_cond, &clients_lock, &until);
        bool done = accept_done;
#endif
        pthread_mutex_unlock(&clients_lock);
        if (!done) return -EBUSY; /* keep wake pipe/listener and worker valid */
        pthread_join(accept_thread, NULL); /* worker published completion */
#ifdef PS5WL_GPUD
        if (fence_started) { pthread_join(fence_thread, NULL); fence_started = false; }
#endif
        close(listener_wake[0]); close(listener_wake[1]);
        close(listener); listener = -1; accepting = false; unlink(socket_path);
    }
    pthread_mutex_lock(&clients_lock);
    for (struct client *c = clients; c; c = c->next) shutdown(c->fd, SHUT_RDWR);
    pthread_mutex_unlock(&clients_lock);
    return 0;
}
#ifdef PS5WL_GPUD
static enum pipe_error virgl_cleanup_storage(void *key, void *value, void *data)
{
    (void)key; (void)data;
    struct gpud_virgl_resource *res = value;
    if (res->storage) {
        gpud_guest_map_drop(res->storage);
        res->storage = NULL;
    }
    return PIPE_OK;
}

static void *virgl_cleanup_main(void *unused)
{
#if PS5WL_PF
    gpud_pf_thread_start();
#endif
    (void)unused;
    virgl_registry_lock();
    if (atomic_load(&virgl_init_phase) == VIRGL_AVAILABLE) virgl_renderer_cleanup(&virgl_resources);
    /* The GL renderer and its device are gone: no GPU work can read guest storage any more. */
    if (virgl_resources) util_hash_table_foreach(virgl_resources, virgl_cleanup_storage, NULL);
    pthread_mutex_lock(&virgl_parked_lock);
    struct virgl_parked_storage *parked = virgl_parked;
    virgl_parked = NULL;
    pthread_mutex_unlock(&virgl_parked_lock);
    while (parked) {
        struct virgl_parked_storage *next = parked->next;
        gpud_guest_map_drop(parked->map);
        free(parked);
        parked = next;
    }
    if (virgl_resources) util_hash_table_destroy(virgl_resources);
    for (unsigned i = 0; i < 2; i++) {
        free(virgl_caps[i].reply);
        virgl_caps[i].reply = NULL;
        virgl_caps[i].words = virgl_caps[i].version = 0;
    }
    virgl_resources = NULL;
    atomic_store(&virgl_init_phase, VIRGL_UNINITIALIZED);
    atomic_store(&virgl_poll_fd, -1);
    virgl_next_ctx = 1;
    pthread_mutex_lock(&virgl_cleanup_lock);
    virgl_cleanup_done = true;
    pthread_cond_broadcast(&virgl_cleanup_cond);
    pthread_mutex_unlock(&virgl_cleanup_lock);
    virgl_registry_unlock();
    return NULL;
}
#endif

#ifdef PS5WL_GPUD
/* GUEST_PAGES_RELEASE: with no context left on any connection (the core closed them all for HALT) the GL renderer and its Zink device
 * go, and with them every arena allocation and guest storage they held.  Runs on its own thread; the next capset or context
 * initializes the renderer again.  A scanout the compositor still shows keeps it. */
/* 0 once nothing can still change what gpud maps (no context, no scanout, the renderer torn down); EBUSY while something can. */
static uint32_t virgl_guest_pages_release(void)
{
    bool contexts = false;
    pthread_mutex_lock(&clients_lock);
    for (struct client *it = clients; it; it = it->next)
        contexts |= it->ctx || it->virgl_ctx;
    pthread_mutex_unlock(&clients_lock);
    if (contexts || !gpud_core_idle()) return EBUSY;
#ifdef PS5WL_GPUD_SCANOUT_REG
    pthread_mutex_lock(&scanout_lock);
    const bool pinned = scanout_count || scanout_reaping || scanout_dumb_pending_count;
    pthread_mutex_unlock(&scanout_lock);
    if (pinned) return EBUSY;
#endif
    uint32_t status = 0;
    pthread_mutex_lock(&virgl_cleanup_lock);
    if (!virgl_cleanup_started) {
        if (atomic_load(&virgl_init_phase) == VIRGL_AVAILABLE &&
            !pthread_create(&virgl_cleanup_thread, NULL, virgl_cleanup_main, NULL)) {
            virgl_cleanup_started = true;
            status = EBUSY;
        }
    } else if (virgl_cleanup_done) {
        pthread_join(virgl_cleanup_thread, NULL);
        virgl_cleanup_started = virgl_cleanup_done = false;
    } else {
        status = EBUSY;
    }
    pthread_mutex_unlock(&virgl_cleanup_lock);
    return status;
}
#endif

int gpud_vtest_drain(unsigned ms)
{
    struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000; until.tv_nsec += (ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&clients_lock);
    int error = 0;
    while (clients && !error) error = pthread_cond_timedwait(&clients_cond, &clients_lock, &until);
    bool done = !clients; pthread_mutex_unlock(&clients_lock);
#if PS5WL_GPUD_PHASE_HIST && !defined(PS5WL_PS5)
    if (done && atomic_load(&ph_host_started)) {
        atomic_store(&ph_host_stop, true);
        pthread_join(ph_host_thread, NULL);
        atomic_store(&ph_host_started, false);
        atomic_store(&ph_host_stop, false);
    }
#endif
#ifdef PS5WL_PS5
    if (done && watchdog_started) {
        pthread_mutex_lock(&watchdog_lock);
        watchdog_stop = true;
        pthread_cond_broadcast(&watchdog_cond);
        error = 0;
        while (!watchdog_done && !error)
            error = pthread_cond_timedwait(&watchdog_cond, &watchdog_lock, &until);
        bool stopped = watchdog_done;
        pthread_mutex_unlock(&watchdog_lock);
        if (!stopped) return -EBUSY; /* retain fixed slots if reporting stalls */
        pthread_join(watchdog_thread, NULL);
        watchdog_started = false;
    }
#endif
#if defined(PS5WL_GPUD_SCANOUT_REG) && defined(PS5WL_GPUD)
    if (done) {
        pthread_mutex_lock(&scanout_lock);
        error = 0;
        while ((scanout_count || scanout_reaping || scanout_dumb_pending_count) && !error)
            error = pthread_cond_timedwait(&scanout_cond, &scanout_lock, &until);
        if (scanout_count || scanout_reaping || scanout_dumb_pending_count || scanout_dumb_stuck) {
            pthread_mutex_unlock(&scanout_lock);
            return -EBUSY; /* never destroy Mesa with a mapped compositor alias */
        }
        if (scanout_worker_started) {
            scanout_worker_stop = true;
            pthread_cond_broadcast(&scanout_cond);
            error = 0;
            while (!scanout_worker_done && !error)
                error = pthread_cond_timedwait(&scanout_cond, &scanout_lock, &until);
            if (!scanout_worker_done) {
                pthread_mutex_unlock(&scanout_lock);
                return -EBUSY;
            }
            pthread_mutex_unlock(&scanout_lock);
            pthread_join(scanout_worker, NULL);
            pthread_mutex_lock(&scanout_lock);
            scanout_worker_started = scanout_worker_stop = scanout_worker_done = false;
        }
        pthread_mutex_unlock(&scanout_lock);
    }
#endif
#ifdef PS5WL_GPUD
    if (done && !virgl_proof_shutdown(&until))
        return -EBUSY;
    if (done && (atomic_load(&virgl_init_phase) != VIRGL_UNINITIALIZED || virgl_cleanup_started)) {
        pthread_mutex_lock(&virgl_cleanup_lock);
        if (!virgl_cleanup_started) {
            error = pthread_create(&virgl_cleanup_thread, NULL, virgl_cleanup_main, NULL);
            if (error) {
                pthread_mutex_unlock(&virgl_cleanup_lock);
                return -EBUSY;
            }
            virgl_cleanup_started = true;
        }
        error = 0;
        while (!virgl_cleanup_done && !error)
            error = pthread_cond_timedwait(&virgl_cleanup_cond, &virgl_cleanup_lock, &until);
        bool cleanup_done = virgl_cleanup_done;
        pthread_mutex_unlock(&virgl_cleanup_lock);
        if (!cleanup_done) return -EBUSY; /* no vkr fini; native exit owns the GPU mappings */
        pthread_join(virgl_cleanup_thread, NULL); /* completion already published */
        virgl_cleanup_started = false;
        virgl_cleanup_done = false;
    }
#endif
#ifdef PS5WL_GPU_TIMELINE
    if (done) ps5wl_gpu_timeline_shutdown();
#endif
#if PS5WL_GPUD_SUBMIT_PC_PROFILE && defined(PS5WL_PS5) && defined(PS5WL_GPUD)
    if (done) gpud_submit_pc_uninstall();
#endif
#ifdef PS5WL_PS5
    if (done && !accepting && capture) {
        ps5wl_gpu_trace_finish(capture);
        capture = NULL;
    }
#endif
    return done ? 0 : -EBUSY;
}
#endif /* PS5WL_GPUD_SUBMIT_PC_PROFILE_TEST */
