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
#include "hcpu.h"
#include "pf.h"
#include "gasp.h"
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
#else
/* PF build: the HCPU_* sampler. hcpu.c owns cadence, storage and emission;
 * this file only reads the PS5 kernel's process tables into a set. */
static pid_t found_core;

static void store_thread(struct hcpu_set *set, const struct kinfo_proc *p)
{
    struct hcpu_thread t = {
        .identity = (uintptr_t)p->ki_tdaddr,
        .runtime_us = p->ki_runtime,
        .pid = (uint32_t)p->ki_pid,
        .tid = (uint32_t)p->ki_tid,
        .info = hcpu_pack_info((unsigned char)p->ki_stat <= SLOCK ?
            (unsigned char)p->ki_stat : 0, p->ki_lastcpu, p->ki_oncpu,
            p->ki_pri.pri_level),
    };
    const size_t n = strnlen(p->ki_tdname, sizeof(p->ki_tdname));
    if (n == 0) {
        memcpy(t.name, p->ki_comm, strnlen(p->ki_comm, sizeof(t.name) - 1));
    } else {
        memcpy(t.name, p->ki_tdname, n);
        if (n == sizeof(p->ki_tdname) - 1)
            memcpy(t.name + n, p->ki_moretdname,
                strnlen(p->ki_moretdname, sizeof(t.name) - n - 1));
    }
    if (!t.name[0])
        t.name[0] = '-';
    hcpu_add_thread(set, &t);
}

static void store_process(struct hcpu_set *set, const struct kinfo_proc *p)
{
    struct hcpu_process process = {
        .pid = (uint32_t)p->ki_pid, .ppid = (uint32_t)p->ki_ppid,
        .threads = (uint32_t)p->ki_numthreads, .runtime_us = p->ki_runtime,
    };
    memcpy(process.name, p->ki_comm, sizeof(process.name));
    hcpu_add_process(set, &process);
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

static int collect_snapshot(struct hcpu_set *set, pid_t self, size_t bytes,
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

    found_core = core;
    off = 0;
    while ((p = next_record(bytes, &off)) != NULL)
        if (p->ki_pid == self || p->ki_pid == core ||
                (core && p->ki_ppid == core))
            store_thread(set, p);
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
/* Core task accounting is independent of kern.proc and includes the native
 * endpoint carriers. Only the sampler thread accesses this fixed buffer. */
static union {
    struct lkl_snap_tasks hdr;
    unsigned char bytes[sizeof(struct lkl_snap_tasks) +
        MAX_THREADS * sizeof(struct lkl_snap_task)];
} task_snapshot;

static int sample_endpoint_tasks(struct hcpu_set *set)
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
        hcpu_note_dropped(set, snap->total - snap->count);
    struct kinfo_proc p = {0};
    p.ki_lastcpu = p.ki_oncpu = -1;
    unsigned appended = 0;
    for (unsigned i = 0; i < snap->count; ++i) {
        const struct lkl_snap_task *t = &snap->entries[i];
        if (t->bsd_pid <= 0 || !t->bsd_tid)
            continue;
        /* Prefer native sysctl time for a carrier already observed there. */
        if (hcpu_has_thread(set, (uint32_t)t->bsd_pid, (uint32_t)t->bsd_tid))
            continue;
        p.ki_pid = t->bsd_pid;
        p.ki_tid = t->bsd_tid;
        p.ki_tdaddr = (void *)(uintptr_t)t->vmspace_id;
        p.ki_runtime = (t->utime_ns + t->stime_ns) / 1000;
        memcpy(p.ki_comm, t->comm, sizeof(p.ki_comm));
        memcpy(p.ki_tdname, t->comm, sizeof(p.ki_tdname));
        memcpy(p.ki_moretdname, t->comm + sizeof(p.ki_tdname),
            sizeof(p.ki_moretdname));
        store_thread(set, &p);
        ++appended;
    }
    return appended ? 0 : ENOENT;
}
#endif

static int sample_plain_processes(struct hcpu_set *set, pid_t self,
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
        store_process(set, p);
        ++sampled;
    }
    found_core = core_seen ? *core : 0;
    return sampled ? 0 : own_error;
}

static int snapshot(struct hcpu_set *set)
{
    const pid_t self = getpid();
    /* The plain kern.proc.proc discovery sysctl returned ENOENT on PS5 in
     * pf7. Query the complete thread table before any process enumeration. */
    static const struct { int flavour, uid, source; } global[] = {
        { KERN_PROC_ALL | KERN_PROC_INC_THREAD, 0, 3 },
        { KERN_PROC_PROC | KERN_PROC_INC_THREAD, 0, 2 },
        { KERN_PROC_UID | KERN_PROC_INC_THREAD, 1, 4 },
    };
    size_t bytes;
    int rc = ENOENT;
    found_core = 0;
    for (unsigned i = 0; i < sizeof(global) / sizeof(*global); ++i) {
        rc = fetch_global_threads(global[i].flavour, global[i].uid, &bytes);
        if (!rc)
            rc = collect_snapshot(set, self, bytes, 1, 0);
        if (!rc) {
            unsigned source = (unsigned)global[i].source;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
            /* Enrich native records with endpoint carriers omitted by
             * kern.proc; deduplication prefers native runtime. */
            if (!sample_endpoint_tasks(set))
                source = 6;
#endif
            hcpu_set_source(set, source, (uint32_t)found_core);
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
            rc = collect_snapshot(set, self, bytes, 0, core);
        if (!rc) {
            unsigned source = 1;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
            if (!sample_endpoint_tasks(set))
                source = 6;
#endif
            hcpu_set_source(set, source, (uint32_t)found_core);
            return 0;
        }
    }
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
    int task_rc = sample_endpoint_tasks(set);
    if (!task_rc) {
        /* The core's task snapshot supplies endpoint BSD PIDs even when
         * every global kern.proc enumeration is unavailable on the PS5.
         * Static scratch: the sampler is the only caller. */
        static uint16_t pid_slots[2u * MAX_THREADS];
        memset(pid_slots, 0, sizeof(pid_slots));
        unsigned unique = 0;
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t pid = (uint32_t)pids[i];
            unsigned slot = ((pid ^ (pid >> 11)) * UINT32_C(2654435761)) >> 21;
            while (pid_slots[slot] && pids[pid_slots[slot] - 1] != pids[i])
                slot = (slot + 1) & (2u * MAX_THREADS - 1);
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
                slot = (slot + 1) & (2u * MAX_THREADS - 1);
            if (!pid_slots[slot] && count < MAX_THREADS) {
                pids[count++] = pid;
                pid_slots[slot] = (uint16_t)count;
            }
        }
    }
#endif
    int plain_rc = sample_plain_processes(set, self, pids, &count, &core);
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
    if (!plain_rc || !task_rc) {
        hcpu_set_source(set, !plain_rc ? (!task_rc ? 8 : 7) : 5, (uint32_t)found_core);
        return 0;
    }
    return plain_rc;
#else
    if (!plain_rc)
        hcpu_set_source(set, 7, (uint32_t)found_core);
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

struct hw_sample {
    uint64_t core_mhz[2], gfx_mhz, cpu_temp, soc_temp, thermal_rc;
};

static void hw_sample(struct hw_sample *out)
{
    uint64_t core_mhz[2] = {0, 0}, gfx_mhz = 0;
    uint64_t cpu_temp = UINT64_MAX, soc_temp = UINT64_MAX;
    int cpu_rc = ENOSYS, soc_rc = ENOSYS;
#if defined(PS5WL_PS5)
    int clocks[8] = {0};
    uint32_t soc_mhz[26] = {0};
    int cpu_c = 0, soc_c = 0;
    if (!sceKernelGetCpuCoreClock(clocks)) {
        for (unsigned i = 0; i < sizeof(clocks) / sizeof(*clocks); ++i)
            if (clocks[i] > 0 && clocks[i] <= UINT16_MAX)
                core_mhz[i / 4] |= (uint64_t)clocks[i] << (16 * (i % 4));
    }
    if (!sceKernelGetSocClock(soc_mhz))
        gfx_mhz = soc_mhz[20]; /* GFXCLK domain, not the GPU timestamp frequency */
    cpu_rc = sceKernelGetCpuTemperature(&cpu_c);
    soc_rc = sceKernelGetSocSensorTemperature(0, &soc_c);
    if (!cpu_rc)
        cpu_temp = (uint64_t)(int64_t)cpu_c;
    if (!soc_rc)
        soc_temp = (uint64_t)(int64_t)soc_c;
    /* Do not call sceKernelGetSocPowerConsumption (PS5 KNOWN_FACTS #33). */
#endif
    out->core_mhz[0] = core_mhz[0];
    out->core_mhz[1] = core_mhz[1];
    out->gfx_mhz = gfx_mhz;
    out->cpu_temp = cpu_temp;
    out->soc_temp = soc_temp;
    out->thermal_rc = (uint32_t)cpu_rc | ((uint64_t)(uint32_t)soc_rc << 32);
}

static void hardware(struct hcpu_set *set)
{
    struct hw_sample h;
    hw_sample(&h);
    hcpu_set_hardware(set, h.core_mhz[0], h.core_mhz[1], h.gfx_mhz, h.cpu_temp, h.soc_temp, h.thermal_rc);
}

/* ---- last-gasp sources (common/ps5log/gasp.c): small UDP datagrams the collector keeps even when the TCP stream dies behind a window dump ----
 * `hw`  once a second: core clocks (MHz, four 16-bit lanes per word, as HCPU_CLOCK), GFX clock, CPU and SoC sensor temperatures (-1: unavailable), the two return codes.
 *       A thermal or power trip shows as a ramp (or a clock collapse) in the last datagrams; a healthy console with a flat line rules the family out.
 * `fe`  every 100 ms: the frontend's producers (pf ring heads/tails, RADV AGC/KICK counts, producers inside append, enabled sources), the log relay's lost-line total,
 *       and the gasp channel's own counters (datagrams sent/dropped, peers). */
static void gasp_hw(void *ctx)
{
    struct hw_sample h;

    (void)ctx;
    hw_sample(&h);
    ps5gasp_send("hw", "cpu_c=%lld soc_c=%lld core_mhz=%llx,%llx gfx_mhz=%llu rc=%llx",
                 (long long)(int64_t)h.cpu_temp, (long long)(int64_t)h.soc_temp, (unsigned long long)h.core_mhz[0],
                 (unsigned long long)h.core_mhz[1], (unsigned long long)h.gfx_mhz, (unsigned long long)h.thermal_rc);
}

static void gasp_fe(void *ctx)
{
    struct ps5pf_fe_counters c;
    struct ps5gasp_stats g;

    (void)ctx;
    ps5pf_fe_counters(&c);
    ps5gasp_stats(&g);
    ps5gasp_send("fe", "w=%llu g=%llu/%llu c=%llu/%llu ag=%llu kk=%llu aw=%u src=%x lost=%llu gasp=%llu/%llu/%u tsc=%llu",
                 (unsigned long long)c.windows, (unsigned long long)c.gpud_head, (unsigned long long)c.gpud_tail,
                 (unsigned long long)c.comp_head, (unsigned long long)c.comp_tail, (unsigned long long)c.agc,
                 (unsigned long long)c.kick, c.writers, c.sources_enabled, ps5log_relay_lost_lines(),
                 (unsigned long long)g.sent, (unsigned long long)g.dropped, g.peers, (unsigned long long)ps5pf_tsc());
}

/* The observer lives as long as the frontend, including HALT and dashboard.
 * The `hcpu` pf toggle gates the host CPU sampler and the `gasp` toggle the last-gasp channel. */
void ps5wl_native_cpu_start(void)
{
    static const struct hcpu_source source = { snapshot, hardware };
    if (ps5pf_enabled("gasp")) {
        if (ps5gasp_start(PS5GASP_PORT)) {
            ps5log("pf gasp unavailable udp_port=%u errno=%d", (unsigned)PS5GASP_PORT, errno);
        } else {
            const int hw = ps5gasp_add_source("hw", 1000, gasp_hw, NULL);
            const int fe = ps5gasp_add_source("fe", 100, gasp_fe, NULL);
            ps5log("pf gasp start udp_port=%u hw_rc=%d fe_rc=%d", (unsigned)ps5gasp_port(), hw, fe);
        }
    }
    if (!ps5pf_enabled("hcpu"))
        return;
    int rc = hcpu_start(&source);
    if (rc)
        ps5log("pf hcpu unavailable pthread_errno=%d", rc);
}
#endif
