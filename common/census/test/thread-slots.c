/* Host test of the ledger's per-thread slots across a thread's end (ps5wl_census_thread_exit): a thread that ends with blocks outstanding leaves a dead row under its
 * owner and role; the next thread on the same pthread structure claims a fresh slot and starts from zero (before, it inherited the old counters and owner: a live GL
 * client's heap read as a destroyed Venus context's); a slot with nothing outstanding is freed; dead rows whose blocks are freed are recycled, so thread churn never
 * exhausts the table.
 *   cc -std=gnu11 -O1 -Wall -Wextra -Werror -pthread -I common/census -I common/ps5log -o thread-slots common/census/test/thread-slots.c common/census/ps5wl_census.c -ldl && ./thread-slots */
#define _GNU_SOURCE
#include "ps5wl_census.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static struct ps5wl_census_thread_row rows[600];

static unsigned snapshot(void) { return ps5wl_census_threads(rows, 600); }
/* the row of this thread: the live one (dead = 0) or the nth dead one */
static const struct ps5wl_census_thread_row *find(unsigned dead, unsigned nth)
{
    const uintptr_t me = (uintptr_t)pthread_self();
    const unsigned n = snapshot();
    for (unsigned i = 0; i < n; ++i)
        if ((rows[i].key & ~(uintptr_t)1) == me && rows[i].dead == dead && nth-- == 0) return &rows[i];
    return NULL;
}

struct run {
    unsigned i;
    void **kept;
    int ok;
};
static void *run_thread(void *arg)
{
    struct run *r = arg;
    const uintptr_t pcs[PS5WL_CENSUS_DEPTH] = { 0x3000, 0x4000 };
    void *p = (void *)(uintptr_t)(0x800000 + (uintptr_t)r->i * 0x1000);
    ps5wl_census_thread_set(1000 + r->i, 6);
    ps5wl_census_alloc(p, 64, pcs);
    const struct ps5wl_census_thread_row *row = find(0, 0);
    r->ok = row && row->owner == 1000 + r->i && row->alloc_n == 1 && row->live == 64 && row->peak == 64;   /* a fresh slot, nothing of the thread before it */
    *r->kept = p;
    ps5wl_census_thread_exit();
    return NULL;
}

int main(void)
{
    const uintptr_t pcs[PS5WL_CENSUS_DEPTH] = { 0x1000, 0x2000 };
    void *const a = (void *)0x100000, *const b = (void *)0x200000;

    /* one thread works for context 7 and ends with a block outstanding */
    ps5wl_census_thread_set(7, 6);
    ps5wl_census_alloc(a, 1000, pcs);
    const struct ps5wl_census_thread_row *r = find(0, 0);
    assert(r && r->owner == 7 && r->role == 6 && r->live == 1000);
    const unsigned old_slot = r->slot;
    ps5wl_census_thread_exit();
    r = find(1, 0);
    assert(r && r->slot == old_slot && r->owner == 7 && r->live == 1000);       /* a dead row keeps what the thread left */
    assert(!find(0, 0));

    /* the next thread on the same pthread structure (same pthread_self) starts from zero under its own owner */
    ps5wl_census_thread_set(8, 6);
    ps5wl_census_alloc(b, 500, pcs);
    r = find(0, 0);
    assert(r && r->slot != old_slot && r->owner == 8 && r->live == 500 && r->alloc_n == 1 && r->peak == 500);
    r = find(1, 0);
    assert(r && r->slot == old_slot && r->owner == 7 && r->live == 1000);      /* the old thread's row is untouched by the new one */

    /* a free of the dead thread's block, by anybody, releases the dead row, not the new thread's */
    ps5wl_census_free(a);
    r = find(1, 0);
    assert(r && r->live == 0);
    r = find(0, 0);
    assert(r && r->live == 500);

    /* a thread that ends with nothing outstanding leaves no row */
    ps5wl_census_free(b);
    ps5wl_census_thread_exit();
    assert(!find(0, 0));

    /* churn: 3000 threads on one structure each leave a block that is freed after it ends; the table does not fill and the rows stay few */
    for (unsigned i = 0; i < 3000; i++) {
        void *p = (void *)(uintptr_t)(0x300000 + i * 0x1000);
        ps5wl_census_thread_set(100 + (i & 7), 6);
        ps5wl_census_alloc(p, 64, pcs);
        ps5wl_census_thread_exit();
        ps5wl_census_free(p);
    }
    unsigned mine = 0;
    const unsigned n = snapshot();
    for (unsigned i = 0; i < n; ++i)
        if ((rows[i].key & ~(uintptr_t)1) == (uintptr_t)pthread_self()) mine++;
    assert(mine <= 3);
    struct ps5wl_census_totals t;
    ps5wl_census_totals(&t);
    assert(t.thread_slots_full == 0);

    /* real threads, one after another (glibc hands the next one the structure of the last): each starts from zero under its own owner, ends with a block outstanding that
     * the main thread frees later; the dead rows carry the owners, and the table never fills */
    enum { THREADS_RUN = 400 };
    static void *kept[THREADS_RUN];
    for (unsigned i = 0; i < THREADS_RUN; i++) {
        struct run r = { i, &kept[i], 0 };
        pthread_t th;
        assert(pthread_create(&th, NULL, run_thread, &r) == 0);
        pthread_join(th, NULL);
        assert(r.ok);
        if (i >= 5) {
            ps5wl_census_free(kept[i - 5]);                       /* the dead thread's block, freed by the main thread a few threads later */
        }
    }
    for (unsigned i = THREADS_RUN - 5; i < THREADS_RUN; i++) ps5wl_census_free(kept[i]);
    ps5wl_census_totals(&t);
    assert(t.thread_slots_full == 0);
    unsigned dead_rows = 0;
    const unsigned n2 = snapshot();
    for (unsigned i = 0; i < n2; ++i) dead_rows += rows[i].dead && rows[i].owner >= 1000;
    assert(dead_rows <= 8);                                       /* freed blocks leave recyclable orphans, not rows to keep */
    ps5wl_census_totals(&t);
    puts("THREAD_SLOTS PASS");
    return 0;
}
