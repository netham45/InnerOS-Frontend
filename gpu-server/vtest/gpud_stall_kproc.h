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
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

#define GPUD_STALL_KPROC_BUFFER (256u * 1024u)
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

/* 0 and *len filled, or the errno of the failed sysctl. */
static inline int gpud_stall_kproc_fetch(int flavour, size_t *len)
{
    int mib[4] = { CTL_KERN, KERN_PROC, flavour, (int)getpid() };
    size_t size = sizeof(gpud_stall_kproc_buffer);
    errno = 0;
    if (sysctl(mib, 4, gpud_stall_kproc_buffer, &size, NULL, 0)) {
        *len = size;
        return errno ? errno : -1;
    }
    *len = size;
    return 0;
}

/* Walks the fetched records into gpud_stall_kproc_groups. Returns the number of groups; *threads is the record count. */
static inline unsigned gpud_stall_kproc_group_records(size_t len, unsigned *threads, unsigned *blocked_total, int *first_structsize,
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
static inline void gpud_stall_kproc_report_ex(void (*emit)(const char *line), int pretend_per_thread_refused)
{
    char line[600];
    size_t len = 0;
    const int e_threads = pretend_per_thread_refused ? ENOENT : gpud_stall_kproc_fetch(KERN_PROC_PID | KERN_PROC_INC_THREAD, &len);
    const char *source = "per-thread records";
    int e_plain = 0;
    if (e_threads) {
        size_t plain_len = 0;
        e_plain = gpud_stall_kproc_fetch(KERN_PROC_PID, &plain_len);
        len = plain_len;
        source = "ONE record (plain KERN_PROC_PID: the first thread only; per-thread query refused)";
        if (e_plain) {
            snprintf(line, sizeof(line), "kernel threads: both sysctls failed: KERN_PROC_PID|INC_THREAD errno=%d, KERN_PROC_PID errno=%d (buffer %zu, needed %zu)",
                     e_threads, e_plain, sizeof(gpud_stall_kproc_buffer), len);
            emit(line);
            return;
        }
    }
    unsigned threads, blocked_total, skipped, foreign;
    int structsize, first_pid, first_tid;
    char first_name[20];
    const unsigned groups = gpud_stall_kproc_group_records(len, &threads, &blocked_total, &structsize, &skipped, &foreign, &first_pid, &first_tid,
                                                           first_name, sizeof(first_name));
    snprintf(line, sizeof(line),
             "kernel threads: %s: threads=%u lock_blocked=%u groups=%u bytes=%zu structsize=%d sdk_structsize=%zu per_thread_errno=%d plain_errno=%d "
             "first=[pid=%d tid=%d name=%s] self_pid=%d foreign_pid_records=%u short_records=%u",
             source, threads, blocked_total, groups, len, structsize, sizeof(struct kinfo_proc), e_threads, e_plain, first_pid, first_tid,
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

static inline void gpud_stall_kproc_report(void (*emit)(const char *line)) { gpud_stall_kproc_report_ex(emit, 0); }
