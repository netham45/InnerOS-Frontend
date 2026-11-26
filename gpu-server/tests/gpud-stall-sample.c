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

__attribute__((noinline)) void blocked_here_in_the_lock(void)
{
    atomic_store(&entered, 1);
    pthread_mutex_lock(&gate);          /* held by main: blocks until the test ends */
    pthread_mutex_unlock(&gate);
}
__attribute__((noinline)) void request_handler_calls_it(void) { blocked_here_in_the_lock(); atomic_store(&entered, 2); }
static void *worker(void *unused) { (void)unused; request_handler_calls_it(); return NULL; }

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
    pthread_mutex_unlock(&gate);
    pthread_join(t, NULL);
    assert(atomic_load(&entered) == 2);
    puts("STALL_SAMPLE PASS");
    return 0;
}
