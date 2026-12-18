/* Every thread the compositor executable creates (the compositor's own readers, flip and render waiters, sysevent, audio, the capture and watchdog threads,
 * wlroots, libwayland, the embedded libraries and gpud) registers with gpud's stall registry (vtest.c): the fatal-signal handler (safety.c) and the stall
 * sampler then see what every one of them waits on.  The link wraps pthread_create (-Wl,--wrap=pthread_create rewrites only references inside this
 * executable; the Mesa shared objects start theirs through ps5wl_thread_create, which registers its pool threads itself; threads the SDK starts inside its own
 * libraries are not covered).  The thread's entry function is recorded: the fatal line resolves it to module+offset. */
#include <pthread.h>
#include <stdlib.h>

extern int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg);
extern void gpud_thread_register_entry(const char *name, void *entry) __attribute__((weak));
extern void gpud_thread_unregister(void) __attribute__((weak));

struct registered_start {
    void *(*start)(void *);
    void *arg;
};
extern void ps5wl_census_thread_exit(void) __attribute__((weak));

static void *registered_main(void *p)
{
    const struct registered_start s = *(const struct registered_start *)p;
    free(p);
    if (gpud_thread_register_entry) gpud_thread_register_entry("thread", (void *)s.start);
    void *result = s.start(s.arg);
    if (gpud_thread_unregister) gpud_thread_unregister();
    if (ps5wl_census_thread_exit) ps5wl_census_thread_exit();   /* the ledger slot of this thread (common/census): freed, or kept as a dead row */
    return result;
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg)
{
    struct registered_start *s = malloc(sizeof(*s));
    if (!s) return __real_pthread_create(thread, attr, start, arg);
    s->start = start;
    s->arg = arg;
    const int rc = __real_pthread_create(thread, attr, registered_main, s);
    if (rc) free(s);
    return rc;
}
