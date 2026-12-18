/* Host test of vtest/gpud_stall_sample.h with the Linux ucontext decoder: a thread blocked in a call chain is sampled from another
 * thread; the head line must name a module and the stack scan must show a return address inside the blocked call chain.
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -rdynamic -O0 -fno-omit-frame-pointer -DPS5WL_GPUD_STALL_SAMPLE_TEST -Igpu-server/vtest \
 *    -o build/gpud-stall-sample gpu-server/tests/gpud-stall-sample.c -ldl && build/gpud-stall-sample */
#include "gpud_stall_sample.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static atomic_int entered;
static atomic_long worker_tid;
static char emitted[8192];
static void emit(const char *line) { strncat(emitted, line, sizeof(emitted) - strlen(emitted) - 2); strcat(emitted, "\n"); }

__attribute__((noinline)) void blocked_here_in_the_lock(void)
{
    atomic_store(&entered, 1);
    pthread_mutex_lock(&gate);          /* held by main: blocks until the test ends */
    pthread_mutex_unlock(&gate);
}
__attribute__((noinline)) void request_handler_calls_it(void) { blocked_here_in_the_lock(); atomic_store(&entered, 2); }
static void *worker(void *unused)
{
    (void)unused;
    atomic_store(&worker_tid, (long)syscall(SYS_gettid));
    request_handler_calls_it();
    return NULL;
}

int main(void)
{
    assert(gss_install());
    pthread_mutex_lock(&gate);
    pthread_t t;
    pthread_create(&t, NULL, worker, NULL);
    while (atomic_load(&entered) != 1) usleep(1000);
    usleep(20000);                      /* it is now inside the futex wait */
    static struct gss_request r;
    assert(gss_sample(t, &r, 500));
    assert(r.rip && r.nwords > 0);
    char head[720], scan[900];
    gss_format(&r, head, sizeof(head), scan, sizeof(scan));
    printf("%s\n%s\n", head, scan);
    assert(strstr(head, "rip=") && (strstr(head, "libc") || strstr(head, "libpthread") || strstr(head, "gpud-stall-sample")));
    assert(strstr(head, "blocked_here_in_the_lock") || strstr(scan, "blocked_here_in_the_lock") || strstr(head, "request_handler_calls_it") ||
           strstr(scan, "request_handler_calls_it"));
    /* a thread that is not the target ignores the signal: a second sample of the same thread still works */
    assert(gss_sample(t, &r, 500));

    /* The owner chase.  `t` is the owner: a fake libthr umutex names it (owner tid | contention bit), as _umtx_op(&m->m_lock, MUTEX_LOCK)'s rdi would. */
    const long owner = atomic_load(&worker_tid);
    assert(owner > 0);
    volatile uint32_t umutex_word[8] __attribute__((aligned(16))) = { (uint32_t)owner | GSS_UMUTEX_CONTESTED };
    const uintptr_t module_pc = (uintptr_t)&nanosleep;           /* any pc in the same module as the owner's blocked pc (libc) */
    struct gss_wait w;
    gss_wait_decode((uintptr_t)umutex_word, GSS_UMTX_OP_MUTEX_LOCK, &w);
    assert(w.word_ok && w.owner == owner && !strcmp(w.kind, "umutex"));
    gss_wait_decode((uintptr_t)umutex_word, GSS_UMTX_OP_MUTEX_WAIT, &w);
    assert(w.owner == owner);
    gss_wait_decode((uintptr_t)umutex_word, GSS_UMTX_OP_WAIT_UINT, &w);   /* a futex word (Mesa simple_mtx) has no owner field */
    assert(w.word_ok && w.owner == 0 && !strcmp(w.kind, "futex-word"));
    gss_wait_decode(0x10, GSS_UMTX_OP_MUTEX_LOCK, &w);                    /* an unmapped object is refused by the kernel, not faulted on */
    assert(!w.word_ok && w.owner == 0);
    gss_wait_decode(0, GSS_UMTX_OP_MUTEX_LOCK, &w);
    assert(!w.word_ok);
    gss_wait_decode((uintptr_t)umutex_word, 0x80, &w);                    /* poll()-like or unknown ops are not decoded */
    assert(!strcmp(w.kind, "other") && w.owner == 0);
    {   /* the owner field of a free or marker-valued umutex is not a thread id */
        volatile uint32_t free_word[4] __attribute__((aligned(16))) = { 0 };
        gss_wait_decode((uintptr_t)free_word, GSS_UMTX_OP_MUTEX_LOCK, &w);
        assert(w.word_ok && w.owner == 0);
    }
    emitted[0] = 0;
    gss_follow_owners("test waiter", (uintptr_t)umutex_word, GSS_UMTX_OP_MUTEX_LOCK, module_pc, false, emit);
    printf("%s", emitted);
    char want[64];
    snprintf(want, sizeof(want), "owner_tid=%ld", owner);
    assert(strstr(emitted, "stall-wait test waiter depth=0 kind=umutex") && strstr(emitted, want));
    snprintf(want, sizeof(want), "stall-owner test waiter depth=0 tid=%ld rip=", owner);
    assert(strstr(emitted, want));                                         /* the owner's registers and stack were sampled by tid */
    assert(strstr(emitted, "stack-scan"));
    emitted[0] = 0;                                                        /* the same owner again within 5 s: the wait is logged, the owner is not signalled again */
    gss_follow_owners("test waiter", (uintptr_t)umutex_word, GSS_UMTX_OP_MUTEX_LOCK, module_pc, false, emit);
    assert(strstr(emitted, "stall-wait") && !strstr(emitted, "stall-owner"));
    emitted[0] = 0;                                                        /* quiet mode (idle sweep workers) logs nothing for a futex word or a free umutex */
    gss_follow_owners("sweep worker", (uintptr_t)umutex_word, GSS_UMTX_OP_WAIT_UINT, module_pc, true, emit);
    assert(!emitted[0]);
    emitted[0] = 0;
    umutex_word[0] = (uint32_t)gss_self_tid();                             /* owner is the waiter itself: reported as a loop, nobody is signalled */
    gss_follow_owners("test self", (uintptr_t)umutex_word, GSS_UMTX_OP_MUTEX_LOCK, module_pc, false, emit);
    assert(strstr(emitted, "lock loop") && !strstr(emitted, "no registers"));
    emitted[0] = 0;
    umutex_word[0] = 0x7ffffff0u;                                          /* a tid that does not exist: no registers, no crash */
    gss_follow_owners("test gone", (uintptr_t)umutex_word, GSS_UMTX_OP_MUTEX_LOCK, module_pc, false, emit);
    assert(strstr(emitted, "no registers"));
    /* a thread that holds nothing is sampled only when named: the other threads never see the signal (a stray pending one would be ignored by tid) */
    assert(gss_sample_tid(owner, &r, 500) && r.rip && r.nwords > 0);
    assert(!gss_sample_tid(0, &r, 50));

    pthread_mutex_unlock(&gate);
    pthread_join(t, NULL);
    assert(atomic_load(&entered) == 2);
    puts("STALL_SAMPLE PASS");
    return 0;
}
