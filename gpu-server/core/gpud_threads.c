#define _GNU_SOURCE
/* A count of the threads Mesa, Zink, RADV and vrend start in this process, by entry function, for the host-memory sample.
 * Every thread of the PS5 host process costs a 2 MiB stack that is resident in full plus a guard page (two vm_map regions): the vm_map of a
 * session with Firefox filled up with runs of such stacks.  The thread starters (Mesa's and the core tree's c11 thrd_create, patches 0023/0062)
 * call ps5wl_thread_event() when a thread begins and ends; this keeps live/created/peak per entry function and prints them on request.
 * The entry function is shown as module + offset (dladdr): resolve it against the module's symbol table. */
#include "ps5log.h"
#include "ps5wl_gpud.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define CLASSES 48u
static struct { void *func; unsigned live, created, peak; } classes[CLASSES];
static unsigned class_count, overflow, total_live, total_created, total_peak;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

void ps5wl_thread_event(int started, void *func)
{
    pthread_mutex_lock(&lock);
    unsigned i;
    for (i = 0; i < class_count; i++)
        if (classes[i].func == func) break;
    if (i == class_count) {
        if (class_count < CLASSES) classes[class_count++].func = func;
        else { overflow++; i = CLASSES; }
    }
    if (started) {
        total_created++;
        if (++total_live > total_peak) total_peak = total_live;
        if (i < CLASSES) {
            classes[i].created++;
            if (++classes[i].live > classes[i].peak) classes[i].peak = classes[i].live;
        }
    } else {
        if (total_live) total_live--;
        if (i < CLASSES && classes[i].live) classes[i].live--;
    }
    pthread_mutex_unlock(&lock);
}

void ps5wl_gpud_log_threads(void)
{
    struct { void *func; unsigned live, created, peak; } snap[CLASSES];
    unsigned n, live, created, peak, over;
    pthread_mutex_lock(&lock);
    n = class_count; live = total_live; created = total_created; peak = total_peak; over = overflow;
    memcpy(snap, classes, sizeof(snap));
    pthread_mutex_unlock(&lock);
    ps5log("gpud threads: started-by-Mesa/core live=%u created=%u peak=%u entry_classes=%u unclassified=%u", live, created, peak, n, over);
    /* Called every 15 s by the gpud watchdog: the per-entry detail (dladdr and up to a few log lines) only when a thread started or ended since
     * the last call, and at least every 8th call, so an idle process pays one summary line. */
    static unsigned last_live = ~0u, last_created = ~0u, quiet_calls;
    if (live == last_live && created == last_created && ++quiet_calls < 8) return;
    last_live = live;
    last_created = created;
    quiet_calls = 0;
    char line[700];
    size_t at = 0;
    for (unsigned i = 0; i < n; i++) {
        Dl_info info;
        char where[120];
        if (dladdr(snap[i].func, &info) && info.dli_fname) {
            const char *base = strrchr(info.dli_fname, '/');
            snprintf(where, sizeof(where), "%s+0x%lx", base ? base + 1 : info.dli_fname, (unsigned long)((uintptr_t)snap[i].func - (uintptr_t)info.dli_fbase));
        } else {
            snprintf(where, sizeof(where), "%p", snap[i].func);
        }
        const int w = snprintf(line + at, sizeof(line) - at, " [%s live=%u created=%u peak=%u]", where, snap[i].live, snap[i].created, snap[i].peak);
        if (w < 0 || at + (size_t)w >= sizeof(line) - 130) {
            ps5log("gpud threads by entry:%s", line);
            at = 0;
            line[0] = '\0';
            continue;
        }
        at += (size_t)w;
    }
    if (at) ps5log("gpud threads by entry:%s", line);
}
