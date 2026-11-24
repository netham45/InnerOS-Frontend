/* What the kernel says every thread of this process waits for, for the gpud stall sampler: the wait message (ki_wmesg), the name of the lock a
 * thread is blocked on (ki_lockname, set when KI_LOCKBLOCK is: a vm_map lock shows as such) and the thread name (ki_tdname), summarised as a
 * histogram over all threads so a process-wide stall shows as "N threads in the same wait".
 *
 * The sources, in order: sysctl kern.proc.pid with KERN_PROC_INC_THREAD (one record per thread); when the kernel refuses that (the console's
 * did: errno 2 on every call of the first sampler), plain KERN_PROC_PID (one record: the process's first thread).  Each attempt's errno and the
 * buffer size are reported, so what a kernel supports is visible.  The records are walked by their own ki_structsize (the console's is larger
 * than the SDK's struct kinfo_proc: a buffer of sizeof(struct kinfo_proc) made the plain query fail with ENOMEM), the first record is shown with
 * its pid/tid/name so a field layout that differs from the SDK header is visible, and the buffers are static: the allocator may be the very lock
 * that is held.  Host-checked on FreeBSD by gpu-server/tests/gpud-stall-kproc.c. */
#pragma once
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

#define GPUD_STALL_KPROC_BUFFER (3u * 1024u * 1024u)   /* every thread of every process when the all-processes form is the one that answers */
#define GPUD_STALL_KPROC_GROUPS 40u

struct gpud_stall_kproc_group {
    char wmesg[WMESGLEN + 1];
    char lock[LOCKNAMELEN + 1];
    char tdname[TDNAMLEN + 1];
    unsigned count, blocked;
    int first_tid;
};

static char gpud_stall_kproc_buffer[GPUD_STALL_KPROC_BUFFER];
static struct gpud_stall_kproc_group gpud_stall_kproc_groups[GPUD_STALL_KPROC_GROUPS];

/* 0 and *len filled, or the errno of the failed sysctl.  arg: 0 = no argument (kern.proc.<flavour>), 1 = this pid, 2 = this process's effective uid. */
static inline int gpud_stall_kproc_fetch_ex(int flavour, int arg, size_t *len)
{
    int mib[4] = { CTL_KERN, KERN_PROC, flavour, arg == 2 ? (int)geteuid() : (int)getpid() };
    size_t size = sizeof(gpud_stall_kproc_buffer);
    errno = 0;
    if (sysctl(mib, arg ? 4 : 3, gpud_stall_kproc_buffer, &size, NULL, 0)) {
        *len = size;
        return errno ? errno : -1;
    }
    *len = size;
    return 0;
}
static inline int gpud_stall_kproc_fetch(int flavour, size_t *len) { return gpud_stall_kproc_fetch_ex(flavour, 1, len); }

/* Walks the fetched records into gpud_stall_kproc_groups. Returns the number of groups; *threads is the record count. */
static inline unsigned gpud_stall_kproc_group_records(size_t len, int only_self, unsigned *threads, unsigned *blocked_total, int *first_structsize,
                                                      unsigned *skipped, unsigned *foreign_pid, int *first_pid, int *first_tid,
                                                      char *first_name, size_t first_name_size)
{
    unsigned groups = 0;
    *threads = *blocked_total = *skipped = *foreign_pid = 0;
    *first_structsize = *first_pid = *first_tid = 0;
    if (first_name_size) first_name[0] = '\0';
    const size_t need = offsetof(struct kinfo_proc, ki_lockname) + sizeof(((struct kinfo_proc *)0)->ki_lockname);
    for (size_t off = 0; off + sizeof(int) <= len;) {
        const struct kinfo_proc *kp = (const void *)(gpud_stall_kproc_buffer + off);
        if (kp->ki_structsize <= 0 || off + (size_t)kp->ki_structsize > len) break;
        off += (size_t)kp->ki_structsize;
        if (only_self && (size_t)kp->ki_structsize >= offsetof(struct kinfo_proc, ki_pid) + sizeof(kp->ki_pid) && kp->ki_pid != getpid()) continue;
        if (!*threads) {
            *first_structsize = kp->ki_structsize;
            *first_pid = (int)kp->ki_pid;
            *first_tid = (int)kp->ki_tid;
            snprintf(first_name, first_name_size, "%.16s", kp->ki_tdname);
        }
        (*threads)++;
        if ((size_t)kp->ki_structsize < need) { (*skipped)++; continue; }
        if (kp->ki_pid != getpid()) (*foreign_pid)++;
        const int blocked = (kp->ki_kiflag & KI_LOCKBLOCK) != 0;
        if (blocked) (*blocked_total)++;
        const char *wmesg = kp->ki_wmesg[0] ? kp->ki_wmesg : "-";
        const char *lock = blocked ? kp->ki_lockname : "-";
        unsigned g;
        for (g = 0; g < groups; g++) {
            struct gpud_stall_kproc_group *x = &gpud_stall_kproc_groups[g];
            if (!strncmp(x->wmesg, wmesg, sizeof(x->wmesg) - 1) && !strncmp(x->lock, lock, sizeof(x->lock) - 1) &&
                !strncmp(x->tdname, kp->ki_tdname, sizeof(x->tdname) - 1)) {
                x->count++;
                x->blocked += (unsigned)blocked;
                break;
            }
        }
        if (g == groups && groups < GPUD_STALL_KPROC_GROUPS) {
            struct gpud_stall_kproc_group *x = &gpud_stall_kproc_groups[groups++];
            snprintf(x->wmesg, sizeof(x->wmesg), "%s", wmesg);
            snprintf(x->lock, sizeof(x->lock), "%s", lock);
            snprintf(x->tdname, sizeof(x->tdname), "%s", kp->ki_tdname);
            x->count = 1;
            x->blocked = (unsigned)blocked;
            x->first_tid = (int)kp->ki_tid;
        }
    }
    return groups;
}

/* One report: a header line (which sysctl answered, record count, layout facts) and the histogram lines, biggest group first. emit() gets
 * one finished line at a time. */
/* The per-thread forms, tried in order (every one is a kern.proc node with INC_THREAD set): pid_td (this pid), proc_td (every process, filtered
 * by pid), uid_td (every process of this uid, filtered by pid), then the plain kern.proc.pid (the first thread only).  skip bit n pretends
 * form n is refused (the host test uses it); the errno of each form is in the header line. */
static inline void gpud_stall_kproc_report_unlocked(void (*emit)(const char *line), int skip)
{
    static const struct { int flavour, arg; const char *name; } forms[3] = {
        { KERN_PROC_PID | KERN_PROC_INC_THREAD, 1, "kern.proc.pid_td" },
        { KERN_PROC_PROC | KERN_PROC_INC_THREAD, 0, "kern.proc.proc_td filtered by pid" },
        { KERN_PROC_UID | KERN_PROC_INC_THREAD, 2, "kern.proc.uid_td filtered by pid" },
    };
    char line[600], source[120];
    size_t len = 0;
    int only_self = 0, errs[3] = { -2, -2, -2 }, e_plain = 0, got = -1;
    for (int i = 0; i < 3 && got < 0; i++) {
        errs[i] = (skip >> i) & 1 ? ENOENT : gpud_stall_kproc_fetch_ex(forms[i].flavour, forms[i].arg, &len);
        if (!errs[i]) {
            got = i;
            only_self = forms[i].arg != 1;
            snprintf(source, sizeof(source), "per-thread records (%s)", forms[i].name);
        }
    }
    if (got < 0) {
        size_t plain_len = 0;
        e_plain = gpud_stall_kproc_fetch(KERN_PROC_PID, &plain_len);
        len = plain_len;
        snprintf(source, sizeof(source), "ONE record (plain KERN_PROC_PID: the first thread only; every per-thread form refused)");
        if (e_plain) {
            snprintf(line, sizeof(line), "kernel threads: all sysctls failed: pid_td errno=%d, proc_td errno=%d, uid_td errno=%d, KERN_PROC_PID errno=%d (buffer %zu, needed %zu)",
                     errs[0], errs[1], errs[2], e_plain, sizeof(gpud_stall_kproc_buffer), len);
            emit(line);
            return;
        }
    }
    unsigned threads, blocked_total, skipped, foreign;
    int structsize, first_pid, first_tid;
    char first_name[20];
    const unsigned groups = gpud_stall_kproc_group_records(len, only_self, &threads, &blocked_total, &structsize, &skipped, &foreign, &first_pid, &first_tid,
                                                           first_name, sizeof(first_name));
    snprintf(line, sizeof(line),
             "kernel threads: %s: threads=%u lock_blocked=%u groups=%u bytes=%zu structsize=%d sdk_structsize=%zu pid_td_errno=%d proc_td_errno=%d uid_td_errno=%d plain_errno=%d "
             "first=[pid=%d tid=%d name=%s] self_pid=%d foreign_pid_records=%u short_records=%u",
             source, threads, blocked_total, groups, len, structsize, sizeof(struct kinfo_proc), errs[0], errs[1], errs[2], e_plain, first_pid, first_tid,
             first_name, (int)getpid(), foreign, skipped);
    emit(line);
    /* biggest group first (selection by repeated max: at most GPUD_STALL_KPROC_GROUPS) */
    unsigned done[GPUD_STALL_KPROC_GROUPS] = { 0 };
    size_t n = 0;
    char hist[560];
    hist[0] = '\0';
    for (unsigned shown = 0; shown < groups; shown++) {
        unsigned best = groups;
        for (unsigned g = 0; g < groups; g++)
            if (!done[g] && (best == groups || gpud_stall_kproc_groups[g].count > gpud_stall_kproc_groups[best].count)) best = g;
        done[best] = 1;
        const struct gpud_stall_kproc_group *x = &gpud_stall_kproc_groups[best];
        char item[120];
        const int w = snprintf(item, sizeof(item), " [x%u wmesg=%s lock=%s name=%s tid0=%d%s]", x->count, x->wmesg, x->lock, x->tdname, x->first_tid,
                               x->blocked ? " BLOCKED" : "");
        if (n + (size_t)w + 1 >= sizeof(hist)) {
            snprintf(line, sizeof(line), "kernel threads histogram:%s", hist);
            emit(line);
            n = 0;
            hist[0] = '\0';
        }
        n += (size_t)snprintf(hist + n, sizeof(hist) - n, "%s", item);
    }
    if (n) {
        snprintf(line, sizeof(line), "kernel threads histogram:%s", hist);
        emit(line);
    }
}

/* One shared fetch buffer: the stall sampler and the periodic thread census may report at the same time. */
static inline void gpud_stall_kproc_report_ex(void (*emit)(const char *line), int skip)
{
    static pthread_mutex_t report_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&report_lock);
    gpud_stall_kproc_report_unlocked(emit, skip);
    pthread_mutex_unlock(&report_lock);
}

static inline void gpud_stall_kproc_report(void (*emit)(const char *line)) { gpud_stall_kproc_report_ex(emit, 0); }
