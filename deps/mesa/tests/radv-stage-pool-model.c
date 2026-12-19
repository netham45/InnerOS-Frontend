/* SPDX-License-Identifier: MIT */
/* Host test of the RADV stage pool (Mesa patch 0130: src/amd/vulkan/radv_ps5_stage_pool.c, the real file, included here) with real threads.
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I <mesa>/src/amd/vulkan -I <mesa>/src -o radv-stage-pool-model deps/mesa/tests/radv-stage-pool-model.c -lpthread
 *   (and again with -fsanitize=thread)
 * What it pins down: every unit runs exactly once and the call returns only when all have returned (results visible to the caller); a caller never waits for a helper that has not
 * started a unit (the only worker is stuck in another job's long unit and the next job still completes at once); the cap and the worker limit keep the work inline; helpers really take
 * units (wall time well under the serial sum); nested calls; the counters add up; and a storm of concurrent callers with a changing cap. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "radv_ps5_stage_pool.c"

static unsigned long long
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (unsigned long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
sleep_ms(unsigned ms)
{
   struct timespec req = {ms / 1000, (long)(ms % 1000) * 1000000L};
   nanosleep(&req, NULL);
}

/* ---- units that record who ran what ---- */
struct rec {
   atomic_uint runs[64];
   unsigned sleep_ms[64];
   atomic_ullong sum;
   thrd_t first_thread;
};

static void
unit_record(void *ctx, unsigned i)
{
   struct rec *r = ctx;
   atomic_fetch_add(&r->runs[i], 1);
   if (r->sleep_ms[i])
      sleep_ms(r->sleep_ms[i]);
   atomic_fetch_add(&r->sum, i + 1);
}

static void
check_once(struct rec *r, unsigned n)
{
   unsigned long long want = 0;
   for (unsigned i = 0; i < n; i++) {
      assert(atomic_load(&r->runs[i]) == 1);
      want += i + 1;
   }
   assert(atomic_load(&r->sum) == want);
   for (unsigned i = n; i < 64; i++)
      assert(atomic_load(&r->runs[i]) == 0);
}

static void
test_exactly_once(void)
{
   radv_ps5_par_configure(3, 64);
   for (unsigned n = 0; n <= 20; n++) {
      struct rec r;
      memset(&r, 0, sizeof(r));
      radv_ps5_par_for(n, unit_record, &r);
      check_once(&r, n);
   }
}

static void
test_helpers_take_units(void)
{
   struct radv_ps5_par_stats before, after;

   radv_ps5_par_configure(3, 64);
   struct rec r;
   memset(&r, 0, sizeof(r));
   for (unsigned i = 0; i < 4; i++)
      r.sleep_ms[i] = 100;
   radv_ps5_par_stats_get(&before);
   const unsigned long long t0 = now_ms();
   radv_ps5_par_for(4, unit_record, &r);
   const unsigned long long wall = now_ms() - t0;
   radv_ps5_par_stats_get(&after);
   check_once(&r, 4);
   /* four 100 ms units on a caller and up to three helpers: far under the 400 ms serial time */
   assert(wall < 250);
   assert(after.helper_units - before.helper_units >= 1);
   assert(after.jobs - before.jobs == 1);
   assert((after.helper_units - before.helper_units) + (after.inline_units - before.inline_units) == 4);
   assert(after.workers >= 1 && after.workers <= 3);

   /* the helpers are idle now: a second job must wake them (not just find them by luck as they start) */
   memset(&r, 0, sizeof(r));
   for (unsigned i = 0; i < 4; i++)
      r.sleep_ms[i] = 100;
   radv_ps5_par_stats_get(&before);
   const unsigned long long t1 = now_ms();
   radv_ps5_par_for(4, unit_record, &r);
   assert(now_ms() - t1 < 250);
   radv_ps5_par_stats_get(&after);
   check_once(&r, 4);
   assert(after.helper_units - before.helper_units >= 1);
}

static void
test_cap_and_workers_keep_it_inline(void)
{
   struct radv_ps5_par_stats before, after;
   struct rec r;

   /* the cap: two compile threads counted, cap 2 -> nothing offered */
   radv_ps5_par_configure(3, 2);
   radv_ps5_compile_enter();
   radv_ps5_compile_enter();
   memset(&r, 0, sizeof(r));
   radv_ps5_par_stats_get(&before);
   radv_ps5_par_for(4, unit_record, &r);
   radv_ps5_par_stats_get(&after);
   check_once(&r, 4);
   assert(after.declined - before.declined == 1);
   assert(after.helper_units == before.helper_units && after.jobs == before.jobs);
   assert(after.inline_units - before.inline_units == 4);
   /* one slot free under the cap: at most one helper per job */
   radv_ps5_compile_leave();
   radv_ps5_par_configure(3, 3);
   memset(&r, 0, sizeof(r));
   for (unsigned i = 0; i < 6; i++)
      r.sleep_ms[i] = 30;
   radv_ps5_par_for(6, unit_record, &r);
   check_once(&r, 6);
   radv_ps5_compile_leave();

   /* the counter is balanced: with nothing counted and a cap of 1, a job is offered */
   radv_ps5_par_configure(3, 1);
   memset(&r, 0, sizeof(r));
   radv_ps5_par_stats_get(&before);
   radv_ps5_par_for(2, unit_record, &r);
   radv_ps5_par_stats_get(&after);
   check_once(&r, 2);
   assert(after.jobs - before.jobs == 1 && after.declined == before.declined);

   /* no workers: inline and declined */
   radv_ps5_par_configure(0, 64);
   memset(&r, 0, sizeof(r));
   radv_ps5_par_stats_get(&before);
   radv_ps5_par_for(3, unit_record, &r);
   radv_ps5_par_stats_get(&after);
   check_once(&r, 3);
   assert(after.declined - before.declined == 1 && after.helper_units == before.helper_units);
   radv_ps5_par_configure(3, 64);
}

/* A job whose units are claimed by a helper that then gets stuck must not hold up the next job: the next caller never waits for a helper that has not started one of its units. */
struct stuck {
   atomic_bool in_long;
   atomic_bool release;
};

static void
unit_long_or_quick(void *ctx, unsigned i)
{
   struct stuck *s = ctx;
   if (i == 1) { /* the helper's unit */
      atomic_store(&s->in_long, true);
      while (!atomic_load(&s->release))
         sleep_ms(1);
   }
}

struct job_a {
   struct stuck *s;
};

static int
caller_a(void *arg)
{
   struct job_a *a = arg;
   radv_ps5_par_for(2, unit_long_or_quick, a->s);
   return 0;
}

static void
test_never_waits_for_an_unstarted_helper(void)
{
   struct stuck s;
   struct job_a a = {&s};
   thrd_t t;

   radv_ps5_par_configure(1, 64);
   atomic_init(&s.in_long, false);
   atomic_init(&s.release, false);
   /* job A: unit 0 is quick, unit 1 may be taken by the only helper, which then sticks.  If the caller of A ran unit 1 itself, A is the stuck one: either way one thread is stuck and
    * the pool has at most one helper.  Job B below must finish promptly whichever thread holds A's long unit. */
   thrd_create(&t, caller_a, &a);
   while (!atomic_load(&s.in_long))
      sleep_ms(1);
   struct rec r;
   memset(&r, 0, sizeof(r));
   const unsigned long long t0 = now_ms();
   radv_ps5_par_for(5, unit_record, &r);
   assert(now_ms() - t0 < 100);
   check_once(&r, 5);
   atomic_store(&s.release, true);
   thrd_join(t, NULL);
   radv_ps5_par_configure(3, 64);
}

/* ---- nesting ---- */
struct nest {
   struct rec inner[8];
};

static void
unit_nested(void *ctx, unsigned i)
{
   struct nest *n = ctx;
   radv_ps5_par_for(3, unit_record, &n->inner[i]);
}

static void
test_nested(void)
{
   struct nest n;
   memset(&n, 0, sizeof(n));
   radv_ps5_par_configure(3, 64);
   radv_ps5_par_for(8, unit_nested, &n);
   for (unsigned i = 0; i < 8; i++)
      check_once(&n.inner[i], 3);
}

/* ---- a storm of concurrent callers, the cap moving under them ---- */
#define STORM_THREADS 16
#define STORM_ROUNDS 3000

struct storm_job {
   atomic_uint hit[5];
};

static void
unit_hit(void *ctx, unsigned i)
{
   struct storm_job *j = ctx;
   atomic_fetch_add(&j->hit[i], 1);
}

static int
storm_main(void *arg)
{
   const unsigned seed = (unsigned)(uintptr_t)arg;
   unsigned x = seed * 2654435761u + 1;
   for (unsigned r = 0; r < STORM_ROUNDS; r++) {
      x = x * 1103515245u + 12345u;
      const unsigned n = 2 + (x >> 16) % 4;
      struct storm_job j;
      memset(&j, 0, sizeof(j));
      radv_ps5_compile_enter();
      radv_ps5_par_for(n, unit_hit, &j);
      radv_ps5_compile_leave();
      for (unsigned i = 0; i < n; i++)
         assert(atomic_load(&j.hit[i]) == 1);
      for (unsigned i = n; i < 5; i++)
         assert(atomic_load(&j.hit[i]) == 0);
      if ((x >> 8) % 97 == 0)
         radv_ps5_par_configure((x >> 12) % 5, 1 + (x >> 20) % 20);
   }
   return 0;
}

static void
test_storm(void)
{
   thrd_t t[STORM_THREADS];
   struct radv_ps5_par_stats before, after;

   radv_ps5_par_configure(4, 12);
   radv_ps5_par_stats_get(&before);
   for (unsigned i = 0; i < STORM_THREADS; i++)
      thrd_create(&t[i], storm_main, (void *)(uintptr_t)(i + 1));
   for (unsigned i = 0; i < STORM_THREADS; i++)
      thrd_join(t[i], NULL);
   radv_ps5_par_stats_get(&after);
   const unsigned long long offered_units = (after.helper_units - before.helper_units) + (after.inline_units - before.inline_units);
   assert(offered_units > 0);
   printf("storm: %llu jobs offered, %llu declined, helpers ran %llu of %llu units, %u workers\n", after.jobs - before.jobs, after.declined - before.declined,
          after.helper_units - before.helper_units, offered_units, after.workers);
   radv_ps5_par_configure(3, 64);
}

int
main(void)
{
   test_exactly_once();
   test_helpers_take_units();
   test_cap_and_workers_keep_it_inline();
   test_never_waits_for_an_unstarted_helper();
   test_nested();
   test_storm();
   printf("radv-stage-pool-model: ok\n");
   return 0;
}
