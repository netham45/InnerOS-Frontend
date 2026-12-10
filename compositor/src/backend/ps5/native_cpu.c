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

#define MAX_BYTES (4u * 1024u * 1024u)
#define MAX_THREADS 1024u

#if !defined(PS5WL_PF) || !PS5WL_PF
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
    if (*off == bytes || *off % _Alignof(struct kinfo_proc) ||
            bytes - *off < sizeof(int))
        return NULL;
    const struct kinfo_proc *p = (const void *)(records + *off);
    if (p->ki_structsize <= 0 || (size_t)p->ki_structsize > bytes - *off ||
            (size_t)p->ki_structsize < needed || (size_t)p->ki_structsize < runtime_end ||
            (size_t)p->ki_structsize < name_end)
        return NULL;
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
#endif
