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
    return 0;
}
