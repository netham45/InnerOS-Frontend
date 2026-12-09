/* Sample native CPU use independently of the compositor, guest and recorder. */
#include "native_cpu.h"

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#if defined(PS5WL_PS5)
#include <signal.h>
/* Sony's sys/proc.h requires stack_t even when the SDK hides its typedef. */
#if !__XSI_VISIBLE
typedef struct __stack_t stack_t;
#endif
#endif
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#include "ps5log.h"

#if defined(PS5WL_PF) && PS5WL_PF
#include <pthread_np.h>
#include <stdatomic.h>
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
#include "lkl_core_abi.h"
extern int ps5wl_core_ctl(unsigned op, void *args);
#endif
#endif

#define MAX_BYTES (4u * 1024u * 1024u)
#define MAX_THREADS 1024u

#if defined(PS5WL_PF) && PS5WL_PF
static _Alignas(struct kinfo_proc) unsigned char records[MAX_BYTES];
#else
#define SAMPLE_MS 15000u
#define TOP_THREADS 8u

struct native_thread {
    pid_t pid;
    int tid;
    uintptr_t identity;
    uint64_t us;
    unsigned priority;
    char name[sizeof(((struct kinfo_proc *)0)->ki_tdname) + 1];
};

static unsigned char *records;
static size_t capacity;
static struct native_thread samples[2][MAX_THREADS];
static unsigned previous_count, which;
static uint64_t previous_ms;
#endif

/* The PS5 kernel's record can be larger than the SDK's. Only read known
 * prefix fields, and use the kernel's length to step to the next record. */
static const struct kinfo_proc *next_record(size_t bytes, size_t *off)
{
    const size_t needed = offsetof(struct kinfo_proc, ki_numthreads) +
        sizeof(((struct kinfo_proc *)0)->ki_numthreads);
    const size_t runtime_end = offsetof(struct kinfo_proc, ki_runtime) +
        sizeof(((struct kinfo_proc *)0)->ki_runtime);
    const size_t name_end = offsetof(struct kinfo_proc, ki_tdname) +
        sizeof(((struct kinfo_proc *)0)->ki_tdname);
#if defined(PS5WL_PF) && PS5WL_PF
    const size_t identity_end = offsetof(struct kinfo_proc, ki_tdaddr) +
        sizeof(((struct kinfo_proc *)0)->ki_tdaddr);
#endif
    if (*off == bytes || *off % _Alignof(struct kinfo_proc) ||
            bytes - *off < sizeof(int))
        return NULL;
    const struct kinfo_proc *p = (const void *)(records + *off);
    if (p->ki_structsize <= 0 || (size_t)p->ki_structsize > bytes - *off ||
            (size_t)p->ki_structsize < needed || (size_t)p->ki_structsize < runtime_end ||
            (size_t)p->ki_structsize < name_end)
        return NULL;
#if defined(PS5WL_PF) && PS5WL_PF
    if ((size_t)p->ki_structsize < identity_end)
        return NULL;
#endif
    *off += (size_t)p->ki_structsize;
    return p;
}

#if !defined(PS5WL_PF) || !PS5WL_PF
static int fetch_records(int flavour, pid_t pid, size_t *bytes)
{
    int mib[] = { CTL_KERN, KERN_PROC, flavour, pid };
    const unsigned miblen = pid > 0 ? 4 : 3;
    if (capacity) {
        *bytes = capacity;
        if (sysctl(mib, miblen, records, bytes, NULL, 0) == 0)
            return *bytes <= capacity ? 0 : EPROTO;
        if (errno != ENOMEM)
            return errno;
    }
    size_t need = 0;
    if (sysctl(mib, miblen, NULL, &need, NULL, 0))
        return errno;
    if (!need)
        return ENOENT;
    if (need > MAX_BYTES || capacity == MAX_BYTES)
        return E2BIG;
    size_t grown = capacity ? capacity * 2 : 65536;
    if (grown < need + need / 4)
        grown = need + need / 4;
    if (grown > MAX_BYTES)
        grown = MAX_BYTES;
    unsigned char *buf = realloc(records, grown);
    if (!buf)
        return ENOMEM;
    records = buf;
    capacity = grown;
    *bytes = capacity;
    if (sysctl(mib, miblen, records, bytes, NULL, 0))
        return errno;
    return *bytes <= capacity ? 0 : EPROTO;
}

static int thread_order(const void *aa, const void *bb)
{
    const struct native_thread *a = aa, *b = bb;
    if (a->pid != b->pid)
        return a->pid < b->pid ? -1 : 1;
    if (a->tid != b->tid)
        return a->tid < b->tid ? -1 : 1;
    return (a->identity > b->identity) - (a->identity < b->identity);
}

static int collect(size_t bytes, pid_t self, struct native_thread *sample,
        unsigned *nr, unsigned *own, unsigned *core)
{
    size_t off = 0;
    const struct kinfo_proc *p;
    unsigned own_expected = 0;
    *nr = *own = *core = 0;
    while ((p = next_record(bytes, &off)) != NULL) {
        const int is_own = p->ki_pid == self;
        /* gpud lives in the compositor process; the core and all its
         * native CPU carriers live in the kernel process named "lkl". */
        if (!is_own && memcmp(p->ki_comm, "lkl", sizeof("lkl")))
            continue;
        if (p->ki_tid <= 0 || p->ki_numthreads <= 0)
            return EPROTO;
        if (is_own) {
            if ((unsigned)p->ki_numthreads > own_expected)
                own_expected = (unsigned)p->ki_numthreads;
            ++*own;
        } else {
            ++*core;
        }
        if (*nr == MAX_THREADS)
            return EOVERFLOW;
        struct native_thread *t = &sample[(*nr)++];
        t->pid = p->ki_pid;
        t->tid = p->ki_tid;
        t->identity = (uintptr_t)p->ki_tdaddr;
        t->us = p->ki_runtime;
        t->priority = p->ki_pri.pri_level;
        memcpy(t->name, p->ki_tdname, sizeof(p->ki_tdname));
        t->name[sizeof(p->ki_tdname)] = '\0';
        if (!t->name[0])
            t->name[0] = '-', t->name[1] = '\0';
    }
    /* Reject proc-only replies. In particular a process aggregate is not
     * evidence that its first thread used that much CPU time. */
    if (off != bytes || *own == 0 || *own < own_expected)
        return EPROTO;
    qsort(sample, *nr, sizeof(*sample), thread_order);
    return 0;
}

static void sample_cpu(void)
{
    static const struct { int flavour; const char *name; } sources[] = {
        { KERN_PROC_PROC | KERN_PROC_INC_THREAD, "proc_td" },
        { KERN_PROC_ALL, "all" },
        { KERN_PROC_PID | KERN_PROC_INC_THREAD, "pid_td" },
    };
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        return;
    const uint64_t ms = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    const pid_t self = getpid();
    struct native_thread *sample = samples[which], *prev = samples[which ^ 1];
    size_t bytes;
    unsigned nr, own, core, src;
    int errors[3] = {0};
    for (src = 0; src < sizeof(sources) / sizeof(sources[0]); ++src) {
        errors[src] = fetch_records(sources[src].flavour, src == 2 ? self : 0, &bytes);
        if (!errors[src])
            errors[src] = collect(bytes, self, sample, &nr, &own, &core);
        if (!errors[src])
            break;
    }
    if (src == sizeof(sources) / sizeof(sources[0])) {
        ps5log("native-cpu unavailable proc_td_errno=%d all_errno=%d pid_td_errno=%d",
            errors[0], errors[1], errors[2]);
        return;
    }

    struct { uint64_t us; unsigned idx; } top[TOP_THREADS] = {{0}};
    uint64_t own_us = 0, core_us = 0;
    unsigned matched = 0, j = 0;
    for (unsigned i = 0; i < nr; ++i) {
        const struct native_thread *t = &sample[i];
        while (j < previous_count && thread_order(&prev[j], t) < 0)
            ++j;
        if (j == previous_count || thread_order(&prev[j], t) != 0 || prev[j].us > t->us)
            continue;
        ++matched;
        const uint64_t us = t->us - prev[j].us;
        if (t->pid == self)
            own_us += us;
        else
            core_us += us;
        for (unsigned k = 0; k < TOP_THREADS; ++k) {
            if (us <= top[k].us)
                continue;
            for (unsigned m = TOP_THREADS - 1; m > k; --m)
                top[m] = top[m - 1];
            top[k].us = us;
            top[k].idx = i;
            break;
        }
    }
    ps5log("native-cpu source=%s window_ms=%llu compositor_threads=%u core_threads=%u matched=%u compositor_us=%llu core_us=%llu",
        sources[src].name, (unsigned long long)(previous_ms ? ms - previous_ms : 0),
        own, core, matched, (unsigned long long)own_us, (unsigned long long)core_us);
    for (unsigned k = 0; k < TOP_THREADS && top[k].us; ++k) {
        const struct native_thread *t = &sample[top[k].idx];
        ps5log("native-cpu rank=%u group=%s pid=%d tid=%d name=%s priority=%u runtime_us=%llu",
            k + 1, t->pid == self ? "frontend" : "core", (int)t->pid,
            t->tid, t->name, t->priority, (unsigned long long)top[k].us);
    }
    previous_count = nr;
    previous_ms = ms;
    which ^= 1;
}

static void *sample_worker(void *unused)
{
    (void)unused;
    for (;;) {
        sample_cpu();
        struct timespec delay = { SAMPLE_MS / 1000u, 0 };
        while (nanosleep(&delay, &delay) != 0) {
            if (errno != EINTR) {
                ps5log("native-cpu sampler stopped sleep_errno=%d", errno);
                return NULL;
            }
        }
    }
}
#else
enum {
#define PF_KIND(name, value, fields) name = value,
#include "pf_kinds_hcpu.h"
#undef PF_KIND
};

#define TICKS_PER_MS (UINT64_C(1) * (PF_TSC_KHZ))
#define THREAD_SLOTS (2u * MAX_THREADS)
#define NO_CPU 31u
#define UNKNOWN_DELTA 2047u
#define PACK_WORDS 6u

struct observation {
    uint64_t delta_us;
    unsigned tick;
    uint32_t info;
};

struct observed_thread {
    uintptr_t identity;
    uint64_t runtime_us;
    uint32_t pid, tid;
    unsigned count;
    char name[20];
    struct observation samples[PF_WINDOW_MS];
};

struct process_observation {
    uint64_t runtime_us;
    uint32_t tick, threads;
};

struct observed_process {
    uint32_t pid, ppid;
    unsigned count;
    char name[16];
    struct process_observation samples[PF_WINDOW_MS];
};

struct cpu_window {
    uint64_t w;
    uint64_t ticks[PF_WINDOW_MS];
    unsigned count, accepted, threads, processes;
    uint32_t core_pid, error, dropped, source;
    uint64_t hw_t, core_mhz[2], gfx_mhz, cpu_temp, soc_temp, thermal_rc;
    uint16_t slots[THREAD_SLOTS]; /* 1-based indexes, zero means empty */
    uint16_t process_slots[THREAD_SLOTS];
    struct observed_process process[MAX_THREADS];
    struct observed_thread thread[MAX_THREADS];
};

/* Single writer (sampler) and reader (PF drain). A missed drain must not
 * pin the bank forever; the next window can replace an unclaimed READY bank. */
enum { CPU_FREE, CPU_CAPTURING, CPU_READY, CPU_DRAINING };
static atomic_uint cpu_bank_state;
static struct cpu_window cpu_bank;

#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
/* Core task accounting is independent of kern.proc and includes the native
 * endpoint carriers. Only this one sampler accesses this fixed-size buffer. */
static union {
    struct lkl_snap_tasks hdr;
    unsigned char bytes[sizeof(struct lkl_snap_tasks) +
        MAX_THREADS * sizeof(struct lkl_snap_task)];
} task_snapshot;
#endif
static uint64_t words(uint32_t low, uint32_t high)
{
    return low | ((uint64_t)high << 32);
}

static uint32_t cpu_field(int cpu)
{
    return cpu >= 0 && cpu < (int)NO_CPU ? (uint32_t)cpu : NO_CPU;
}

static void store_thread(struct cpu_window *win, const struct kinfo_proc *p)
{
    const uint32_t pid = (uint32_t)p->ki_pid, tid = (uint32_t)p->ki_tid;
    const uintptr_t identity = (uintptr_t)p->ki_tdaddr;
    unsigned slot = ((tid ^ (tid >> 11)) * UINT32_C(2654435761)) >> 21;
    struct observed_thread *t;
    for (; win->slots[slot]; slot = (slot + 1) & (THREAD_SLOTS - 1)) {
        t = &win->thread[win->slots[slot] - 1];
        if (t->tid == tid && t->pid == pid && t->identity == identity)
            goto found;
    }
    if (win->threads == MAX_THREADS) {
        ++win->dropped;
        return;
    }
    t = &win->thread[win->threads++];
    win->slots[slot] = (uint16_t)win->threads;
    t->identity = identity;
    t->pid = pid;
    t->tid = tid;
    t->count = 0;
    memset(t->name, 0, sizeof(t->name));
    const size_t n = strnlen(p->ki_tdname, sizeof(p->ki_tdname));
    if (n == 0) {
        memcpy(t->name, p->ki_comm, strnlen(p->ki_comm, sizeof(t->name) - 1));
    } else {
        memcpy(t->name, p->ki_tdname, n);
        if (n == sizeof(p->ki_tdname) - 1)
            memcpy(t->name + n, p->ki_moretdname,
                strnlen(p->ki_moretdname, sizeof(t->name) - n - 1));
    }
    if (!t->name[0])
        t->name[0] = '-';

found:;
    const unsigned tick = win->count - 1;
    if (t->count && t->samples[t->count - 1].tick == tick) {
        ++win->dropped;
        return;
    }
    uint64_t delta_us = UINT64_MAX;
    if (t->count && t->samples[t->count - 1].tick + 1 == tick &&
            p->ki_runtime >= t->runtime_us)
        delta_us = p->ki_runtime - t->runtime_us;
    t->runtime_us = p->ki_runtime;
    const unsigned state = (unsigned char)p->ki_stat;
    const uint32_t info = (state <= SLOCK ? state : 0) |
        (cpu_field(p->ki_lastcpu) << 3) | (cpu_field(p->ki_oncpu) << 8) |
        ((uint32_t)p->ki_pri.pri_level << 13);
    t->samples[t->count++] = (struct observation){delta_us, tick, info};
}

static void store_process(struct cpu_window *win, const struct kinfo_proc *p)
{
    const uint32_t pid = (uint32_t)p->ki_pid;
    unsigned slot = ((pid ^ (pid >> 11)) * UINT32_C(2654435761)) >> 21;
    struct observed_process *process;
    for (; win->process_slots[slot]; slot = (slot + 1) & (THREAD_SLOTS - 1)) {
        process = &win->process[win->process_slots[slot] - 1];
        if (process->pid == pid)
            goto found;
    }
    if (win->processes == MAX_THREADS) {
        ++win->dropped;
        return;
    }
    process = &win->process[win->processes++];
    win->process_slots[slot] = (uint16_t)win->processes;
    process->pid = pid;
    process->ppid = (uint32_t)p->ki_ppid;
    process->count = 0;
    memcpy(process->name, p->ki_comm, sizeof(process->name));
found:
    if (process->count && process->samples[process->count - 1].tick == win->count - 1) {
        ++win->dropped;
        return;
    }
    if (process->count == PF_WINDOW_MS) {
        ++win->dropped;
        return;
    }
    process->samples[process->count++] = (struct process_observation){
        .runtime_us = p->ki_runtime, .tick = win->count - 1,
        .threads = (uint32_t)p->ki_numthreads,
    };
}

/* The console rejects kern.proc.proc (ENOENT); process discovery must not
 * gate the working per-thread sysctls. Discover the core in the thread reply
 * itself, and use a process-only table solely for the per-PID fallback. */
static int discover_processes(pid_t self, pid_t *pids, unsigned *count, pid_t *core)
{
    static const int flavours[] = { KERN_PROC_ALL, KERN_PROC_PROC, KERN_PROC_UID };
    size_t bytes = 0;
    int rc = ENOENT;
    for (unsigned i = 0; i < sizeof(flavours) / sizeof(*flavours); ++i) {
        int mib[] = { CTL_KERN, KERN_PROC, flavours[i], (int)geteuid() };
        bytes = sizeof(records);
        if (!sysctl(mib, i == 2 ? 4 : 3, records, &bytes, NULL, 0)) {
            rc = bytes <= sizeof(records) ? 0 : EPROTO;
            if (!rc)
                break;
        } else {
            rc = errno;
        }
    }
    if (rc)
        return rc;
    size_t off = 0;
    const struct kinfo_proc *p;
    *core = 0;
    while ((p = next_record(bytes, &off)) != NULL)
        if (!memcmp(p->ki_comm, "lkl", sizeof("lkl"))) {
            *core = p->ki_pid;
            break;
        }
    off = 0;
    *count = 1;
    pids[0] = self;
    while ((p = next_record(bytes, &off)) != NULL) {
        if (!*core || (p->ki_pid != *core && p->ki_ppid != *core) ||
                p->ki_pid == self)
            continue;
        if (*count == MAX_THREADS)
            return EOVERFLOW;
        pids[(*count)++] = p->ki_pid;
    }
    return off == bytes ? 0 : EPROTO;
}

static int fetch_pid_threads(pid_t pid, size_t *total)
{
    /* kern.proc.pid_td has a fourth MIB component: the requested PID.
     * INC_THREAD gives a separate record for each of its native threads. */
    int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID | KERN_PROC_INC_THREAD, pid };
    size_t size = 65536u;
    for (;;) {
        if (size > sizeof(records) - *total)
            size = sizeof(records) - *total;
        if (!size)
            return EOVERFLOW;
        size_t bytes = size;
        if (!sysctl(mib, 4, records + *total, &bytes, NULL, 0)) {
            if (!bytes || bytes > size)
                return EPROTO;
            *total += bytes;
            return 0;
        }
        if (errno != ENOMEM)
            return errno;
        if (size == sizeof(records) - *total)
            return EOVERFLOW;
        size = size <= (sizeof(records) - *total) / 2 ? size * 2 :
            sizeof(records) - *total;
    }
}

static int collect_snapshot(struct cpu_window *win, pid_t self, size_t bytes,
        int global, pid_t core_hint)
{
    /* Two passes: do not add observations until the complete per-thread
     * reply has been validated, including the own-process thread count. */
    size_t off = 0;
    pid_t core = core_hint, pid = 0;
    const struct kinfo_proc *p;
    if (!core && global)
        while ((p = next_record(bytes, &off)) != NULL)
            if (!memcmp(p->ki_comm, "lkl", sizeof("lkl"))) {
                core = p->ki_pid;
                break;
            }
    off = 0;
    int expected = 0, actual = 0, own_seen = 0;
    while ((p = next_record(bytes, &off)) != NULL) {
        if (p->ki_pid != self && p->ki_pid != core &&
                (!core || p->ki_ppid != core)) {
            if (global)
                continue;
            return EPROTO;
        }
        if (p->ki_tid <= 0 || p->ki_numthreads <= 0)
            return EPROTO;
        if (p->ki_pid != pid) {
            if (actual != expected)
                return EPROTO;
            pid = p->ki_pid;
            expected = p->ki_numthreads;
            actual = 0;
        }
        own_seen |= p->ki_pid == self;
        if (p->ki_numthreads != expected || ++actual > expected)
            return EPROTO;
    }
    if (off != bytes || !own_seen || actual != expected)
        return EPROTO;

    win->core_pid = (uint32_t)core;
    off = 0;
    while ((p = next_record(bytes, &off)) != NULL)
        if (p->ki_pid == self || p->ki_pid == core ||
                (core && p->ki_ppid == core))
            store_thread(win, p);
    return 0;
}

static int fetch_global_threads(int flavour, int uid, size_t *bytes)
{
    int mib[] = { CTL_KERN, KERN_PROC, flavour, (int)geteuid() };
    static size_t length = 1024u * 1024u;
    for (;;) {
        *bytes = length;
        if (!sysctl(mib, uid ? 4 : 3, records, bytes, NULL, 0))
            return *bytes <= length ? 0 : EPROTO;
        if (errno != ENOMEM)
            return errno;
        if (length == sizeof(records))
            return EOVERFLOW;
        length *= 2;
    }
}

#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
static int sample_endpoint_tasks(struct cpu_window *win)
{
    struct lkl_ctl_snapshot_args args = {
        .size = sizeof(args), .kind = LKL_SNAP_TASKS,
        .buf = &task_snapshot, .buf_len = sizeof(task_snapshot),
    };
    int rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &args);
    if (rc)
        return -rc;
    const struct lkl_snap_tasks *snap = &task_snapshot.hdr;
    if (args.out_len < sizeof(*snap) || args.out_len > sizeof(task_snapshot) ||
            snap->version != 2 || snap->entry_size != sizeof(struct lkl_snap_task) ||
            snap->count > MAX_THREADS || snap->count > snap->total ||
            args.out_len < sizeof(*snap) + snap->count * sizeof(struct lkl_snap_task))
        return EPROTO;
    if (snap->total > snap->count)
        win->dropped += snap->total - snap->count;
    struct kinfo_proc p = {0};
    p.ki_lastcpu = p.ki_oncpu = -1;
    unsigned appended = 0;
    for (unsigned i = 0; i < snap->count; ++i) {
        const struct lkl_snap_task *t = &snap->entries[i];
        if (t->bsd_pid <= 0 || !t->bsd_tid)
            continue;
        /* Prefer native sysctl time for a carrier already observed there. */
        unsigned slot = ((t->bsd_tid ^ (t->bsd_tid >> 11)) *
            UINT32_C(2654435761)) >> 21;
        int present = 0;
        for (; win->slots[slot]; slot = (slot + 1) & (THREAD_SLOTS - 1)) {
            const struct observed_thread *found = &win->thread[win->slots[slot] - 1];
            if (found->pid == (uint32_t)t->bsd_pid && found->tid == t->bsd_tid) {
                present = 1;
                break;
            }
        }
        if (present)
            continue;
        p.ki_pid = t->bsd_pid;
        p.ki_tid = t->bsd_tid;
        p.ki_tdaddr = (void *)(uintptr_t)t->vmspace_id;
        p.ki_runtime = (t->utime_ns + t->stime_ns) / 1000;
        memcpy(p.ki_comm, t->comm, sizeof(p.ki_comm));
        memcpy(p.ki_tdname, t->comm, sizeof(p.ki_tdname));
        memcpy(p.ki_moretdname, t->comm + sizeof(p.ki_tdname),
            sizeof(p.ki_moretdname));
        store_thread(win, &p);
        ++appended;
    }
    return appended ? 0 : ENOENT;
}
#endif
static int sample_plain_processes(struct cpu_window *win, pid_t self,
        pid_t *pids, unsigned *count, pid_t *core)
{
    int own_error = ENOENT;
    int core_seen = 0;
    unsigned sampled = 0;
    for (unsigned i = 0; i < *count; ++i) {
        int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pids[i] };
        size_t bytes = sizeof(records);
        if (sysctl(mib, 4, records, &bytes, NULL, 0)) {
            if (pids[i] == self)
                own_error = errno;
            continue; /* An endpoint may have exited since enumeration. */
        }
        size_t off = 0;
        const struct kinfo_proc *p = next_record(bytes, &off);
        if (!p || off != bytes || p->ki_pid != pids[i] || p->ki_numthreads <= 0) {
            if (pids[i] == self)
                own_error = EPROTO;
            continue;
        }
        if (pids[i] == *core) {
            if (memcmp(p->ki_comm, "lkl", sizeof("lkl")))
                continue;
            core_seen = 1;
        }
        if (!*core && pids[i] != self && p->ki_ppid > 1 &&
                p->ki_ppid != self && *count < MAX_THREADS) {
            /* Endpoint native processes are children of the lkl process.
             * Once an endpoint answers, query its parent by the same
             * working plain-PID interface even if kern.proc.all failed. */
            *core = p->ki_ppid;
            pids[(*count)++] = *core;
        }
        store_process(win, p);
        ++sampled;
    }
    if (core_seen)
        win->core_pid = (uint32_t)*core;
    return sampled ? 0 : own_error;
}

static int sample_snapshot(struct cpu_window *win, pid_t self)
{
    /* The plain kern.proc.proc discovery sysctl returned ENOENT on PS5 in
     * pf7. Query the complete thread table before any process enumeration. */
    static const struct { int flavour, uid, source; } global[] = {
        { KERN_PROC_ALL | KERN_PROC_INC_THREAD, 0, 3 },
        { KERN_PROC_PROC | KERN_PROC_INC_THREAD, 0, 2 },
        { KERN_PROC_UID | KERN_PROC_INC_THREAD, 1, 4 },
    };
    size_t bytes;
    int rc = ENOENT;
    for (unsigned i = 0; i < sizeof(global) / sizeof(*global); ++i) {
        rc = fetch_global_threads(global[i].flavour, global[i].uid, &bytes);
        if (!rc)
            rc = collect_snapshot(win, self, bytes, 1, 0);
        if (!rc) {
            win->source = global[i].source;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
            /* Enrich native records with endpoint carriers omitted by
             * kern.proc; deduplication prefers native runtime. */
            if (!sample_endpoint_tasks(win))
                win->source = 6;
#endif
            return 0;
        }
    }

    pid_t pids[MAX_THREADS] = {self}, core = 0;
    unsigned count = 1;
    rc = discover_processes(self, pids, &count, &core);
    if (!rc) {
        bytes = 0;
        for (unsigned i = 0; i < count; ++i) {
            rc = fetch_pid_threads(pids[i], &bytes);
            if (rc == ENOENT && pids[i] != self && pids[i] != core) {
                rc = 0; /* endpoint exited between process and thread queries */
                continue;
            }
            if (rc)
                break;
        }
        if (!rc)
            rc = collect_snapshot(win, self, bytes, 0, core);
        if (!rc) {
            win->source = 1;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
            if (!sample_endpoint_tasks(win))
                win->source = 6;
#endif
            return 0;
        }
    }
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
    int task_rc = sample_endpoint_tasks(win);
    if (!task_rc) {
        /* The core's task snapshot supplies endpoint BSD PIDs even when
         * every global kern.proc enumeration is unavailable on the PS5. */
        uint16_t pid_slots[THREAD_SLOTS] = {0};
        unsigned unique = 0;
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t pid = (uint32_t)pids[i];
            unsigned slot = ((pid ^ (pid >> 11)) * UINT32_C(2654435761)) >> 21;
            while (pid_slots[slot] && pids[pid_slots[slot] - 1] != pids[i])
                slot = (slot + 1) & (THREAD_SLOTS - 1);
            if (!pid_slots[slot]) {
                pids[unique++] = pids[i];
                pid_slots[slot] = (uint16_t)unique;
            }
        }
        count = unique;
        const struct lkl_snap_tasks *snap = &task_snapshot.hdr;
        for (unsigned i = 0; i < snap->count; ++i) {
            const pid_t pid = snap->entries[i].bsd_pid;
            if (pid <= 0 || pid == self)
                continue;
            unsigned slot = (((uint32_t)pid ^ ((uint32_t)pid >> 11)) *
                UINT32_C(2654435761)) >> 21;
            while (pid_slots[slot] && pids[pid_slots[slot] - 1] != pid)
                slot = (slot + 1) & (THREAD_SLOTS - 1);
            if (!pid_slots[slot] && count < MAX_THREADS) {
                pids[count++] = pid;
                pid_slots[slot] = (uint16_t)count;
            }
        }
    }
#endif
    int plain_rc = sample_plain_processes(win, self, pids, &count, &core);
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
    if (!plain_rc || !task_rc) {
        win->source = !plain_rc ? (!task_rc ? 8 : 7) : 5;
        return 0;
    }
    return plain_rc;
#else
    if (!plain_rc)
        win->source = 7;
    return plain_rc;
#endif
}

#if defined(PS5WL_PS5)
/* v0.44 libkernel stubs; these calls don't modify clock/power policy.
 * KERNEL ps5/live/evidence/m85-cpu-probe.txt records their clock ABI. */
extern int sceKernelGetCpuCoreClock(int *out_mhz);
extern int sceKernelGetSocClock(uint32_t *out_mhz);
extern int sceKernelGetCpuTemperature(int *out_celsius);
extern int sceKernelGetSocSensorTemperature(int sensor, int *out_celsius);
#endif

static void sample_hardware(struct cpu_window *win, uint64_t now)
{
    win->hw_t = now;
    win->core_mhz[0] = win->core_mhz[1] = win->gfx_mhz = 0;
    win->cpu_temp = win->soc_temp = UINT64_MAX;
    int cpu_rc = ENOSYS, soc_rc = ENOSYS;
#if defined(PS5WL_PS5)
    int core_mhz[8] = {0};
    uint32_t soc_mhz[26] = {0};
    int cpu_temp = 0, soc_temp = 0;
    if (!sceKernelGetCpuCoreClock(core_mhz)) {
        for (unsigned i = 0; i < sizeof(core_mhz) / sizeof(*core_mhz); ++i)
            if (core_mhz[i] > 0 && core_mhz[i] <= UINT16_MAX)
                win->core_mhz[i / 4] |= (uint64_t)core_mhz[i] << (16 * (i % 4));
    }
    if (!sceKernelGetSocClock(soc_mhz))
        win->gfx_mhz = soc_mhz[20]; /* GFXCLK domain, not the GPU timestamp frequency */
    cpu_rc = sceKernelGetCpuTemperature(&cpu_temp);
    soc_rc = sceKernelGetSocSensorTemperature(0, &soc_temp);
    if (!cpu_rc)
        win->cpu_temp = (uint64_t)(int64_t)cpu_temp;
    if (!soc_rc)
        win->soc_temp = (uint64_t)(int64_t)soc_temp;
    /* Do not call sceKernelGetSocPowerConsumption (PS5 KNOWN_FACTS #33). */
#endif
    win->thermal_rc = words((uint32_t)cpu_rc, (uint32_t)soc_rc);
}

static int is_wide(const struct observation *s)
{
    return s->delta_us >= UNKNOWN_DELTA && s->delta_us != UINT64_MAX;
}

static uint32_t packed(const struct observation *s)
{
    uint32_t runtime = s->delta_us == UINT64_MAX ? UNKNOWN_DELTA : (uint32_t)s->delta_us;
    return s->info | (runtime << 21);
}

static unsigned same_run(const struct observed_thread *t, unsigned i, unsigned max)
{
    const struct observation *s = &t->samples[i];
    unsigned n = 1;
    for (; n < max && i + n < t->count; ++n) {
        const struct observation *q = s + n;
        if (q->tick != s->tick + n || q->info != s->info || q->delta_us != s->delta_us)
            break;
    }
    return n;
}

static void drain_thread(const struct cpu_window *win, const struct observed_thread *t,
        ps5pf_rec_fn sink)
{
    for (unsigned i = 0; i < t->count;) {
        const struct observation *s = &t->samples[i];
        const uint64_t ts = win->ticks[s->tick];
        if (is_wide(s)) {
            sink(HCPU_WIDE, t->tid, ts, ts, s->info, s->delta_us, 0);
            ++i;
            continue;
        }
        unsigned n = same_run(t, i, t->count - i);
        const struct observation *repeat = s;
        /* An otherwise identical idle run needn't spend another packet
         * conveying the unknown delta of its first observed sample. */
        if (n == 1 && s->delta_us == UINT64_MAX && i + 1 < t->count &&
                s[1].tick == s->tick + 1 && s[1].info == s->info && s[1].delta_us == 0) {
            repeat = s + 1;
            n = 1 + same_run(t, i + 1, t->count - i - 1);
        }
        if (n >= 4) {
            sink(HCPU_RUN, t->tid, ts, win->ticks[s->tick + n - 1], packed(repeat),
                repeat != s, 0);
            i += n;
            continue;
        }
        uint32_t v[PACK_WORDS] = {packed(s)};
        for (n = 1; n < PACK_WORDS && i + n < t->count; ++n) {
            const struct observation *q = s + n;
            if (q->tick != s->tick + n || is_wide(q) || same_run(t, i + n, 4) == 4)
                break;
            v[n] = packed(q);
        }
        sink(HCPU_PACK, t->tid, ts, win->ticks[s->tick + n - 1],
            words(v[0], v[1]), words(v[2], v[3]), words(v[4], v[5]));
        i += n;
    }
}

void ps5wl_native_cpu_pf_drain(uint64_t w, ps5pf_rec_fn sink)
{
    unsigned state = CPU_READY;
    if (!atomic_compare_exchange_strong_explicit(&cpu_bank_state, &state, CPU_DRAINING,
            memory_order_acquire, memory_order_relaxed))
        return;
    const struct cpu_window *win = &cpu_bank;
    if (win->w != w) {
        atomic_store_explicit(&cpu_bank_state, win->w < w ? CPU_FREE : CPU_READY,
            memory_order_release);
        return;
    }

    const uint64_t first = win->ticks[0];
    sink(HCPU_STATUS, (int)win->source, first, first, win->count,
        words(win->accepted, win->core_pid), words(win->error, win->dropped));
    if (win->hw_t) {
        sink(HCPU_CLOCK, 0, win->hw_t, win->hw_t, win->core_mhz[0], win->core_mhz[1],
            win->gfx_mhz);
        sink(HCPU_THERM, 0, win->hw_t, win->hw_t, win->cpu_temp, win->soc_temp,
            win->thermal_rc);
    }
    for (unsigned i = 0; i < win->count;) {
        const uint64_t t = win->ticks[i];
        uint32_t v[PACK_WORDS] = {0};
        unsigned n = 1;
        for (; n <= PACK_WORDS && i + n < win->count; ++n) {
            const uint64_t delay = win->ticks[i + n] - t;
            if (delay > UINT32_MAX)
                break;
            v[n - 1] = (uint32_t)delay;
        }
        sink(HCPU_TICKS, 0, t, win->ticks[i + n - 1], words(v[0], v[1]),
            words(v[2], v[3]), words(v[4], v[5]));
        i += n;
    }
    /* Emit the whole dictionary ahead of samples so later arrivals are
     * still named if the common writer hits its window cap. */
    for (unsigned i = 0; i < win->processes; ++i) {
        const struct observed_process *p = &win->process[i];
        uint64_t name0, name1;
        memcpy(&name0, p->name, sizeof(name0));
        memcpy(&name1, p->name + 8, sizeof(name1));
        const uint64_t first = win->ticks[p->samples[0].tick];
        sink(HCPU_PROCESS_NAME, p->pid, first, first, name0, name1, 0);
    }
    for (unsigned i = 0; i < win->threads; ++i) {
        const struct observed_thread *t = &win->thread[i];
        uint64_t name0, name1;
        uint32_t tail;
        memcpy(&name0, t->name, sizeof(name0));
        memcpy(&name1, t->name + 8, sizeof(name1));
        memcpy(&tail, t->name + 16, sizeof(tail));
        const uint64_t ts = win->ticks[t->samples[0].tick];
        sink(HCPU_NAME, t->tid, ts, ts, t->pid, name0, name1);
        if (tail)
            sink(HCPU_NAME_TAIL, t->tid, ts, ts, t->pid, tail, 0);
    }
    for (unsigned i = 0; i < win->processes; ++i) {
        const struct observed_process *p = &win->process[i];
        for (unsigned j = 0; j < p->count; ++j) {
            const struct process_observation *s = &p->samples[j];
            const uint64_t ts = win->ticks[s->tick];
            sink(HCPU_PROCESS, p->pid, ts, ts, s->runtime_us,
                s->threads, p->ppid);
        }
    }
    for (unsigned i = 0; i < win->threads; ++i)
        drain_thread(win, &win->thread[i], sink);
    atomic_store_explicit(&cpu_bank_state, CPU_FREE, memory_order_release);
}

static void wait_until(uint64_t now, uint64_t deadline)
{
    if (now >= deadline)
        return;
    const uint64_t now_ns = ps5pf_ns_from_tsc(now);
    const uint64_t deadline_ns = ps5pf_ns_from_tsc(deadline);
    const uint64_t ns = now_ns && deadline_ns > now_ns ? deadline_ns - now_ns :
        (deadline - now) * UINT64_C(1000000) / TICKS_PER_MS;
    const uint64_t delay_ns = ns < 1000000 ? 1000000 : ns;
    struct timespec delay = { (time_t)(delay_ns / 1000000000), (long)(delay_ns % 1000000000) };
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
        ;
}


static void *sample_worker(void *unused)
{
    (void)unused;
    pthread_set_name_np(pthread_self(), "pf-hcpu");
    struct sched_param requested = { .sched_priority = 760 }, actual;
    int policy;
    int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &requested);
    if (!rc)
        rc = pthread_getschedparam(pthread_self(), &policy, &actual);
    if (rc || policy != SCHED_RR || actual.sched_priority != 760) {
        ps5log("pf sampler disabled reason=priority");
        return NULL;
    }
    const pid_t self = getpid();
    struct cpu_window *win = &cpu_bank;
    int capturing = 0;
    for (;;) {
        ps5pf_thread_cpu_tick("comp-sampler");
        const uint64_t now = ps5pf_tsc();
        const uint64_t w = now / PS5PF_PERIOD_TSC;
        const uint64_t end = (w + 1) * PS5PF_PERIOD_TSC;
        const int on = ps5pf_on_tsc(now);
        if (capturing && (!on || w != win->w)) {
            atomic_store_explicit(&cpu_bank_state, CPU_READY, memory_order_release);
            capturing = 0;
        }
        if (!on) {
            wait_until(now, end);
            continue;
        }
        const uint64_t now_ns = ps5pf_ns_from_tsc(now);
        if (!now_ns) {
            wait_until(now, now + TICKS_PER_MS);
            continue;
        }
        if (!capturing) {
            unsigned state = atomic_load_explicit(&cpu_bank_state, memory_order_relaxed);
            if ((state != CPU_FREE && state != CPU_READY) ||
                    !atomic_compare_exchange_strong_explicit(&cpu_bank_state,
                        &state, CPU_CAPTURING, memory_order_acquire, memory_order_relaxed)) {
                wait_until(now, end);
                continue;
            }
            win->w = w;
            win->threads = win->processes = win->count = win->accepted = 0;
            win->core_pid = win->error = win->dropped = win->source = 0;
            win->hw_t = 0;
            memset(win->slots, 0, sizeof(win->slots));
            memset(win->process_slots, 0, sizeof(win->process_slots));
            capturing = 1;
        }
        if (win->count == PF_WINDOW_MS) {
            wait_until(now, w * PS5PF_PERIOD_TSC + PS5PF_WINDOW_TSC);
            continue;
        }
        win->ticks[win->count++] = now_ns;
        const int rc = sample_snapshot(win, self);
        if (rc)
            win->error = (uint32_t)rc;
        else
            ++win->accepted;
        uint64_t after = ps5pf_tsc();
        if (!win->hw_t && ps5pf_on_tsc(after) && after / PS5PF_PERIOD_TSC == w) {
            sample_hardware(win, ps5pf_ns_from_tsc(after));
            after = ps5pf_tsc();
        }
        /* A slow snapshot must never turn a missed absolute tick into an
         * immediate retry at the observer's native priority. */
        const uint64_t next_tick = now - now % TICKS_PER_MS + TICKS_PER_MS;
        wait_until(after, after >= next_tick ? after + TICKS_PER_MS : next_tick);
    }
}
#endif

/* The observer lives as long as the frontend, including HALT and dashboard. */
void ps5wl_native_cpu_start(void)
{
    pthread_t thread;
    int rc = pthread_create(&thread, NULL, sample_worker, NULL);
    if (rc)
        ps5log("native-cpu sampler unavailable pthread_errno=%d", rc);
    else
        pthread_detach(thread);
}
