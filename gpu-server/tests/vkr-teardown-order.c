/* Model of the vkr context teardown order (gpu-server/core/patches/0159): a ring monitor thread wakes every period and locks ctx->ring_mutex to walk ctx->rings.
 * The unpatched vkr_context_destroy freed the rings and destroyed ring_mutex and only then stopped the monitor (old order); under libthr the destroyed mutex is
 * freed memory, and a lock that was already inside it wrote the locker's thread id into whatever the heap put there next (crash 2 of the pf167 SotTR run:
 * insert_waitcnt faulted on a tree node whose child pointer was 0x18e76 = the kernel thread id of that context's ring monitor, 5 ms after its teardown began).
 * The patched order stops the monitor first.  ThreadSanitizer reports the old order (lock of a destroyed mutex, read of freed rings) and is silent on the new one:
 *   cc -std=gnu11 -g -O1 -fsanitize=thread -pthread -o vkr-teardown-order gpu-server/tests/vkr-teardown-order.c
 *   setarch -R ./vkr-teardown-order new      exit 0, no report
 *   setarch -R ./vkr-teardown-order old      TSan report(s), exit 66 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct ring {
    struct ring *next;
    atomic_uint status;
};
struct ctx {
    pthread_mutex_t ring_mutex;
    struct ring *rings;
    pthread_mutex_t monitor_mutex;
    pthread_cond_t monitor_cond;
    atomic_bool started;
    pthread_t monitor;
};

static void *monitor_main(void *arg)
{
    struct ctx *ctx = arg;
    while (atomic_load(&ctx->started)) {
        pthread_mutex_lock(&ctx->ring_mutex);
        for (struct ring *r = ctx->rings; r; r = r->next)
            atomic_fetch_or(&r->status, 4u);
        pthread_mutex_unlock(&ctx->ring_mutex);
        pthread_mutex_lock(&ctx->monitor_mutex);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 50000;
        if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
        pthread_cond_timedwait(&ctx->monitor_cond, &ctx->monitor_mutex, &until);
        pthread_mutex_unlock(&ctx->monitor_mutex);
    }
    return NULL;
}
static void monitor_fini(struct ctx *ctx)
{
    pthread_mutex_lock(&ctx->monitor_mutex);
    atomic_store(&ctx->started, false);
    pthread_cond_signal(&ctx->monitor_cond);
    pthread_mutex_unlock(&ctx->monitor_mutex);
    pthread_join(ctx->monitor, NULL);
    pthread_cond_destroy(&ctx->monitor_cond);
    pthread_mutex_destroy(&ctx->monitor_mutex);
}
static void rings_fini(struct ctx *ctx)
{
    pthread_mutex_lock(&ctx->ring_mutex);
    while (ctx->rings) {
        struct ring *r = ctx->rings;
        ctx->rings = r->next;
        free(r);
    }
    pthread_mutex_unlock(&ctx->ring_mutex);
}

static void context_cycle(bool patched)
{
    struct ctx *ctx = calloc(1, sizeof(*ctx));
    pthread_mutex_init(&ctx->ring_mutex, NULL);
    pthread_mutex_init(&ctx->monitor_mutex, NULL);
    pthread_cond_init(&ctx->monitor_cond, NULL);
    for (int i = 0; i < 3; i++) {
        struct ring *r = calloc(1, sizeof(*r));
        r->next = ctx->rings;
        ctx->rings = r;
    }
    atomic_store(&ctx->started, true);
    pthread_create(&ctx->monitor, NULL, monitor_main, ctx);
    usleep(200);
    if (patched) {                      /* 0159: the monitor ends before a ring is freed and before ring_mutex is destroyed */
        monitor_fini(ctx);
        rings_fini(ctx);
        pthread_mutex_destroy(&ctx->ring_mutex);
    } else {                            /* upstream: rings freed and ring_mutex destroyed, then (after the wait ring, ...) the monitor stops */
        rings_fini(ctx);
        pthread_mutex_destroy(&ctx->ring_mutex);
        usleep(150);
        monitor_fini(ctx);
    }
    free(ctx);
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "old") && strcmp(argv[1], "new"))) {
        fprintf(stderr, "usage: %s old|new\n", argv[0]);
        return 2;
    }
    const bool patched = !strcmp(argv[1], "new");
    for (int i = 0; i < 300; i++) context_cycle(patched);
    printf("TEARDOWN_ORDER %s done\n", argv[1]);
    return 0;
}
