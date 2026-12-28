/* SPDX-License-Identifier: MIT */
/* Host model of Mesa 0145: a CPU thread that blocks on a submission asks the kick thread for the suspend point that follows it at once, instead of waiting for the cadence of
 * radv_ps5_suspend.h (one timed suspend point every RADV_PS5_KICK_INTERVAL_NS = 6 ms).
 *
 * Real: radv_ps5_queue_wait_seq (cut out of the patched winsys/ps5/radv_ps5_winsys.c with its constants, WAIT_CUT), the kick thread (radv_ps5_kick_body, radv_ps5_kick_start,
 * radv_ps5_kick_urgent_hint, radv_ps5_kick_queue_idle: cut out of winsys/ps5/radv_ps5_platform.c, KICK_CUT) and radv_ps5_kick_delay_ns of the real radv_ps5_suspend.h.  The threads and the
 * clock are real.  Modelled: the console.  A submission that has been issued runs when a suspend point that began after it is made (radv_ps5_suspend_point: sceAgcSuspendPoint, 0.3 ms),
 * or a refresh (16 ms) after it was issued when none follows (PS5_Vulkan R68; deps/mesa/patches/0091's text).  The model is the premise of 0091 and 0145, not a measurement of the
 * console; the numbers that motivated it are in 0145's description (the collector log: `kickwhy` timed share, 4 ms a wait on average).
 *
 *  1. read-back: a thread submits one submission and waits for it, 60 times with 1 ms between (Zink's read-back of a texel, the ~4 ms a wait of a Half-Life 2 load).  With the hint a
 *     wait lasts the suspend point (about 0.3 ms) and not the cadence: mean under 2 ms, longest under 5 ms; the kick thread's suspend points are urgent ones;
 *  2. progress: a submission is published but handed to the console 3 ms later (the feeder is busy with an earlier one whose suspend point takes the first request): the wait asks again
 *     when the earlier one completes and the second submission's suspend point is made at once (median wait under 5 ms; with one request only it is the cadence: about 6.5 ms);
 *  3. no block: a wait with the timeout already passed and a wait on a completed submission ask for nothing;
 *  4. blocked: a wait that blocks asks (at least once);
 *  5. looks (Mesa 0225): a thread that looks every 0.25 ms and asks when it finds nothing, as gpud does for the desktop's OpenGL fences, sees a submission done after its suspend
 *     point and not after the cadence (mean under 2 ms), with one suspend point for a submission at most;
 *  6. looks at a submission the console gets 3 ms later: the same from then on;
 *  7. looks when a suspend point has followed everything ask for nothing;
 *  8. looks while a game keeps the GPU busy (a submission takes 30 ms, a new one comes every 5 ms) ask for nothing, and are answered at once again when it no longer does.
 * radv-wait-kick.py builds this against the real sources and kills its mutants. */
#define _GNU_SOURCE
#include <assert.h>
#include <inttypes.h>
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

#include "radv_ps5_suspend.h"

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define p_atomic_read(p) atomic_load(p)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define REFRESH_NS UINT64_C(16000000)
#define SP_NS UINT64_C(300000)
#define MAXSEQ 4096u

struct radv_ps5_queue {
   _Atomic uint64_t submitted_seq;
   _Atomic uint64_t completed;
   _Atomic int lost;
};
static struct radv_ps5_queue the_queue;

static uint64_t os_time_get_nano(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_REALTIME, &ts); /* the real kick thread's cnd_timedwait takes a wall-clock time */
   return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
static void radv_ps5_sleep_us(unsigned us) { usleep(us); }
static void radv_ps5_cpu_pause(void) { __builtin_ia32_pause(); }
static struct radv_ps5_queue *radv_ps5_queue_get(void) { return &the_queue; }
static void radv_ps5_queue_mark_lost(struct radv_ps5_queue *q) { atomic_store(&q->lost, 1); }
static uint64_t radv_ps5_queue_poll(struct radv_ps5_queue *q) { return atomic_load(&q->completed); }

/* the counters the real kick thread bumps (radv_ps5_metrics.h) */
static struct { uint64_t kick_urgent, kick_idle, kick_timed, kick_n, kick_us_max, kick_coalesced; } ps5m_gq;
static void ps5m_add(uint64_t *p, uint64_t n) { __atomic_fetch_add(p, n, __ATOMIC_RELAXED); }
static void ps5m_max(uint64_t *p, uint64_t v) { uint64_t o = __atomic_load_n(p, __ATOMIC_RELAXED); while (v > o && !__atomic_compare_exchange_n(p, &o, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) ; }

/* the console */
static uint64_t radv_ps5_sp_last_ns; /* when the newest suspend point of either caller returned (radv_ps5_platform.c) */
static atomic_uint hints;            /* radv_ps5_kick_urgent_hint calls */
static uint64_t issued_at[MAXSEQ];   /* when the console got submission i (0: not yet) */
static pthread_mutex_t hw = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t sp_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool stop;
static _Atomic uint64_t gpu_ns;      /* how long the GPU needs for a submission (0: no time) */

int radv_ps5_suspend_point(void)
{
   pthread_mutex_lock(&sp_lock);
   const uint64_t started = os_time_get_nano();
   usleep(SP_NS / 1000);
   /* everything the console had when the suspend point began has run */
   pthread_mutex_lock(&hw);
   uint64_t newest = atomic_load(&the_queue.completed);
   for (uint64_t s = newest + 1; s < MAXSEQ && issued_at[s] != 0 && issued_at[s] + gpu_ns <= started; s++)
      newest = s;
   atomic_store(&the_queue.completed, newest);
   pthread_mutex_unlock(&hw);
   __atomic_store_n(&radv_ps5_sp_last_ns, os_time_get_nano(), __ATOMIC_RELAXED);
   pthread_mutex_unlock(&sp_lock);
   return 0;
}

/* a refresh after the console got a submission with no suspend point behind it, it runs */
static void *refresh_thread(void *arg)
{
   (void)arg;
   while (!atomic_load(&stop)) {
      usleep(500);
      pthread_mutex_lock(&hw);
      uint64_t newest = atomic_load(&the_queue.completed);
      const uint64_t now = os_time_get_nano();
      for (uint64_t s = newest + 1; s < MAXSEQ && issued_at[s] != 0 && now - issued_at[s] >= REFRESH_NS; s++)
         newest = s;
      atomic_store(&the_queue.completed, newest);
      pthread_mutex_unlock(&hw);
   }
   return NULL;
}

/* the hint, counted: the real function under another name, called by the counting wrapper the wait calls */
#define radv_ps5_kick_urgent_hint radv_ps5_kick_urgent_hint_real
#include KICK_CUT
#undef radv_ps5_kick_urgent_hint
static void radv_ps5_kick_urgent_hint(void)
{
   atomic_fetch_add(&hints, 1);
   radv_ps5_kick_urgent_hint_real();
}
#include WAIT_CUT

/* The tail of radv_ps5_submit_words (radv_ps5_platform.c) that asks for the suspend point after the DCB went to AGC: the real lines are
 *    call_once(&radv_ps5_kick_once, radv_ps5_kick_start); mtx_lock(&radv_ps5_kick_lock); ... radv_ps5_kick_pending = true; cnd_signal(&radv_ps5_kick_wanted); mtx_unlock(...)
 * radv-wait-kick.py checks that they are in the source. */
static void console_gets(uint64_t seq)
{
   pthread_mutex_lock(&hw);
   issued_at[seq] = os_time_get_nano();
   pthread_mutex_unlock(&hw);
   call_once(&radv_ps5_kick_once, radv_ps5_kick_start);
   mtx_lock(&radv_ps5_kick_lock);
   radv_ps5_kick_pending = true;
   cnd_signal(&radv_ps5_kick_wanted);
   mtx_unlock(&radv_ps5_kick_lock);
}

/* gpud's fence thread: looks, asks, sleeps; the milliseconds until it sees seq done */
static double look(uint64_t seq)
{
   const uint64_t t0 = os_time_get_nano();
   while (atomic_load(&the_queue.completed) < seq) {
      ps5wl_radv_await();
      usleep(250);
   }
   return (double)(os_time_get_nano() - t0) / 1e6;
}

static void publish(uint64_t seq) { atomic_store(&the_queue.submitted_seq, seq); }

/* the feeder: hands submission `seq` to the console `us` later */
struct feed { uint64_t seq; unsigned us; };
static void *feeder_thread(void *arg)
{
   struct feed *f = arg;
   usleep(f->us);
   console_gets(f->seq);
   return NULL;
}

static int cmp(const void *a, const void *b)
{
   const double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y;
}

static uint64_t next_seq = 1;

int main(void)
{
   pthread_t refresh;
   setvbuf(stdout, NULL, _IOLBF, 0); /* a failed assert must not lose the lines before it */
   assert(mtx_init(&radv_ps5_kick_lock, mtx_plain) == thrd_success && cnd_init(&radv_ps5_kick_wanted) == thrd_success);
   assert(!pthread_create(&refresh, NULL, refresh_thread, NULL));
   /* let the kick thread start and the cadence run once */
   console_gets(next_seq);
   publish(next_seq);
   radv_ps5_queue_wait_seq(&the_queue, next_seq, os_time_get_nano() + UINT64_C(2000000000));
   next_seq++;
   usleep(20000);

   /* 1: read-backs */
   enum { N = 60 };
   double lat[N], sum = 0, worst = 0;
   const uint64_t urgent0 = ps5m_gq.kick_urgent, timed0 = ps5m_gq.kick_timed;
   for (int i = 0; i < N; i++) {
      const uint64_t seq = next_seq++;
      const uint64_t t0 = os_time_get_nano();
      publish(seq);
      console_gets(seq);
      assert(radv_ps5_queue_wait_seq(&the_queue, seq, t0 + UINT64_C(2000000000)));
      lat[i] = (double)(os_time_get_nano() - t0) / 1e6;
      sum += lat[i];
      worst = MAX2(worst, lat[i]);
      usleep(1000);
   }
   qsort(lat, N, sizeof(lat[0]), cmp);
   const uint64_t urgent = ps5m_gq.kick_urgent - urgent0, timed = ps5m_gq.kick_timed - timed0;
   printf("1 read-back: %d waits, mean %.2f ms, median %.2f ms, longest %.2f ms; suspend points: %" PRIu64 " urgent, %" PRIu64 " timed\n", N, sum / N, lat[N / 2], worst, urgent, timed);
   assert(sum / N < 2.0 && worst < 5.0);
   assert(urgent >= (uint64_t)N * 9 / 10);

   /* 2: the second submission reaches the console 3 ms after it was published; the first one's suspend point takes the first request */
   enum { M = 12 };
   double second[M];
   for (int i = 0; i < M; i++) {
      usleep(20000);
      /* a suspend point has just been made: the cadence is closed for the next 6 ms */
      const uint64_t prime = next_seq++;
      publish(prime);
      console_gets(prime);
      assert(radv_ps5_queue_wait_seq(&the_queue, prime, os_time_get_nano() + UINT64_C(2000000000)));
      const uint64_t a = next_seq++, b = next_seq++;
      const uint64_t t0 = os_time_get_nano();
      struct feed f = {.seq = b, .us = 3000};
      pthread_t feeder;
      publish(b);
      console_gets(a);
      assert(!pthread_create(&feeder, NULL, feeder_thread, &f));
      assert(radv_ps5_queue_wait_seq(&the_queue, b, t0 + UINT64_C(2000000000)));
      second[i] = (double)(os_time_get_nano() - t0) / 1e6;
      pthread_join(feeder, NULL);
   }
   qsort(second, M, sizeof(second[0]), cmp);
   printf("2 progress: the awaited submission reaches the console 3 ms after it was published: median wait %.2f ms, longest %.2f ms\n", second[M / 2], second[M - 1]);
   assert(second[M / 2] < 5.0);

   /* 3: no block */
   {
      usleep(20000);
      const uint64_t seq = next_seq++;
      publish(seq);
      console_gets(seq);
      usleep(30000); /* it has run */
      const unsigned h0 = atomic_load(&hints);
      assert(radv_ps5_queue_wait_seq(&the_queue, seq, os_time_get_nano() + UINT64_C(1000000000)));   /* completed already */
      const uint64_t late = next_seq++;
      publish(late); /* published and never handed over: it cannot complete */
      assert(!radv_ps5_queue_wait_seq(&the_queue, late, os_time_get_nano() - 1));                    /* the timeout has passed: Zink's poll */
      assert(!radv_ps5_queue_wait_seq(&the_queue, late, 0));
      const unsigned h1 = atomic_load(&hints);
      printf("3 no block: hints by a wait on a completed submission and by two expired polls: %u\n", h1 - h0);
      assert(h1 == h0);

      /* 4: a wait that blocks asks */
      assert(!radv_ps5_queue_wait_seq(&the_queue, late, os_time_get_nano() + UINT64_C(20000000)));   /* 20 ms, then the timeout */
      const unsigned h2 = atomic_load(&hints);
      printf("4 blocked: hints by a wait that blocked 20 ms and timed out: %u\n", h2 - h1);
      assert(h2 > h1);
   }
   {
      /* 5: looks.  The submission `late` above never reached the console: the model runs them in order. */
      console_gets(next_seq - 1);
      usleep(30000);
      double all = 0, longest = 0;
      const uint64_t n0 = ps5m_gq.kick_n;
      for (int i = 0; i < N; i++) {
         const uint64_t seq = next_seq++;
         publish(seq);
         console_gets(seq);
         const double ms = look(seq);
         all += ms;
         longest = MAX2(longest, ms);
         usleep(1000);
      }
      const uint64_t made = ps5m_gq.kick_n - n0;
      printf("5 looks: %d submissions, mean %.2f ms, longest %.2f ms, %" PRIu64 " suspend points\n", N, all / N, longest, made);
      assert(all / N < 2.0);
      assert(made <= (uint64_t)N);

      /* 6: the console gets it 3 ms later */
      double later[M];
      for (int i = 0; i < M; i++) {
         usleep(20000);
         const uint64_t prime = next_seq++;
         publish(prime);
         console_gets(prime);
         (void)look(prime);
         const uint64_t seq = next_seq++;
         struct feed f = {.seq = seq, .us = 3000};
         pthread_t feeder;
         publish(seq);
         assert(!pthread_create(&feeder, NULL, feeder_thread, &f));
         later[i] = look(seq);
         pthread_join(feeder, NULL);
      }
      qsort(later, M, sizeof(later[0]), cmp);
      printf("6 looks at a submission the console gets 3 ms later: median %.2f ms\n", later[M / 2]);
      assert(later[M / 2] < 5.0);

      /* 7: a suspend point has followed everything, and nothing new is asked for */
      usleep(20000);
      const uint64_t urgent7 = ps5m_gq.kick_urgent, n7 = ps5m_gq.kick_n;
      for (int i = 0; i < 40; i++) {
         ps5wl_radv_await();
         usleep(250);
      }
      mtx_lock(&radv_ps5_kick_lock);
      const bool left = radv_ps5_kick_urgent;
      mtx_unlock(&radv_ps5_kick_lock);
      printf("7 looks when everything was followed: %" PRIu64 " suspend points, request left: %d\n", ps5m_gq.kick_n - n7, left);
      assert(ps5m_gq.kick_n == n7 && ps5m_gq.kick_urgent == urgent7 && !left);

      /* 8: the GPU never catches up */
      gpu_ns = 30000000;
      uint64_t urgent = 0, before = 0;
      for (int i = 0; i < 60; i++) {
         const uint64_t seq = next_seq++;
         if (i == 20) {
            urgent = ps5m_gq.kick_urgent;
            before = ps5m_gq.kick_n;
         }
         publish(seq);
         console_gets(seq);
         for (int k = 0; k < 20; k++) {
            ps5wl_radv_await();
            usleep(250);
         }
      }
      printf("8 looks while the GPU is busy: %" PRIu64 " suspend points hurried, %" PRIu64 " made\n", ps5m_gq.kick_urgent - urgent, ps5m_gq.kick_n - before);
      assert(ps5m_gq.kick_urgent == urgent && ps5m_gq.kick_n > before);
      gpu_ns = 0;
      usleep(50000);
      all = 0;
      for (int i = 0; i < 20; i++) {
         const uint64_t seq = next_seq++;
         publish(seq);
         console_gets(seq);
         all += look(seq);
         usleep(5000);
      }
      printf("  and when it has time again: mean %.2f ms\n", all / 20);
      assert(all / 20 < 2.0);
   }
   atomic_store(&stop, true);
   pthread_join(refresh, NULL);
   puts("radv-wait-kick: ok");
   return 0;
}
