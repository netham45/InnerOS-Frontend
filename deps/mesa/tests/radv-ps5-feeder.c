/* Patch 0113 host test: the software queue and its feeder thread of radv_ps5_cs.c, run for real.
 *
 * radv-ps5-feeder.py cuts the code between "What the AGC calls of one submission need" and radv_ps5_cs_submit out of radv_ps5_cs.c into
 * radv-ps5-feeder.inc (the issue calls, the job slots, the feeder thread, radv_ps5_feeder_publish) and compiles this file against it,
 * with the AGC, the GPU and the queue's other services replaced by the fakes below. The GPU fake runs the submissions it is handed in
 * order; one submission can be made to wait for an event, which is how a GPU-side wait on something the host does after vkQueueSubmit
 * returns looks to the queue.
 *
 *    cc -O1 -Wall -Werror -pthread -I <winsys/ps5 dir> radv-ps5-feeder.c -o radv-ps5-feeder && ./radv-ps5-feeder */
#define _GNU_SOURCE
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define RADV_PS5_MAX_IN_FLIGHT 4096
#define OS_TIMEOUT_INFINITE UINT64_MAX

#include "radv_ps5_suspend.h"

static uint64_t
os_time_get_nano(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static struct {
   uint64_t backlog_waits, backlog_us_sum, backlog_us_max, sp_n, sp_us_max, sp_fail;
} ps5m_gq;
#define ps5m_add(p, v) __atomic_fetch_add((p), (v), __ATOMIC_RELAXED)
#define ps5m_max(p, v) do { uint64_t _v = (v); if (_v > __atomic_load_n((p), __ATOMIC_RELAXED)) __atomic_store_n((p), _v, __ATOMIC_RELAXED); } while (0)

/* The queue: what the extracted code touches. */
struct radv_ps5_queue {
   bool lost;
   volatile uint32_t *marker;
   uint64_t agc_next, agc_serving;
};
static struct radv_ps5_queue the_queue;
static uint32_t marker_word;

/* ---- the fake GPU: runs what AGC was handed, in order; the submission `gate_seq` waits for the event */
static mtx_t gpu_lock;
static cnd_t gpu_cond;
static uint64_t gpu_fifo[8192];
static unsigned gpu_put, gpu_get;
static uint64_t gpu_completed;
static uint64_t gate_seq;          /* this submission waits for the event (0: none) */
static bool event_set;
static unsigned handed;           /* submissions AGC has been handed */
static unsigned max_in_flight;    /* the most handed and not completed at once */
static uint64_t handed_seq[8192]; /* the order AGC was handed them in */
static uint64_t fail_seq;         /* AGC refuses this submission (0: none) */
static unsigned hints;
static unsigned parts_seen[3];    /* submit_part calls, last-part calls, suspend points */
static bool gpu_stop;

static int
gpu_body(void *unused)
{
   (void)unused;
   mtx_lock(&gpu_lock);
   for (;;) {
      while (gpu_get == gpu_put && !gpu_stop)
         cnd_wait(&gpu_cond, &gpu_lock);
      if (gpu_get == gpu_put)
         break;
      const uint64_t seq = gpu_fifo[gpu_get % 8192];
      while (seq == gate_seq && !event_set)
         cnd_wait(&gpu_cond, &gpu_lock);
      gpu_get++;
      gpu_completed = seq;
      cnd_broadcast(&gpu_cond);
   }
   mtx_unlock(&gpu_lock);
   return 0;
}

int
radv_ps5_submit(uint32_t *words, uint32_t count, volatile uint32_t *marker, uint32_t marker_value)
{
   (void)words; (void)count; (void)marker;
   mtx_lock(&gpu_lock);
   parts_seen[1]++;
   if (marker_value == fail_seq) {
      mtx_unlock(&gpu_lock);
      return -1;
   }
   handed_seq[handed++] = marker_value;
   gpu_fifo[gpu_put++ % 8192] = marker_value;
   const unsigned in_flight = (unsigned)(marker_value - gpu_completed);
   if (in_flight > max_in_flight)
      max_in_flight = in_flight;
   cnd_broadcast(&gpu_cond);
   mtx_unlock(&gpu_lock);
   return 0;
}

int
radv_ps5_submit_part(uint32_t *words, uint32_t count)
{
   (void)words; (void)count;
   mtx_lock(&gpu_lock);
   parts_seen[0]++;
   mtx_unlock(&gpu_lock);
   return 0;
}

int
radv_ps5_suspend_point(void)
{
   mtx_lock(&gpu_lock);
   parts_seen[2]++;
   mtx_unlock(&gpu_lock);
   return 0;
}

void
radv_ps5_kick_urgent_hint(void)
{
   mtx_lock(&gpu_lock);
   hints++;
   mtx_unlock(&gpu_lock);
}

uint64_t
radv_ps5_queue_poll(struct radv_ps5_queue *queue)
{
   (void)queue;
   mtx_lock(&gpu_lock);
   const uint64_t completed = gpu_completed;
   mtx_unlock(&gpu_lock);
   return completed;
}

/* Waits for the GPU to reach seq; gives up after 20 s (the queue's stall timeout). */
bool
radv_ps5_queue_wait_seq(struct radv_ps5_queue *queue, uint64_t seq, uint64_t abs_timeout_ns)
{
   (void)queue; (void)abs_timeout_ns;
   mtx_lock(&gpu_lock);
   const uint64_t until = os_time_get_nano() + UINT64_C(20000000000);
   while (gpu_completed < seq) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 50000000;
      if (ts.tv_nsec >= 1000000000) {
         ts.tv_sec++;
         ts.tv_nsec -= 1000000000;
      }
      cnd_timedwait(&gpu_cond, &gpu_lock, &ts);
      if (os_time_get_nano() > until) {
         mtx_unlock(&gpu_lock);
         return false;
      }
   }
   mtx_unlock(&gpu_lock);
   return true;
}

void
radv_ps5_queue_mark_lost(struct radv_ps5_queue *queue)
{
   __atomic_store_n(&queue->lost, true, __ATOMIC_RELEASE);
}

/* The AGC order, as radv_ps5_winsys.c keeps it. */
static mtx_t agc_lock;
static cnd_t agc_cond;
uint64_t
radv_ps5_queue_agc_ticket(struct radv_ps5_queue *queue)
{
   return queue->agc_next++;
}

void
radv_ps5_queue_agc_begin(struct radv_ps5_queue *queue, uint64_t ticket)
{
   mtx_lock(&agc_lock);
   while (queue->agc_serving != ticket)
      cnd_wait(&agc_cond, &agc_lock);
   mtx_unlock(&agc_lock);
}

void
radv_ps5_queue_agc_end(struct radv_ps5_queue *queue, uint64_t ticket)
{
   mtx_lock(&agc_lock);
   CHECK(queue->agc_serving == ticket);
   queue->agc_serving = ticket + 1;
   cnd_broadcast(&agc_cond);
   mtx_unlock(&agc_lock);
}

#include "radv-ps5-feeder.inc"

/* What radv_ps5_cs_submit does after the words are final, under submit_lock. */
static uint32_t dummy_words[4096];
static mtx_t submit_lock;
static uint64_t submitted_seq;

static uint64_t
fake_submit(uint32_t count, unsigned parts, bool urgent)
{
   mtx_lock(&submit_lock);
   const uint64_t seq = submitted_seq + 1;
   submitted_seq = seq;
   struct radv_ps5_job *const job = &radv_ps5_jobs[seq % RADV_PS5_MAX_IN_FLIGHT];
   job->starts = parts <= ARRAY_SIZE(job->inline_starts) ? job->inline_starts : malloc(parts * sizeof(uint32_t));
   CHECK(job->starts);
   for (unsigned i = 0; i < parts; i++)
      job->starts[i] = i * (count / parts);
   job->parts = parts;
   job->count = count;
   job->urgent = urgent;
   job->ticket = radv_ps5_queue_agc_ticket(&the_queue);
   job->issue = (struct radv_ps5_issue){.words = dummy_words, .seq = seq, .marker = the_queue.marker};
   radv_ps5_feeder_publish(&the_queue, seq);
   mtx_unlock(&submit_lock);
   return seq;
}

static void
reset(void)
{
   mtx_lock(&gpu_lock);
   gate_seq = 0;
   event_set = false;
   handed = 0;
   max_in_flight = 0;
   fail_seq = 0;
   hints = 0;
   memset(parts_seen, 0, sizeof(parts_seen));
   mtx_unlock(&gpu_lock);
}

/* Waits until the GPU completed seq, or fails after `seconds`. */
static bool
wait_completed(uint64_t seq, unsigned seconds)
{
   const uint64_t until = os_time_get_nano() + (uint64_t)seconds * 1000000000u;
   for (;;) {
      mtx_lock(&gpu_lock);
      const uint64_t completed = gpu_completed;
      mtx_unlock(&gpu_lock);
      if (completed >= seq)
         return true;
      if (os_time_get_nano() > until)
         return false;
      usleep(1000);
   }
}

struct app {
   unsigned n, parts;
   bool urgent;
   volatile unsigned returned;
};

static int
app_body(void *arg)
{
   struct app *const app = arg;
   for (unsigned i = 0; i < app->n; i++) {
      fake_submit(1000, app->parts, app->urgent);
      app->returned++;
   }
   return 0;
}

/* A GPU-side wait on an event the host sets after vkQueueSubmit returns: the next submission waits for it, the application submits
 * n - 1 more and only then sets it. With the submitter blocked at the hardware limit (the first form of 0113) the third
 * vkQueueSubmit never returned. */
static void
test_event_after_submit(void)
{
   reset();
   const uint64_t base = submitted_seq;
   const unsigned n = 12;
   mtx_lock(&gpu_lock);
   gate_seq = base + 1;
   mtx_unlock(&gpu_lock);
   struct app app = {.n = n, .parts = 1};
   thrd_t app_thread;
   CHECK(thrd_create(&app_thread, app_body, &app) == thrd_success);
   const uint64_t until = os_time_get_nano() + UINT64_C(5000000000);
   while (app.returned < n && os_time_get_nano() < until)
      usleep(1000);
   /* every vkQueueSubmit returned with the first submission still waiting for the event */
   CHECK(app.returned == n);
   CHECK(radv_ps5_queue_poll(&the_queue) == base);
   /* and AGC holds no more than the limit: one waiting for the event and one behind it */
   usleep(100000);
   mtx_lock(&gpu_lock);
   CHECK(handed == RADV_PS5_HW_SUBMISSION_LIMIT);
   CHECK(handed_seq[0] == base + 1 && handed_seq[1] == base + 2);
   CHECK(hints >= 1); /* the feeder asked for the suspend point before it waited */
   event_set = true;
   cnd_broadcast(&gpu_cond);
   mtx_unlock(&gpu_lock);
   CHECK(wait_completed(base + n, 5));
   thrd_join(app_thread, NULL);
   mtx_lock(&gpu_lock);
   CHECK(handed == n);
   for (unsigned i = 0; i < handed; i++)
      CHECK(handed_seq[i] == base + i + 1);
   CHECK(max_in_flight <= RADV_PS5_HW_SUBMISSION_LIMIT);
   mtx_unlock(&gpu_lock);
   /* the rule that was dropped: with two in flight the third submitter would have waited */
   CHECK(RADV_PS5_HW_SUBMISSION_LIMIT == 2);
}

/* Several submitters, a fast GPU: every submission reaches the GPU once, in sequence order, never more than the limit in flight. */
static void
test_many_submitters(void)
{
   reset();
   const uint64_t base = submitted_seq;
   enum { THREADS = 4, EACH = 250 };
   struct app apps[THREADS];
   thrd_t threads[THREADS];
   for (unsigned t = 0; t < THREADS; t++) {
      apps[t] = (struct app){.n = EACH, .parts = 1 + t, .urgent = t == 3};
      CHECK(thrd_create(&threads[t], app_body, &apps[t]) == thrd_success);
   }
   for (unsigned t = 0; t < THREADS; t++)
      thrd_join(threads[t], NULL);
   CHECK(wait_completed(base + THREADS * EACH, 10));
   mtx_lock(&gpu_lock);
   CHECK(handed == THREADS * EACH);
   for (unsigned i = 0; i < handed; i++)
      CHECK(handed_seq[i] == base + i + 1);
   CHECK(max_in_flight <= RADV_PS5_HW_SUBMISSION_LIMIT);
   /* submissions of 1 to 4 parts: all the parts but the last of each went through submit_part, a suspend point after each */
   CHECK(parts_seen[1] == THREADS * EACH);
   CHECK(parts_seen[0] == EACH * (0 + 1 + 2 + 3));
   CHECK(parts_seen[2] == parts_seen[0]);
   CHECK(hints >= EACH); /* the urgent submitter's, one each */
   mtx_unlock(&gpu_lock);
   CHECK(the_queue.agc_serving == the_queue.agc_next);
}

/* AGC refuses a submission: the queue is lost, the submissions behind it are dropped, every ticket is still taken in turn, and the
 * submitters were never held up. */
static void
test_agc_refuses(void)
{
   reset();
   const uint64_t base = submitted_seq;
   mtx_lock(&gpu_lock);
   fail_seq = base + 3;
   mtx_unlock(&gpu_lock);
   struct app app = {.n = 10, .parts = 1};
   app_body(&app);
   CHECK(app.returned == 10);
   CHECK(wait_completed(base + 2, 5));
   const uint64_t until = os_time_get_nano() + UINT64_C(5000000000);
   while (the_queue.agc_serving != the_queue.agc_next && os_time_get_nano() < until)
      usleep(1000);
   CHECK(the_queue.agc_serving == the_queue.agc_next);
   CHECK(__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE));
   mtx_lock(&gpu_lock);
   CHECK(handed == 2 && gpu_completed == base + 2);
   mtx_unlock(&gpu_lock);
}

int
main(void)
{
   mtx_init(&gpu_lock, mtx_plain);
   cnd_init(&gpu_cond);
   mtx_init(&agc_lock, mtx_plain);
   cnd_init(&agc_cond);
   mtx_init(&submit_lock, mtx_plain);
   the_queue.marker = &marker_word;
   thrd_t gpu;
   CHECK(thrd_create(&gpu, gpu_body, NULL) == thrd_success);

   test_event_after_submit();
   test_many_submitters();
   test_agc_refuses();

   printf("radv-ps5-feeder: ok\n");
   return 0;
}
