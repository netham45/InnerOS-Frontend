/* SPDX-License-Identifier: MIT */
/* Host model of Mesa 0144: a wait of RADV on a sync (vkWaitSemaphores, vkWaitForFences under Zink) that lasts does not hold gpud's renderer lock, so the other clients (KWin
 * among them) keep drawing, and a signal that is submitted under the renderer lock can be submitted while the thread that waits for it is waiting.
 *
 * Real: radv_ps5_sync_wait_many and radv_ps5_sync_ready, cut out of the patched winsys/ps5/radv_ps5_sync.c by radv-sync-wait-lock.py and compiled here (EXTRACT), the pause
 * logic of radv_ps5_wait_pause.h, gpud's fair lock (gpu-server/vtest/gpud_fair_lock.h) and the decision logic of the release (gpu-server/vtest/gpud_renderer_wait.h, what
 * vtest.c's exported hooks call).  Modelled: the queue (the sync lock, its condition, the GPU's sequence), vrend's virgl_renderer_wait_begin/_end (the lock released when the path
 * armed it, kept when not) and the Vulkan runtime types.  Threads and the clock are real.
 *
 * A holds the renderer lock and waits; B and C take the lock, work 0.5 ms and give it back in a loop; S is the thread that submits the signal A waits for, and takes the
 * renderer lock first (the submitter is another vrend GL context, or the zink submit thread's caller):
 *  1. signal: A waits for a signal that S submits at 1200 ms, under the renderer lock.  Released: A's wait ends when S submits, B and C complete sections meanwhile, A holds the
 *     lock again afterwards.  Held (the old behaviour): S cannot take the lock, A times out (the deadlock);
 *  2. gpu: A waits for a submitted signal the GPU reaches at 1200 ms: released as 1;
 *  3. short: a wait of 5 ms never lets the lock go;
 *  4. refused: the path did not arm the release: A keeps the lock, B and C stand still, the wait still completes (a GPU wait) and is counted as refused;
 *  5. unheld: A does not hold the lock: nothing is released;
 *  6. timeout: the wait times out at 300 ms with the lock back with A;
 *  7. no RADV lock is held when the lock is let go or taken back (the hooks try the sync lock).
 * radv-sync-wait-lock.py builds this against the real sources and kills its mutants. */
#define _GNU_SOURCE
#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

#include "gpud_renderer_wait.h"
#include "radv_ps5_wait_pause.h"

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
typedef int VkResult;
enum { VK_SUCCESS = 0, VK_TIMEOUT = 2, VK_ERROR_DEVICE_LOST = -4 };
enum vk_sync_wait_flags { VK_SYNC_WAIT_COMPLETE = 0, VK_SYNC_WAIT_PENDING = 1, VK_SYNC_WAIT_ANY = 2 };
struct vk_device { int unused; };
struct vk_sync { int unused; };
struct vk_sync_wait { struct vk_sync *sync; uint64_t wait_value; };
struct radv_ps5_queue {
   mtx_t sync_lock;
   cnd_t sync_cond;
   atomic_uint_fast64_t completed;
};
struct radv_ps5_sync {
   struct vk_sync base;
   bool pending;
   uint64_t seq;
   int imported_fd;
};

static struct radv_ps5_queue the_queue;
static atomic_uint reaps;
static struct gpud_fair_lock lock = GPUD_FAIR_LOCK_INIT;
static atomic_int inside;              /* threads inside the renderer lock: never more than 1 */
static atomic_bool stop;
static atomic_uint sections;
static struct gpud_renderer_wait_stats stats;
static _Thread_local bool armed;       /* virgl_unlock_armed */
static atomic_uint hooks_with_sync_lock_held;

static uint64_t os_time_get_nano(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_REALTIME, &ts);   /* cnd_timedwait takes a wall-clock time, as Mesa's os_time_get_nano() is used with it */
   return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
static uint64_t now_ms(void) { return os_time_get_nano() / 1000000u; }
static void radv_ps5_sleep_us(unsigned us) { usleep(us); }
static struct radv_ps5_queue *radv_ps5_queue_get(void) { return &the_queue; }
static uint64_t radv_ps5_queue_poll(struct radv_ps5_queue *q) { return atomic_load(&q->completed); }
static void radv_ps5_queue_reap_bos(struct radv_ps5_queue *q) { (void)q; atomic_fetch_add(&reaps, 1); }
/* the GPU: polls the sequence until it is there or the time is up */
static bool radv_ps5_queue_wait_seq(struct radv_ps5_queue *q, uint64_t seq, uint64_t abs_timeout_ns)
{
   for (;;) {
      if (atomic_load(&q->completed) >= seq)
         return true;
      if (os_time_get_nano() >= abs_timeout_ns)
         return false;
      usleep(500);
   }
}
/* Mesa 0145: a wait for any of several submissions asks the kick thread for its suspend point once (a wait for one asks inside the real radv_ps5_queue_wait_seq, modelled here without it) */
static atomic_uint kick_hints;
static void radv_ps5_kick_urgent_hint(void) { atomic_fetch_add(&kick_hints, 1); }
static struct radv_ps5_sync *radv_ps5_sync_of(struct vk_sync *s) { return container_of(s, struct radv_ps5_sync, base); }
#define radv_ps5_sync(s) radv_ps5_sync_of(s)
static struct radv_ps5_queue *radv_ps5_sync_queue(void) { return &the_queue; }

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
#include EXTRACT

/* The hooks gpud exports (vtest.c): RADV's sync lock must not be held in either, the lock gpud takes back may be held by a thread that waits for the sync lock. */
static void check_no_sync_lock(void)
{
   if (mtx_trylock(&the_queue.sync_lock) == thrd_success)
      mtx_unlock(&the_queue.sync_lock);
   else
      atomic_fetch_add(&hooks_with_sync_lock_held, 1);
}
static char wait_token;
void *ps5wl_gpud_renderer_wait_begin(void)
{
   check_no_sync_lock();
   return gpud_renderer_wait_begin(&lock, model_vrend_begin, &stats) == GPUD_WAIT_RELEASED ? &wait_token : NULL;
}
void ps5wl_gpud_renderer_wait_end(void *token)
{
   check_no_sync_lock();
   if (token)
      gpud_renderer_wait_end(model_vrend_end);
}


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

/* S: after `at_ms`, takes the renderer lock and submits the signal (sync A waits on becomes pending) */
struct submitter { int64_t at_ms; struct radv_ps5_sync *sync; uint64_t t0; atomic_bool done; atomic_bool started; };
static void *submitter_thread(void *arg)
{
   struct submitter *s = arg;
   while (now_ms() - s->t0 < (uint64_t)s->at_ms)
      usleep(1000);
   atomic_store(&s->started, true);
   enter();
   mtx_lock(&the_queue.sync_lock);
   s->sync->pending = true;
   s->sync->seq = 0;
   cnd_broadcast(&the_queue.sync_cond);
   mtx_unlock(&the_queue.sync_lock);
   leave();
   atomic_store(&s->done, true);
   return NULL;
}

/* the GPU reaches sequence 1 at `at_ms` */
struct gpu { int64_t at_ms; uint64_t t0; };
static void *gpu_thread(void *arg)
{
   struct gpu *g = arg;
   while (now_ms() - g->t0 < (uint64_t)g->at_ms)
      usleep(1000);
   atomic_store(&the_queue.completed, 1);
   return NULL;
}

struct outcome { VkResult result; uint64_t waited_ms; unsigned sections_during; bool submitted; };

enum kind { SIGNAL, GPU };

static struct outcome run(enum kind kind, bool hold, bool arm, int64_t at_ms, uint64_t timeout_ms, bool any)
{
   pthread_t b, c, s = 0, g = 0;
   struct radv_ps5_sync sync = {.pending = kind == GPU, .seq = kind == GPU ? 1 : 0, .imported_fd = -1};
   struct vk_sync_wait wait = {.sync = &sync.base};
   struct submitter sub = {.at_ms = at_ms, .sync = &sync};
   struct gpu gpu = {.at_ms = at_ms};
   struct vk_device dev;
   stop = false;
   sections = 0;
   atomic_store(&the_queue.completed, 0);
   memset(&stats, 0, sizeof(stats));
   assert(!pthread_create(&b, NULL, client, NULL) && !pthread_create(&c, NULL, client, NULL));
   usleep(20000);
   armed = arm;
   if (hold)
      enter();
   const uint64_t t0 = now_ms();
   sub.t0 = gpu.t0 = t0;
   if (kind == SIGNAL)
      assert(!pthread_create(&s, NULL, submitter_thread, &sub));
   else
      assert(!pthread_create(&g, NULL, gpu_thread, &gpu));
   const unsigned s0 = atomic_load(&sections);
   const VkResult r = radv_ps5_sync_wait_many(&dev, 1, &wait, any ? VK_SYNC_WAIT_ANY : VK_SYNC_WAIT_COMPLETE, os_time_get_nano() + timeout_ms * 1000000u);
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
   if (kind == SIGNAL) {
      pthread_join(s, NULL);
   } else {
      pthread_join(g, NULL);
   }
   atomic_store(&stop, true);
   pthread_join(b, NULL);
   pthread_join(c, NULL);
   assert(atomic_load(&inside) == 0);
   return (struct outcome){.result = r, .waited_ms = t1 - t0, .sections_during = during, .submitted = atomic_load(&sub.done)};
}

int main(void)
{
   assert(mtx_init(&the_queue.sync_lock, mtx_plain) == thrd_success && cnd_init(&the_queue.sync_cond) == thrd_success);

   /* 1: a signal submitted under the renderer lock */
   struct outcome o = run(SIGNAL, true, true, 1200, 4000, false);
   printf("1 signal, released: result=%d after %llu ms; B and C completed %u sections; submitted=%d; released=%u\n", o.result, (unsigned long long)o.waited_ms, o.sections_during,
          o.submitted, atomic_load(&stats.released));
   assert(o.result == VK_SUCCESS && o.submitted && o.waited_ms >= 1150 && o.waited_ms < 1700);
   assert(o.sections_during > 400 && atomic_load(&stats.released) == 1 && atomic_load(&stats.refused) == 0);
   assert(atomic_load(&reaps) == 1);

   o = run(SIGNAL, true, false, 1200, 600, false);
   printf("1 signal, kept:     result=%d after %llu ms; B and C completed %u sections; submitted=%d; refused=%u\n", o.result, (unsigned long long)o.waited_ms, o.sections_during,
          o.submitted, atomic_load(&stats.refused));
   assert(o.result == VK_TIMEOUT && o.waited_ms >= 550 && o.waited_ms < 1000 && o.sections_during == 0 && atomic_load(&stats.refused) == 1);

   /* 2: the GPU finishes late */
   o = run(GPU, true, true, 1200, 4000, false);
   printf("2 gpu, released:    result=%d after %llu ms; B and C completed %u sections; released=%u\n", o.result, (unsigned long long)o.waited_ms, o.sections_during,
          atomic_load(&stats.released));
   assert(o.result == VK_SUCCESS && o.waited_ms >= 1150 && o.waited_ms < 1700 && o.sections_during > 400 && atomic_load(&stats.released) == 1);

   /* 3: a short wait never lets the lock go */
   o = run(GPU, true, true, 5, 4000, false);
   printf("3 short:            result=%d after %llu ms; released=%u refused=%u\n", o.result, (unsigned long long)o.waited_ms, atomic_load(&stats.released),
          atomic_load(&stats.refused));
   assert(o.result == VK_SUCCESS && o.waited_ms < 18 && atomic_load(&stats.released) == 0 && atomic_load(&stats.refused) == 0 && atomic_load(&stats.unheld) == 0);

   /* 4: the path did not arm the release: the wait goes on under the lock and completes */
   o = run(GPU, true, false, 600, 4000, false);
   printf("4 refused:          result=%d after %llu ms; B and C completed %u sections; refused=%u\n", o.result, (unsigned long long)o.waited_ms, o.sections_during,
          atomic_load(&stats.refused));
   assert(o.result == VK_SUCCESS && o.sections_during == 0 && atomic_load(&stats.refused) == 1 && atomic_load(&stats.released) == 0);

   /* 5: A does not hold the lock: nothing to let go */
   o = run(GPU, false, true, 400, 4000, false);
   printf("5 unheld:           result=%d after %llu ms; unheld=%u released=%u\n", o.result, (unsigned long long)o.waited_ms, atomic_load(&stats.unheld),
          atomic_load(&stats.released));
   assert(o.result == VK_SUCCESS && atomic_load(&stats.unheld) == 1 && atomic_load(&stats.released) == 0);

   /* 6: a timeout: the lock is back with A when the wait returns */
   o = run(SIGNAL, true, true, 900, 300, false);
   printf("6 timeout:          result=%d after %llu ms; B and C completed %u sections\n", o.result, (unsigned long long)o.waited_ms, o.sections_during);
   assert(o.result == VK_TIMEOUT && o.waited_ms >= 290 && o.waited_ms < 450 && o.sections_during > 100);

   /* 7: any-wait on a submitted signal that the GPU reaches late (the polling branch) */
   o = run(GPU, true, true, 600, 4000, true);
   printf("7 any:              result=%d after %llu ms; B and C completed %u sections\n", o.result, (unsigned long long)o.waited_ms, o.sections_during);
   assert(o.result == VK_SUCCESS && o.sections_during > 100);
   printf("7 any: the any-wait asked the kick thread for its suspend point %u time(s) in the whole run (the waits for one ask inside radv_ps5_queue_wait_seq, modelled here without it)\n", atomic_load(&kick_hints));
   assert(atomic_load(&kick_hints) == 1);   /* once for the any-wait, none for the others: radv_ps5_queue_wait_seq asks for a wait for one */

   /* the hooks ran with no lock of RADV's held */
   assert(atomic_load(&hooks_with_sync_lock_held) == 0);
   puts("radv-sync-wait-lock: ok");
   return 0;
}
