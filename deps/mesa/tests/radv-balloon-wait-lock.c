/* SPDX-License-Identifier: MIT */
/* Host model of Mesa 0136 + vrend 0172: one client's wait for the guest's balloon does not hold gpud's renderer lock, so the other clients (and, through them, the guest's
 * control queue) keep making progress, while the waiting client keeps the whole of RADV's wait (the same loop from radv_ps5_placement.h, the same bounds, the same demand).
 *
 * Real: the wait loop (radv_ps5_balloon_wait_for with its pause/resume), gpud's fair lock (gpu-server/vtest/gpud_fair_lock.h) and the decision logic of the release
 * (gpu-server/vtest/gpud_renderer_wait.h, what vtest.c's exported hooks call).  Modelled: vrend's virgl_renderer_wait_begin/_end (the lock released when the path armed it,
 * kept when not: virgl_blocking_release) and the balloon (it inflates after a delay).  Threads and the clock are real.
 *
 * Scenarios (A waits for a balloon that serves it after 1.5 s; B and C each take the lock, work 0.5 ms, give it back, in a loop):
 *  1. release: B and C complete hundreds of sections during A's wait; A is served, holds the lock again afterwards (no two threads in the lock at once), and recorded one demand;
 *  2. no release (the old behaviour, pause = NULL): B and C complete none until A is done;
 *  3. refused (the path did not arm the release): as 2, counted as refused;
 *  4. A does not hold the lock (a Venus ring thread, or a draw span let it go): nothing is released, and a thread that holds the lock keeps it through A's wait;
 *  5. A's wait gives up (the guest is not inflating): the lock is back with A before it sees the verdict, and B and C ran meanwhile.
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -pthread -fsanitize=address,undefined -I <mesa>/src/amd/vulkan/winsys/ps5 -I gpu-server/vtest -o radv-balloon-wait-lock deps/mesa/tests/radv-balloon-wait-lock.c */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "radv_ps5_placement.h"
#include "gpud_renderer_wait.h"

static uint64_t now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static struct gpud_fair_lock lock = GPUD_FAIR_LOCK_INIT;
static atomic_int inside;                     /* threads inside the lock: must never exceed 1 */
static atomic_bool stop;
static atomic_uint sections;
static struct gpud_renderer_wait_stats stats;
static _Thread_local bool armed;              /* virgl_unlock_armed */

static void enter(void)
{
   gpud_fair_lock(&lock);
   assert(atomic_fetch_add(&inside, 1) == 0);
}
static void leave(void)
{
   assert(atomic_fetch_sub(&inside, 1) == 1);
   gpud_fair_unlock(&lock);
}

/* vrend's virgl_renderer_wait_begin / _end over the embedder's hooks: release only on an armed path (virgl_blocking_release), reacquire is the lock again */
static bool model_vrend_begin(void)
{
   if (!armed)
      return false;
   assert(atomic_fetch_sub(&inside, 1) == 1);
   gpud_fair_unlock(&lock);
   return true;
}
static void model_vrend_end(void)
{
   gpud_fair_lock(&lock);
   assert(atomic_fetch_add(&inside, 1) == 0);
}

/* the balloon: it can lend after `serve_ms` (or never: serve_ms < 0, with the core's target 0) */
struct a_ctx {
   uint64_t t0;
   int64_t serve_ms;
   unsigned demands;
   bool use_pause;
   bool paused_seen;
   uint64_t paused_at, resumed_at;
};
static bool a_query(void *c, uint64_t *held, uint64_t *target)
{
   struct a_ctx *a = c;
   const bool served = a->serve_ms >= 0 && now_ms() - a->t0 >= (uint64_t)a->serve_ms;
   *held = served ? 64u << 20 : 0;
   *target = a->serve_ms >= 0 ? 128u << 20 : 0;
   return true;
}
static bool a_runs(void *c, uint64_t *s) { (void)c; *s = 0; return false; }
static uint64_t a_lent(void *c) { (void)c; return 0; }
static uint64_t a_now(void *c) { (void)c; return now_ms(); }
static void a_sleep(void *c, unsigned us) { (void)c; usleep(us); }
static void a_demand(void *c, uint64_t bytes) { (void)bytes; ((struct a_ctx *)c)->demands++; }
static void a_note(void *c, bool gave_up, uint64_t w, uint64_t h, uint64_t t, uint64_t l) { (void)c; (void)gave_up; (void)w; (void)h; (void)t; (void)l; }
static void a_settle(void *c, uint64_t bytes) { (void)c; (void)bytes; }
static void *a_pause(void *c)
{
   struct a_ctx *a = c;
   if (gpud_renderer_wait_begin(&lock, model_vrend_begin, &stats) != GPUD_WAIT_RELEASED)
      return NULL;
   a->paused_seen = true;
   a->paused_at = now_ms();
   return a;
}
static void a_resume(void *c, void *token)
{
   struct a_ctx *a = c;
   if (!token)   /* nothing was released: nothing to take back (radv_ps5_wait_resume) */
      return;
   assert(token == a);
   gpud_renderer_wait_end(model_vrend_end);
   a->resumed_at = now_ms();
}

struct outcome {
   bool served;
   uint64_t waited_ms;
   unsigned sections_during;
   unsigned demands;
   bool paused;
};

static void *client(void *arg)
{
   (void)arg;
   while (!atomic_load(&stop)) {
      enter();
      usleep(500);
      leave();
      atomic_fetch_add(&sections, 1);
      usleep(200);
   }
   return NULL;
}

struct holder_ctx { atomic_bool release; atomic_bool holding; };
static void *holder(void *arg)
{
   struct holder_ctx *h = arg;
   enter();
   atomic_store(&h->holding, true);
   while (!atomic_load(&h->release))
      usleep(1000);
   leave();
   return NULL;
}

/* A: takes the lock (or not), runs the real wait loop */
static struct outcome run_a(bool hold, bool arm, bool pause, int64_t serve_ms, bool with_holder)
{
   struct holder_ctx hc = {0};
   pthread_t h = 0;
   pthread_t b, c;
   stop = false;
   sections = 0;
   memset(&stats, 0, sizeof(stats));
   assert(!(hold && with_holder));
   if (with_holder) {
      assert(!pthread_create(&h, NULL, holder, &hc));
      while (!atomic_load(&hc.holding)) usleep(100);
   }
   assert(!pthread_create(&b, NULL, client, NULL) && !pthread_create(&c, NULL, client, NULL));
   usleep(20000);
   armed = arm;
   struct a_ctx a = {.serve_ms = serve_ms, .use_pause = pause};
   if (hold) enter();
   a.t0 = now_ms();
   const unsigned s0 = atomic_load(&sections);
   const struct radv_ps5_balloon_wait_ops ops = {.ctx = &a, .query = a_query, .runs = a_runs, .lent = a_lent, .now_ms = a_now, .sleep_us = a_sleep, .demand = a_demand,
                                                 .settle = a_settle, .note = a_note, .pause = pause ? a_pause : NULL, .resume = pause ? a_resume : NULL};
   const bool served = radv_ps5_balloon_wait_for(&ops, 16u << 20, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   const uint64_t t1 = now_ms();
   const unsigned during = atomic_load(&sections) - s0;
   if (hold) {
      /* the lock is back with A: nobody else is inside */
      pthread_t owner;
      uint64_t since;
      unsigned waiting;
      assert(gpud_fair_owner(&lock, &owner, &since, &waiting) && pthread_equal(owner, pthread_self()));
      assert(atomic_load(&inside) == 1);
      leave();
   }
   if (with_holder) {
      pthread_t owner;
      uint64_t since;
      unsigned waiting;
      assert(gpud_fair_owner(&lock, &owner, &since, &waiting) && pthread_equal(owner, h));   /* A's wait did not take the other thread's lock away */
      atomic_store(&hc.release, true);
      pthread_join(h, NULL);
   }
   atomic_store(&stop, true);
   pthread_join(b, NULL);
   pthread_join(c, NULL);
   assert(atomic_load(&inside) == 0);
   return (struct outcome){.served = served, .waited_ms = t1 - a.t0, .sections_during = during, .demands = a.demands, .paused = a.paused_seen};
}

int main(void)
{
   /* 1: released */
   struct outcome o = run_a(true, true, true, 1500, false);
   printf("1 release:  A served=%d after %llu ms; B and C completed %u sections meanwhile; demands=%u; released=%u\n", o.served, (unsigned long long)o.waited_ms,
          o.sections_during, o.demands, atomic_load(&stats.released));
   assert(o.served && o.paused && o.demands == 1);
   assert(o.waited_ms >= 1400 && o.waited_ms < 1900);                                  /* A's wait is the whole wait, not cut short */
   assert(o.sections_during > 400);
   assert(atomic_load(&stats.released) == 1 && atomic_load(&stats.refused) == 0);

   /* 2: the old behaviour */
   o = run_a(true, true, false, 1500, false);
   printf("2 held:     A served=%d after %llu ms; B and C completed %u sections meanwhile\n", o.served, (unsigned long long)o.waited_ms, o.sections_during);
   assert(o.served && o.sections_during == 0);

   /* 3: the path did not arm the release */
   o = run_a(true, false, true, 1500, false);
   printf("3 refused:  A served=%d after %llu ms; B and C completed %u sections meanwhile; refused=%u\n", o.served, (unsigned long long)o.waited_ms, o.sections_during,
          atomic_load(&stats.refused));
   assert(o.served && o.sections_during == 0 && !o.paused && atomic_load(&stats.refused) == 1 && atomic_load(&stats.released) == 0);

   /* 4: A does not hold the lock; another thread does and keeps it */
   o = run_a(false, true, true, 400, true);
   printf("4 unheld:   A served=%d after %llu ms; unheld=%u released=%u\n", o.served, (unsigned long long)o.waited_ms, atomic_load(&stats.unheld), atomic_load(&stats.released));
   assert(o.served && !o.paused && atomic_load(&stats.unheld) == 1 && atomic_load(&stats.released) == 0);

   /* 5: the wait gives up: the lock is back with A before the verdict, and B and C ran during the wait */
   o = run_a(true, true, true, -1, false);
   printf("5 give up:  A served=%d after %llu ms; B and C completed %u sections meanwhile; demands=%u\n", o.served, (unsigned long long)o.waited_ms, o.sections_during, o.demands);
   assert(!o.served && o.paused && o.demands == 1 && o.sections_during > 100);
   assert(o.waited_ms >= RADV_PS5_BALLOON_WAIT_ASK_MS - 10 && o.waited_ms < RADV_PS5_BALLOON_WAIT_ASK_MS + 200);

   puts("radv-balloon-wait-lock: ok");
   return 0;
}
