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
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/mman.h>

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

static void log_thread_stacks(void);

void ps5wl_gpud_log_threads(void)
{
    struct { void *func; unsigned live, created, peak; } snap[CLASSES];
    unsigned n, live, created, peak, over;
    pthread_mutex_lock(&lock);
    n = class_count; live = total_live; created = total_created; peak = total_peak; over = overflow;
    memcpy(snap, classes, sizeof(snap));
    pthread_mutex_unlock(&lock);
    ps5log("gpud threads: started-by-Mesa/core live=%u created=%u peak=%u entry_classes=%u unclassified=%u", live, created, peak, n, over);
    log_thread_stacks();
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

/* ---- pooled thread stacks (ps5wl_gpud.h) ----
 * A stack slot is 512 KiB of direct memory (the PS5 default is 2 MiB, resident in full either way; the deepest thread measured on the console used 311 KiB), with its
 * lowest 16 KiB made inaccessible as the guard.  At most 160 slots: 80 MiB, the stacks' part of the GPU server's fixed host share.  A game session needed
 * up to 219 when every context had a ring monitor, disk cache writers and pipeline workers of its own; about 80 of those threads are gone (one monitor, one set
 * of writers, venus_workers.c).  A thread beyond the slots gets a stack of the same size from flexible memory.  All are made at once right after the RAM donation (ps5wl_gpud_reserve_stacks).  Slots are never returned to the SDK: the pool stays at its high-water mark in direct memory (the GPU pool), not in flexible memory, and a slot
 * is reused only after pthread_join of its last thread has returned, when that thread can no longer run on it.  The stacks of the threads Mesa and the core start (the
 * compile rings and workers, the stream workers, the Zink and vrend threads) were measured on the host model at under 100 KiB for the 300 KiB UE-style shaders of the
 * benchmark (ulimit -s: the compile threads fail at 80 KiB, pass at 96 KiB); used_max_kib on the pool's log line is the real number on the console. */
#define STACK_BYTES (UINT64_C(512) << 10)
#define STACK_GUARD UINT64_C(16384)
#define STACK_SLOTS 160u

/* A new slot is painted with STACK_PAINT from the guard to the top, so the deepest a thread of the slot ever went can be read back (stack_highwater): a stack grows down
 * from the top, so the untouched part is the bottom and the first word that is not the pattern, scanned from the bottom, is the deepest frame.  The scan reads every
 * word up to it (about 512 KiB a slot, ~120 slots, every 15 s: some 20 ms of one core); a coarser stride can step over a sparsely written word. */
#define STACK_PAINT UINT64_C(0xC5A5C5A5DEADC0DE)
static void stack_paint(void *base)
{
    uint64_t *p = (uint64_t *)((char *)base + STACK_GUARD);
    const uint64_t *end = (uint64_t *)((char *)base + STACK_BYTES);
    while (p < end) *p++ = STACK_PAINT;
}

/* KiB of the slot's stack a thread has ever used, folded into the maximum and the counts of slots past 256 KiB and 384 KiB. */
static void stack_highwater(const void *base, unsigned *max_kib, unsigned *over256, unsigned *over384)
{
    const char *low = (const char *)base + STACK_GUARD;
    const char *top = (const char *)base + STACK_BYTES;
    const char *at = low;
    while (at < top && *(const uint64_t *)at == STACK_PAINT) at += sizeof(uint64_t);
    const unsigned kib = (unsigned)((size_t)(top - at) >> 10);
    if (kib > *max_kib) *max_kib = kib;
    if (kib >= 256) ++*over256;
    if (kib >= 384) ++*over384;
}

/* Heap accounting (common/census/ps5wl_census.c): weak, absent in a build without the census. */
extern void ps5wl_census_thread_set(unsigned owner, unsigned role) __attribute__((weak));
extern unsigned ps5wl_census_thread_owner(void) __attribute__((weak));
extern void ps5wl_census_thread_exit(void) __attribute__((weak));   /* the ledger slot of the ending thread: freed or kept as a dead row (common/census) */
/* The stall sampler's thread registry (vtest.c): the fatal-signal report names what each registered thread waits on. Absent in a host test. */
extern void gpud_thread_register_entry(const char *name, void *entry) __attribute__((weak));
extern void gpud_thread_unregister(void) __attribute__((weak));
struct stack_slot {
    struct stack_slot *next;
    void *base;
};
struct pooled_thread {
    struct pooled_thread *next;
    pthread_t id;
    struct stack_slot *stack;      /* NULL: the thread runs on a libthr default stack */
    void *(*entry)(void *);
    void *arg;
    bool adopted, finished;
    unsigned owner;                /* heap accounting owner of the creating thread (the Venus/virgl context it works for), 0 = none */
};
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reap_cond = PTHREAD_COND_INITIALIZER;
static struct stack_slot *free_slots;
static struct pooled_thread *threads, *reap_queue;
static unsigned slots_made, slots_failed, slots_making;
enum { REAPER_NONE, REAPER_STARTING, REAPER_STARTED };
static int reaper_state;

#ifdef PS5WL_PS5
int64_t sceKernelGetDirectMemorySize(void);
int sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
int sceKernelMapDirectMemory(void **, size_t, int, int, intptr_t, size_t);
int sceKernelReleaseDirectMemory(intptr_t, size_t);
int sceKernelMprotect(const void *, size_t, int);
/* CPU read/write direct memory (type 12, CPU and GPU read/write). */
#define STACK_DIRECT_TYPE 12
#define STACK_DIRECT_PROT 0x33

static void *stack_map(void)
{
    const int64_t pool = sceKernelGetDirectMemorySize();
    int64_t physical = 0;
    int rc = pool > 0 ? sceKernelAllocateDirectMemory(0, pool, STACK_BYTES, STACK_BYTES, STACK_DIRECT_TYPE, &physical) : -1;
    if (rc) {
        ps5log("gpud thread stacks: direct allocation refused rc=0x%08x slots=%u; default stack", (unsigned)rc, slots_made);
        return NULL;
    }
    void *base = NULL;
    rc = sceKernelMapDirectMemory(&base, STACK_BYTES, STACK_DIRECT_PROT, 0, physical, STACK_BYTES);
    if (rc) {
        ps5log("gpud thread stacks: direct map refused rc=0x%08x slots=%u; default stack", (unsigned)rc, slots_made);
        (void)sceKernelReleaseDirectMemory(physical, STACK_BYTES);
        return NULL;
    }
    rc = sceKernelMprotect(base, STACK_GUARD, 0);
    if (rc && !slots_made)
        ps5log("gpud thread stacks: guard refused rc=0x%08x; stacks run unguarded", (unsigned)rc);
    return base;
}
#else
static void *stack_map(void)
{
    /* 2 MiB-aligned like the console's direct slots. */
    char *raw = mmap(NULL, 2 * STACK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED)
        return NULL;
    char *base = (char *)(((uintptr_t)raw + STACK_BYTES - 1) & ~(uintptr_t)(STACK_BYTES - 1));
    if (base > raw) munmap(raw, (size_t)(base - raw));
    munmap(base + STACK_BYTES, (size_t)(raw + 2 * STACK_BYTES - (base + STACK_BYTES)));
    (void)mprotect(base, STACK_GUARD, PROT_NONE);
    return base;
}
#endif

/* pool_lock guards only the lists and counters below; nothing that can block (calloc/free, the direct-memory allocation and mapping, pthread_create,
 * pthread_join, logging) runs under it.  Past incident: the lock was held across all of those, so one slow allocator or kernel call stalled every
 * thread creation, exit and join in the process behind it.
 *
 * Joiner guarantee: a thread's id is published to the caller only when ps5wl_thread_create returns, and the record is listed (under the lock, no blocking
 * call inside) before it returns, so a joiner that holds the id always finds it.  A thread that finishes before it is listed only sets t->finished. */

/* Called with pool_lock held: a free slot, or (*make) permission to map one (counted in slots_making so concurrent creators cannot exceed STACK_SLOTS). */
static struct stack_slot *stack_reserve(bool *make)
{
    struct stack_slot *slot = free_slots;
    *make = false;
    if (slot) {
        free_slots = slot->next;
        return slot;
    }
    if (slots_made + slots_making < STACK_SLOTS)
        *make = true, slots_making++;
    else
        slots_failed++;
    return NULL;
}

/* No lock held. */
static struct stack_slot *stack_make(void)
{
    struct stack_slot *slot = calloc(1, sizeof(*slot));
    if (slot && !(slot->base = stack_map())) {
        free(slot);
        slot = NULL;
    }
    if (slot) stack_paint(slot->base);
    pthread_mutex_lock(&pool_lock);
    slots_making--;
    if (slot) slots_made++;
    else slots_failed++;
    pthread_mutex_unlock(&pool_lock);
    return slot;
}

/* Called with pool_lock held. */
static void slot_return(struct stack_slot *slot)
{
    if (slot) {
        slot->next = free_slots;
        free_slots = slot;
    }
}

int ps5wl_gpud_reserve_stacks(void)
{
    for (;;) {
        bool make = false;
        pthread_mutex_lock(&pool_lock);
        if (slots_made + slots_making < STACK_SLOTS) {
            make = true;
            slots_making++;
        }
        pthread_mutex_unlock(&pool_lock);
        if (!make) return 0;
        struct stack_slot *slot = stack_make();
        if (!slot) return -ENOMEM;
        pthread_mutex_lock(&pool_lock);
        slot_return(slot);
        pthread_mutex_unlock(&pool_lock);
    }
}

static struct pooled_thread *thread_find(pthread_t id)
{
    for (struct pooled_thread *t = threads; t; t = t->next)
        if (pthread_equal(t->id, id)) return t;
    return NULL;
}

static void unlink_thread(struct pooled_thread *t)
{
    for (struct pooled_thread **at = &threads; *at; at = &(*at)->next)
        if (*at == t) {
            *at = t->next;
            return;
        }
}

static void *reaper_main(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&pool_lock);
    for (;;) {
        while (!reap_queue)
            pthread_cond_wait(&reap_cond, &pool_lock);
        struct pooled_thread *t = reap_queue;
        reap_queue = t->next;
        t->next = NULL;
        pthread_mutex_unlock(&pool_lock);
        const int rc = pthread_join(t->id, NULL);   /* it has returned from its entry: this waits only for its exit */
        if (rc) {
            ps5log("gpud thread stacks: reaper join failed rc=%d; slot retained", rc);
        } else {
            pthread_mutex_lock(&pool_lock);
            slot_return(t->stack);
            pthread_mutex_unlock(&pool_lock);
        }
        free(t);
        pthread_mutex_lock(&pool_lock);
    }
    return NULL;
}

/* Called with pool_lock held: t was unlinked from threads.  Returns true when the caller must start the reaper (after it drops the lock). */
static bool reap_queue_push(struct pooled_thread *t)
{
    t->next = reap_queue;
    reap_queue = t;
    pthread_cond_signal(&reap_cond);
    if (reaper_state != REAPER_NONE)
        return false;
    reaper_state = REAPER_STARTING;
    return true;
}

/* No lock held. */
static void reaper_launch(void)
{
    pthread_t reaper;
    const bool ok = pthread_create(&reaper, NULL, reaper_main, NULL) == 0;
    if (ok)
        pthread_detach(reaper);
    else
        ps5log("gpud thread stacks: reaper thread refused; adopted threads keep their slots");
    pthread_mutex_lock(&pool_lock);
    reaper_state = ok ? REAPER_STARTED : REAPER_NONE;   /* a refusal is retried by the next exit */
    pthread_mutex_unlock(&pool_lock);
}

static void *pooled_main(void *p)
{
    struct pooled_thread *t = p;
    /* heap accounting (common/census): the threads a context's worker starts (Venus ring/queue, RADV and Zink helpers) work for that context */
    if (t->owner && ps5wl_census_thread_set)
        ps5wl_census_thread_set(t->owner, 0);
    if (gpud_thread_register_entry)
        gpud_thread_register_entry("pool", (void *)t->entry);
    void *result = t->entry(t->arg);
    if (gpud_thread_unregister)
        gpud_thread_unregister();
    if (ps5wl_census_thread_exit)
        ps5wl_census_thread_exit();
    bool launch = false;
    pthread_mutex_lock(&pool_lock);
    t->finished = true;
    if (t->adopted) {
        unlink_thread(t);
        launch = reap_queue_push(t);
    }
    pthread_mutex_unlock(&pool_lock);
    if (launch) reaper_launch();
    return result;
}

int ps5wl_thread_create(pthread_t *thread, void *(*entry)(void *), void *arg)
{
    struct pooled_thread *t = calloc(1, sizeof(*t));
    if (!t) return ENOMEM;
    t->entry = entry;
    t->arg = arg;
    t->owner = ps5wl_census_thread_owner ? ps5wl_census_thread_owner() : 0;
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc) {
        free(t);
        return rc;
    }
    bool make = false;
    pthread_mutex_lock(&pool_lock);
    t->stack = stack_reserve(&make);
    pthread_mutex_unlock(&pool_lock);
    if (!t->stack && make)
        t->stack = stack_make();
    if (t->stack)
        rc = pthread_attr_setstack(&attr, (char *)t->stack->base + STACK_GUARD, STACK_BYTES - STACK_GUARD);
    else
        rc = pthread_attr_setstacksize(&attr, STACK_BYTES);
    if (!rc) rc = pthread_create(&t->id, &attr, pooled_main, t);
    pthread_attr_destroy(&attr);
    pthread_mutex_lock(&pool_lock);
    if (rc) {
        slot_return(t->stack);
    } else {
        t->next = threads;
        threads = t;
        *thread = t->id;
    }
    pthread_mutex_unlock(&pool_lock);
    if (rc) free(t);
    return rc;
}

int ps5wl_thread_join(pthread_t thread, void **result)
{
    const int rc = pthread_join(thread, result);
    if (rc) return rc;
    pthread_mutex_lock(&pool_lock);
    struct pooled_thread *t = thread_find(thread);
    if (t) {
        unlink_thread(t);
        slot_return(t->stack);
    }
    pthread_mutex_unlock(&pool_lock);
    free(t);
    return 0;
}

int ps5wl_thread_adopt(pthread_t thread)
{
    bool launch = false;
    pthread_mutex_lock(&pool_lock);
    struct pooled_thread *t = thread_find(thread);
    if (t) {
        if (t->finished) {
            unlink_thread(t);
            launch = reap_queue_push(t);
        } else {
            t->adopted = true;
        }
    }
    pthread_mutex_unlock(&pool_lock);
    if (launch) reaper_launch();
    return t ? 0 : pthread_detach(thread);
}

static void log_thread_stacks(void)
{
    unsigned free_count = 0, live = 0;
    pthread_mutex_lock(&pool_lock);
    if (!slots_made && !slots_failed) {
        pthread_mutex_unlock(&pool_lock);
        return;
    }
    for (struct stack_slot *s = free_slots; s; s = s->next) free_count++;
    for (struct pooled_thread *t = threads; t; t = t->next) live++;
    const unsigned made = slots_made, failed = slots_failed;
    pthread_mutex_unlock(&pool_lock);
    /* the slots are never unmapped: their bases are copied under the lock and scanned without it, so thread creation never waits for the scan */
    void *bases[STACK_SLOTS];
    unsigned nbases = 0;
    pthread_mutex_lock(&pool_lock);
    for (struct stack_slot *s = free_slots; s && nbases < STACK_SLOTS; s = s->next) bases[nbases++] = s->base;
    for (struct pooled_thread *t = threads; t && nbases < STACK_SLOTS; t = t->next) if (t->stack) bases[nbases++] = t->stack->base;
    pthread_mutex_unlock(&pool_lock);
    unsigned hw_max = 0, hw_ge256 = 0, hw_ge384 = 0;
    for (unsigned i = 0; i < nbases; i++) stack_highwater(bases[i], &hw_max, &hw_ge256, &hw_ge384);
    ps5log("gpud thread stacks: direct_slots=%u free=%u pooled_threads=%u fallback=%u slot_bytes=%llu used_max_kib=%u slots_over_256k=%u slots_over_384k=%u",
           made, free_count, live, failed, (unsigned long long)STACK_BYTES, hw_max, hw_ge256, hw_ge384);
}
