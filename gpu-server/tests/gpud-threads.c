/* Host test of gpu-server/core/gpud_threads.c: the live/created/peak counts per entry function, the log lines the host-memory sample prints,
 * and the pooled thread stacks (reuse after join, reuse after an adopted thread's reaper join, distinct slots for live threads).
 *   cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/include -Icommon/ps5log -o build/gpud-threads gpu-server/tests/gpud-threads.c gpu-server/core/gpud_threads.c -ldl -pthread && build/gpud-threads */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>

int ps5wl_thread_create(pthread_t *thread, void *(*entry)(void *), void *arg);
int ps5wl_thread_join(pthread_t thread, void **result);
int ps5wl_thread_adopt(pthread_t thread);
extern void *__libc_calloc(size_t, size_t);
static atomic_int slow_calloc_us, gate, helper_rc, stress_errors;
static pthread_t third;
/* The pool allocates a 16-byte stack_slot record for every new slot: that call is the slow one (a stand-in for the allocator or the direct-memory
 * allocation and mapping that used to run under pool_lock). */
void *calloc(size_t n, size_t s)
{
    const int us = atomic_load(&slow_calloc_us);
    if (us && n * s == 2 * sizeof(void *))
        usleep((useconds_t)us);
    return __libc_calloc(n, s);
}
static void *gate_entry(void *unused)
{
    (void)unused;
    while (!atomic_load(&gate)) sched_yield();
    return NULL;
}
static void *quick_entry(void *unused) { return unused; }
static void *create_third(void *unused)
{
    (void)unused;
    atomic_store(&helper_rc, -1);
    const int rc = ps5wl_thread_create(&third, quick_entry, NULL);
    atomic_store(&helper_rc, rc);
    return NULL;
}
static void *churn(void *arg)
{
    unsigned seed = (unsigned)(intptr_t)arg + 1;
    for (int i = 0; i < 300; i++) {
        pthread_t t;
        if (ps5wl_thread_create(&t, quick_entry, NULL)) {
            atomic_fetch_add(&stress_errors, 1);
            continue;
        }
        if (rand_r(&seed) % 3 == 0) {
            if (ps5wl_thread_adopt(t)) atomic_fetch_add(&stress_errors, 1);   /* detached by the pool: its slot returns through the reaper */
        } else if (ps5wl_thread_join(t, NULL)) {
            atomic_fetch_add(&stress_errors, 1);
        }
    }
    return NULL;
}

static void *deep_entry(void *unused)
{
    volatile char buf[300 * 1024];
    (void)unused;
    for (size_t i = 0; i < sizeof(buf); i += 512) buf[i] = 1;
    return (void *)(uintptr_t)buf[0];
}

static char captured[4096];
void ps5log(const char *fmt, ...)
{
    char line[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    strncat(captured, line, sizeof(captured) - strlen(captured) - 2);
    strcat(captured, "\n");
}
void ps5wl_thread_event(int started, void *func);
void ps5wl_gpud_log_threads(void);
int ps5wl_thread_create(pthread_t *thread, void *(*entry)(void *), void *arg);
int ps5wl_thread_join(pthread_t thread, void **result);
int ps5wl_thread_adopt(pthread_t thread);

static void *stack_of(void *arg)
{
    volatile char probe[64 * 1024];   /* below the guard only if the slot is far too small */
    probe[0] = 1;
    *(uintptr_t *)arg = (uintptr_t)probe;
    return (void *)(uintptr_t)(probe[0] + 41);
}
static atomic_int adopted_done;
static void *adopted_entry(void *arg)
{
    *(void **)arg = __builtin_frame_address(0);
    atomic_fetch_add(&adopted_done, 1);
    return NULL;
}
static uintptr_t slot_of(void *sp) { return (uintptr_t)sp >> 21; }   /* slots are 2 MiB-aligned direct (or mmap) ranges */

static void entry_a(void) {}
static void entry_b(void) {}

int main(void)
{
    for (int i = 0; i < 5; i++) ps5wl_thread_event(1, (void *)entry_a);
    for (int i = 0; i < 2; i++) ps5wl_thread_event(1, (void *)entry_b);
    for (int i = 0; i < 3; i++) ps5wl_thread_event(0, (void *)entry_a);
    ps5wl_gpud_log_threads();
    printf("%s", captured);
    assert(strstr(captured, "live=4 created=7 peak=7 entry_classes=2 unclassified=0"));
    assert(strstr(captured, "live=2 created=5 peak=5]"));      /* entry_a: 5 started, 3 ended */
    assert(strstr(captured, "live=2 created=2 peak=2]"));      /* entry_b */
    puts("PASS per-entry thread accounting");
    /* The watchdog calls it every 15 s: an unchanged process prints the summary only, a change brings the per-entry lines back. */
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    assert(strstr(captured, "live=4 created=7 peak=7"));
    assert(!strstr(captured, "threads by entry"));
    ps5wl_thread_event(1, (void *)entry_b);
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    assert(strstr(captured, "live=3 created=3 peak=3]"));
    for (int i = 0; i < 8; i++) {
        captured[0] = '\0';
        ps5wl_gpud_log_threads();
        assert(!strstr(captured, "threads by entry") == (i < 7));   /* forced again on the 8th quiet call */
    }
    puts("PASS unchanged census prints the summary only");

    /* Pooled stacks: a joined thread's slot is reused by the next thread; an adopted thread's slot comes back via the reaper. */
    void *sp1 = NULL, *sp2 = NULL, *result = NULL;
    pthread_t t;
    assert(!ps5wl_thread_create(&t, stack_of, &sp1));
    assert(!ps5wl_thread_join(t, &result) && (uintptr_t)result == 42);
    assert(!ps5wl_thread_create(&t, stack_of, &sp2));
    assert(!ps5wl_thread_join(t, NULL));
    assert(sp1 && slot_of(sp1) == slot_of(sp2));
    puts("PASS joined thread's stack slot is reused");
    void *sp3 = NULL, *sp4 = NULL;
    assert(!ps5wl_thread_create(&t, adopted_entry, &sp3));
    assert(!ps5wl_thread_adopt(t));
    while (atomic_load(&adopted_done) < 1) sched_yield();
    for (int i = 0; i < 500; i++) {               /* the reaper has returned the slot once every made slot is free again (the free list is LIFO) */
        unsigned made0 = 0, free0 = 99;
        captured[0] = '\0';
        ps5wl_gpud_log_threads();
        const char *line = strstr(captured, "gpud thread stacks: direct_slots=");
        if (line && sscanf(line, "gpud thread stacks: direct_slots=%u free=%u", &made0, &free0) == 2 && made0 == free0) break;
        usleep(10000);
    }
    for (int i = 0; i < 200; i++) {               /* the reaper joins it, then the slot is free again */
        pthread_t u;
        sp4 = NULL;
        assert(!ps5wl_thread_create(&u, stack_of, &sp4));
        assert(!ps5wl_thread_join(u, NULL));
        if (slot_of(sp4) == slot_of(sp3)) break;
        usleep(10000);
    }
    assert(slot_of(sp4) == slot_of(sp3));
    pthread_t a, b;
    void *spa = NULL, *spb = NULL;
    assert(!ps5wl_thread_create(&a, stack_of, &spa) && !ps5wl_thread_create(&b, stack_of, &spb));
    assert(!ps5wl_thread_join(a, NULL) && !ps5wl_thread_join(b, NULL));
    assert(slot_of(spa) != slot_of(spb));        /* two live threads never share a slot */
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    assert(strstr(captured, "gpud thread stacks: direct_slots=2 free=2 pooled_threads=0 fallback=0"));
    puts("PASS adopted thread's slot returns through the reaper; live threads hold distinct slots");

    /* Lock scope: a stack slot being made (calloc here slept 300 ms, standing for a slow allocator or direct-memory call) must not hold pool_lock.
     * Two live threads hold both slots, a helper creates a third (slot made unlocked, slow); meanwhile adopt and the 15 s log take pool_lock and must
     * not wait for it. */
    pthread_t g1, g2;
    atomic_store(&gate, 0);
    assert(!ps5wl_thread_create(&g1, gate_entry, NULL) && !ps5wl_thread_create(&g2, gate_entry, NULL));
    atomic_store(&slow_calloc_us, 300000);
    pthread_t helper;
    atomic_store(&helper_rc, -1);
    assert(!pthread_create(&helper, NULL, create_third, NULL));
    usleep(60000);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(!ps5wl_thread_adopt(g1));
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double waited_ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("adopt + log while a slot is being made: %.2f ms (slot make sleeps 300 ms)\n", waited_ms);
    assert(waited_ms < 100.0);
    assert(atomic_load(&helper_rc) == -1);   /* the helper is still inside its slow slot make: the measurement overlapped it */
    atomic_store(&slow_calloc_us, 0);
    pthread_join(helper, NULL);
    assert(atomic_load(&helper_rc) == 0);
    atomic_store(&gate, 1);
    assert(!ps5wl_thread_join(g2, NULL));
    assert(!ps5wl_thread_join(third, NULL));
    puts("PASS no blocking call runs under pool_lock (adopt and log are not held up by a slow slot make)");

    /* Contention: many threads creating, exiting, joining and adopting at once; every slot comes home. */
    pthread_t workers[16];
    atomic_store(&stress_errors, 0);
    for (int i = 0; i < 16; i++)
        assert(!pthread_create(&workers[i], NULL, churn, (void *)(intptr_t)i));
    for (int i = 0; i < 16; i++)
        pthread_join(workers[i], NULL);
    assert(atomic_load(&stress_errors) == 0);
    unsigned made = 0, freed = 0, live = 1;
    for (int i = 0; i < 500 && (live || made != freed); i++) {   /* adopted threads leave through the reaper */
        captured[0] = '\0';
        ps5wl_gpud_log_threads();
        const char *line = strstr(captured, "gpud thread stacks: direct_slots=");
        assert(line && sscanf(line, "gpud thread stacks: direct_slots=%u free=%u pooled_threads=%u", &made, &freed, &live) == 3);
        usleep(10000);
    }
    printf("after churn: %u slots made, %u free, %u pooled threads left\n", made, freed, live);
    assert(live == 0 && made == freed && made <= 192);
    puts("PASS 16 threads x 300 create/exit/join/adopt cycles: no error, every slot returned");

    /* The slots are painted when they are made and the log line reads the deepest any thread went: a thread that uses 300 KiB shows as 300-500, the quick threads of the
     * churn as far less than 256. */
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    unsigned used = 0, over256 = 0;
    const char *hw = strstr(captured, "used_max_kib=");
    assert(hw && sscanf(hw, "used_max_kib=%u slots_over_256k=%u", &used, &over256) == 2);
    assert(used < 150 && over256 == 0);
    pthread_t deep;
    assert(!ps5wl_thread_create(&deep, deep_entry, NULL) && !ps5wl_thread_join(deep, NULL));
    captured[0] = '\0';
    ps5wl_gpud_log_threads();
    hw = strstr(captured, "used_max_kib=");
    assert(hw && sscanf(hw, "used_max_kib=%u slots_over_256k=%u", &used, &over256) == 2);
    assert(used >= 300 && used < 500 && over256 == 1);
    puts("PASS stack high-water: a 300 KiB thread reads back as 300-500 KiB (glibc thread start itself is ~70), the others under 150");
    return 0;
}
