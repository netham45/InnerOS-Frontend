/* Full life cycles of real Venus contexts on a real native Vulkan driver, in bursts, for LeakSanitizer and ThreadSanitizer: the guest's command stream (the Venus driver's
 * own generated encoders, tests/venus-wire.c) creates an instance, a device with a queue, a command pool and command buffers, a buffer with bound memory, a descriptor set layout, pool and
 * set, a shader module, a pipeline layout and a compute pipeline and a fence, records a dispatch, submits it and waits idle; then it either destroys everything (odd contexts) or leaves
 * every object to vkr_context_destroy (even contexts: the guest process that is killed).  N threads do this together and destroy their contexts at one barrier, the console's bursts.
 *
 * Needs the Venus driver's protocol headers (meson option venus_driver_dir: a Mesa source tree) and a Vulkan ICD (lavapipe: VK_ICD_FILENAMES=.../lvp_icd.json); exits 77 (skipped)
 * when the loader or the ICD cannot be used.  Prints the resident-set growth over the rounds after the first third (the per-context cost of a context that is destroyed).
 *   ASAN_OPTIONS=detect_leaks=1 LSAN_OPTIONS=suppressions=tests/venus-context-lifecycle.lsan venus-context-lifecycle-test [contexts rounds] */
#define _GNU_SOURCE
#include "venus-wire.h"
#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_queue.h"
#include "vkr_ring.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void retire(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id) { (void)ctx_id; (void)ring_idx; (void)fence_id; }

struct shared {
    pthread_barrier_t ready, go, done;
    unsigned rounds;
    atomic_uint skipped, failed, destroyed;
};
struct job {
    struct shared *shared;
    uint32_t ctx_id;
    bool abandon;
};

static long rss_pages(void)
{
    long total = 0, resident = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    if (fscanf(f, "%ld %ld", &total, &resident) != 2) resident = 0;
    fclose(f);
    return resident;
}

static bool submit(struct vkr_context *ctx, struct wire *w, const char *step, uint32_t ctx_id)
{
    const bool ok = vkr_context_submit_cmd(ctx, w->p, w->n);
    wire_reset(w);
    if (!ok || vkr_context_get_fatal(ctx)) {
        fprintf(stderr, "venus-context-lifecycle: ctx %u: step %s failed\n", ctx_id, step);
        return false;
    }
    return true;
}

static bool has(struct vkr_context *ctx, uint64_t id) { return vkr_context_get_object(ctx, id) != NULL; }

static void *burst_thread(void *arg)
{
    struct job *job = arg;
    struct wire w = { 0 };
    struct wire_ids ids;
    wire_ids_init(&ids);
    for (unsigned round = 0; round < job->shared->rounds; round++) {
        struct vkr_context *ctx = vkr_context_create(job->ctx_id, retire, 4, "test");
        bool ok = ctx != NULL;
        if (!ctx) atomic_fetch_add(&job->shared->skipped, 1);
        if (ok) {
            wire_setup(&w, &ids);
            ok = submit(ctx, &w, "setup", job->ctx_id) && has(ctx, ids.instance) && has(ctx, ids.device) && has(ctx, ids.queue);
            if (!ok) {
                atomic_fetch_add(&job->shared->skipped, 1);   /* no ICD (or none this renderer can use): nothing to test here */
            } else {
                wire_objects(&w, &ids);
                ok = submit(ctx, &w, "objects", job->ctx_id) && has(ctx, ids.pipeline) && has(ctx, ids.memory) && has(ctx, ids.dset);
                if (ok) {
                    wire_record_submit(&w, &ids);
                    ok = submit(ctx, &w, "record+submit", job->ctx_id);
                }
                if (ok && !job->abandon) {
                    wire_teardown(&w, &ids);
                    ok = submit(ctx, &w, "teardown", job->ctx_id);
                }
                if (!ok) atomic_fetch_add(&job->shared->failed, 1);
            }
        }
        pthread_barrier_wait(&job->shared->ready);
        pthread_barrier_wait(&job->shared->go);          /* every context destroyed at once */
        if (ctx) {
            vkr_context_destroy(ctx);
            atomic_fetch_add(&job->shared->destroyed, 1);
        }
        pthread_barrier_wait(&job->shared->done);        /* every context destroyed: the main thread samples the resident set */
    }
    wire_free(&w);
    return NULL;
}

/* the main thread samples the resident set after each round's destroys: the growth over the later rounds is what a destroyed context leaves */
int main(int argc, char **argv)
{
    const unsigned contexts = argc > 1 ? (unsigned)atoi(argv[1]) : 8;
    const unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 6;
    assert(contexts >= 2 && contexts <= 64 && rounds);
    struct shared shared = { .rounds = rounds };
    pthread_barrier_init(&shared.ready, NULL, contexts + 1);
    pthread_barrier_init(&shared.go, NULL, contexts + 1);
    pthread_barrier_init(&shared.done, NULL, contexts + 1);
    pthread_t threads[64];
    struct job jobs[64];
    for (unsigned i = 0; i < contexts; i++) {
        jobs[i] = (struct job){ &shared, 200 + i, (i & 1u) == 0 };
        assert(pthread_create(&threads[i], NULL, burst_thread, &jobs[i]) == 0);
    }
    long rss_mark = 0, rss_end = 0;
    const unsigned mark_round = rounds / 3;
    for (unsigned round = 0; round < rounds; round++) {
        pthread_barrier_wait(&shared.ready);             /* every context built and used */
        pthread_barrier_wait(&shared.go);
        pthread_barrier_wait(&shared.done);
        if (round == mark_round) rss_mark = rss_pages();
        rss_end = rss_pages();
    }
    for (unsigned i = 0; i < contexts; i++) pthread_join(threads[i], NULL);
    if (atomic_load(&shared.skipped)) {
        puts("venus-context-lifecycle: SKIP (libvulkan or an ICD could not be used)");
        return 77;
    }
    if (atomic_load(&shared.failed)) {
        fprintf(stderr, "venus-context-lifecycle: %u context(s) failed a step\n", atomic_load(&shared.failed));
        return 1;
    }
    assert(atomic_load(&shared.destroyed) == contexts * rounds);
    const unsigned counted = contexts * (rounds - mark_round - 1);
    printf("venus-context-lifecycle: %u rounds of %u contexts (%u abandoned) passed; resident set %+ld pages over the last %u contexts = %+ld KiB per context\n",
           rounds, contexts, (contexts + 1) / 2, rss_end - rss_mark, counted,
           counted ? (rss_end - rss_mark) * (sysconf(_SC_PAGESIZE) / 1024) / (long)counted : 0L);
    return 0;
}
