/* Patches 0113 and 0115 host test: the software queue, its feeder thread and the non-blocking placement of a submission's words in
 * radv_ps5_cs.c, run for real.
 *
 * radv-suspend-parts.py cuts two pieces out of radv_ps5_cs.c: radv-ps5-ring.inc (radv_ps5_queue_retire, radv_ps5_queue_claim,
 * radv_ps5_queue_place: the ring and its records) and radv-ps5-feeder.inc (the issue calls, the job, the feeder thread,
 * radv_ps5_feeder_publish), and compiles this file against them, with the AGC, the GPU and the queue's other services replaced by the
 * fakes below. The GPU fake runs the submissions it is handed in order and checks that the words it runs are still what was written
 * (a ring range reused too early would show); one submission can be made to wait for an event, which is how a GPU-side wait on
 * something the host does after vkQueueSubmit returns looks to the queue.
 *
 *    cc -O1 -Wall -Werror -pthread -I <winsys/ps5 dir> -I <dir of the .inc files> radv-ps5-feeder.c -o radv-ps5-feeder && ./radv-ps5-feeder */
#define _GNU_SOURCE
#include <assert.h>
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

#define RADV_PS5_MAX_IN_FLIGHT 4096
#define RADV_PS5_RING_WORDS (4u * 1024u * 1024u) /* the 16 MiB ring */
#define RADV_PS5_LARGE_BYTES UINT64_C(0x200000)
#define OS_TIMEOUT_INFINITE UINT64_MAX
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define align(v, a) (((v) + (a) - 1) & ~((a) - 1))

typedef pthread_mutex_t simple_mtx_t;
#define SIMPLE_MTX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#define simple_mtx_lock(m) pthread_mutex_lock(m)
#define simple_mtx_unlock(m) pthread_mutex_unlock(m)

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

/* The queue and its ring records, with the fields and types of radv_ps5_winsys.h that the extracted code touches. */
struct radv_ps5_memory {
   uint8_t *cpu;
   uint64_t bytes;
   int64_t physical;
};
struct radv_ps5_in_flight {
   uint64_t seq;
   uint32_t start;
   uint32_t end;
   uint32_t words;
   struct radv_ps5_memory dedicated;
};
struct radv_ps5_queue {
   simple_mtx_t submit_lock;
   struct radv_ps5_memory ring;
   uint32_t ring_head;
   struct radv_ps5_in_flight in_flight[RADV_PS5_MAX_IN_FLIGHT];
   uint32_t in_flight_first;
   uint32_t in_flight_count;
   uint64_t in_flight_words;
   uint32_t staged_pending;
   uint64_t submitted_seq;
   bool lost;
   volatile uint32_t *marker;
};
/* radv_ps5_winsys.h */
bool radv_ps5_queue_hold(struct radv_ps5_queue *queue);
void radv_ps5_queue_release(struct radv_ps5_queue *queue);

static struct radv_ps5_queue the_queue = {.submit_lock = PTHREAD_MUTEX_INITIALIZER};
static uint32_t marker_word;
static unsigned dedicated_live;

bool
radv_ps5_memory_alloc(uint64_t bytes, uint64_t alignment, bool window32, struct radv_ps5_memory *out)
{
   (void)alignment; (void)window32;
   out->cpu = malloc(bytes);
   if (!out->cpu)
      return false;
   out->bytes = bytes;
   out->physical = 1;
   dedicated_live++;
   return true;
}

void
radv_ps5_memory_free(struct radv_ps5_memory *memory)
{
   if (memory->cpu) {
      free(memory->cpu);
      dedicated_live--;
   }
   memory->cpu = NULL;
}

/* ---- the fake GPU: runs what AGC was handed, in order; the submission `gate_seq` waits for the event */
static mtx_t gpu_lock;
static cnd_t gpu_cond;
struct handed_job {
   uint64_t seq;
   const uint32_t *words;
   uint32_t count;
};
static struct handed_job gpu_fifo[8192];
static unsigned gpu_put, gpu_get;
static uint64_t gpu_completed;
static uint64_t gate_seq;          /* this submission waits for the event (0: none) */
static bool event_set;
static unsigned handed;            /* submissions AGC has been handed */
static unsigned max_in_flight;     /* the most handed and not completed at once */
static uint64_t handed_seq[16384]; /* the order AGC was handed them in */
static uint64_t fail_seq;          /* AGC refuses this submission (0: none) */
static unsigned hints;
static unsigned parts_seen[3];     /* submit_part calls, last-part calls, suspend points */
static bool verify_words;          /* the words of a submission are the pattern fake_submit wrote */
static unsigned tf_calls, hs_calls;
static uint64_t tf_completed_at_call, tf_handed_at_call;

static int
gpu_body(void *unused)
{
   (void)unused;
   mtx_lock(&gpu_lock);
   for (;;) {
      while (gpu_get == gpu_put)
         cnd_wait(&gpu_cond, &gpu_lock);
      const struct handed_job job = gpu_fifo[gpu_get % 8192];
      while (job.seq == gate_seq && !event_set)
         cnd_wait(&gpu_cond, &gpu_lock);
      /* what the GPU runs is what was written: a ring range reused while its submission waits would show here */
      if (verify_words) {
         CHECK(job.words[0] == (uint32_t)job.seq);
         CHECK(job.words[job.count - 1] == (uint32_t)job.seq * 7u);
      }
      gpu_get++;
      gpu_completed = job.seq;
      cnd_broadcast(&gpu_cond);
   }
   return 0;
}

int
radv_ps5_submit(uint32_t *words, uint32_t count, volatile uint32_t *marker, uint32_t marker_value)
{
   (void)marker;
   mtx_lock(&gpu_lock);
   parts_seen[1]++;
   if (marker_value == fail_seq) {
      mtx_unlock(&gpu_lock);
      return -1;
   }
   handed_seq[handed++] = marker_value;
   gpu_fifo[gpu_put++ % 8192] = (struct handed_job){marker_value, words, count};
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

int
radv_ps5_set_tess_factor_ring(uint64_t va, uint32_t size)
{
   (void)va; (void)size;
   mtx_lock(&gpu_lock);
   tf_calls++;
   tf_completed_at_call = gpu_completed;
   tf_handed_at_call = handed;
   mtx_unlock(&gpu_lock);
   return 0;
}

int
radv_ps5_set_hs_offchip_param(uint32_t granularity, uint32_t buffering)
{
   (void)granularity; (void)buffering;
   mtx_lock(&gpu_lock);
   hs_calls++;
   mtx_unlock(&gpu_lock);
   return 0;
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

/* As radv_ps5_winsys.c: drops submit_lock while the GPU runs. */
bool
radv_ps5_queue_wait_unlocked(struct radv_ps5_queue *queue, uint64_t seq)
{
   simple_mtx_unlock(&queue->submit_lock);
   const bool done = radv_ps5_queue_wait_seq(queue, seq, OS_TIMEOUT_INFINITE);
   simple_mtx_lock(&queue->submit_lock);
   return done && !__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE) && radv_ps5_queue_poll(queue) >= seq;
}

static simple_mtx_t radv_ps5_agc_lock = SIMPLE_MTX_INITIALIZER;

#include "radv-ps5-ring.inc"
#include "radv-ps5-feeder.inc"

/* What radv_ps5_cs_submit does once a submission is planned, under submit_lock. */

struct submit_opts {
   unsigned parts;
   bool urgent, tf, pattern;
};

static uint64_t
fake_submit(uint32_t count, struct submit_opts o)
{
   struct radv_ps5_queue *const queue = &the_queue;
   simple_mtx_lock(&queue->submit_lock);
   const uint64_t seq = the_queue.submitted_seq + 1;
   the_queue.submitted_seq = seq;
   bool staged = false;
   uint32_t *const words = radv_ps5_queue_place(queue, count, seq, &staged);
   CHECK(words);
   if (o.pattern) {
      words[0] = (uint32_t)seq;
      words[count - 1] = (uint32_t)seq * 7u;
   }
   struct radv_ps5_job *const job = malloc(sizeof(*job) + o.parts * sizeof(uint32_t));
   CHECK(job);
   for (unsigned i = 0; i < o.parts; i++)
      job->starts[i] = i * (count / o.parts);
   job->parts = o.parts;
   job->count = count;
   job->urgent = o.urgent;
   job->staged = staged ? words : NULL;
   job->set_tf_ring = o.tf;
   job->set_hs_offchip = o.tf;
   job->tf_ring_va = 0x1000;
   job->tf_ring_size = 64;
   job->hs_granularity = 1;
   job->hs_buffering = 2;
   job->issue = (struct radv_ps5_issue){.words = staged ? NULL : words, .seq = seq, .marker = queue->marker};
   radv_ps5_feeder_publish(queue, job);
   simple_mtx_unlock(&queue->submit_lock);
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
   verify_words = false;
   tf_calls = hs_calls = 0;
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
   unsigned n;
   uint32_t count;
   struct submit_opts opts;
   volatile unsigned returned;
};

static int
app_body(void *arg)
{
   struct app *const app = arg;
   for (unsigned i = 0; i < app->n; i++) {
      fake_submit(app->count, app->opts);
      app->returned++;
   }
   return 0;
}

static void
set_event(void)
{
   mtx_lock(&gpu_lock);
   event_set = true;
   cnd_broadcast(&gpu_cond);
   mtx_unlock(&gpu_lock);
}

/* An application thread submits `n` submissions of `count` words while the GPU work of the first waits for an event that the host sets
 * only after the last vkQueueSubmit returned. Every vkQueueSubmit must return (with the first still waiting), AGC must hold no more
 * than the limit, and once the event is set everything must run, in order, with its words intact. Returns the staged count seen. */
static unsigned
event_after_submit(unsigned n, uint32_t count, bool pattern)
{
   reset();
   const uint64_t base = the_queue.submitted_seq;
   mtx_lock(&gpu_lock);
   gate_seq = base + 1;
   verify_words = pattern;
   mtx_unlock(&gpu_lock);
   struct app app = {.n = n, .count = count, .opts = {.parts = 1, .pattern = pattern}};
   thrd_t app_thread;
   CHECK(thrd_create(&app_thread, app_body, &app) == thrd_success);
   const uint64_t until = os_time_get_nano() + UINT64_C(20000000000);
   while (app.returned < n && os_time_get_nano() < until)
      usleep(1000);
   /* every vkQueueSubmit returned with the first submission still waiting for the event */
   CHECK(app.returned == n);
   CHECK(radv_ps5_queue_poll(&the_queue) == base);
   /* and AGC holds no more than the limit: one waiting for the event and one behind it */
   usleep(100000);
   mtx_lock(&gpu_lock);
   CHECK(handed == (n < RADV_PS5_HW_SUBMISSION_LIMIT ? n : RADV_PS5_HW_SUBMISSION_LIMIT));
   CHECK(handed_seq[0] == base + 1);
   CHECK(hints >= 1); /* the feeder asked for the suspend point before it waited */
   mtx_unlock(&gpu_lock);
   const unsigned staged = __atomic_load_n(&the_queue.staged_pending, __ATOMIC_ACQUIRE);
   set_event();
   CHECK(wait_completed(base + n, 20));
   thrd_join(app_thread, NULL);
   mtx_lock(&gpu_lock);
   CHECK(handed == n);
   for (unsigned i = 0; i < handed; i++)
      CHECK(handed_seq[i] == base + i + 1);
   CHECK(max_in_flight <= RADV_PS5_HW_SUBMISSION_LIMIT);
   mtx_unlock(&gpu_lock);
   CHECK(__atomic_load_n(&the_queue.staged_pending, __ATOMIC_ACQUIRE) == 0);
   simple_mtx_lock(&the_queue.submit_lock);
   radv_ps5_queue_retire(&the_queue);
   CHECK(the_queue.in_flight_count == 0 && the_queue.in_flight_words == 0 && dedicated_live == 0);
   simple_mtx_unlock(&the_queue.submit_lock);
   return staged;
}

/* A GPU-side wait on an event the host sets after vkQueueSubmit returns, with a few small submissions. */
static void
test_event_after_submit(void)
{
   CHECK(event_after_submit(12, 1000, false) == 0);
   CHECK(RADV_PS5_HW_SUBMISSION_LIMIT == 2);
}

/* The same with more than the 16 MiB ring can hold: 20 submissions of 1.2 MiB (24 MiB). The ones the ring has no room for wait in host
 * memory, are given their ring range by the feeder, and every vkQueueSubmit returns (a submitter that waited for ring space would
 * not return from the fourteenth). */
static void
test_event_after_submit_over_ring(void)
{
   const unsigned staged = event_after_submit(20, 300u * 1024u, true);
   CHECK(staged >= 5);
}

/* A submission too large to share the ring (a buffer of its own) and small ones behind it, with a stuck first submission. */
static void
test_event_after_submit_large(void)
{
   reset();
   const uint64_t base = the_queue.submitted_seq;
   mtx_lock(&gpu_lock);
   gate_seq = base + 1;
   verify_words = true;
   mtx_unlock(&gpu_lock);
   struct submit_opts one = {.parts = 1, .pattern = true};
   fake_submit(1000, one);
   fake_submit(RADV_PS5_RING_WORDS / 2 + 1000, one); /* dedicated buffer */
   fake_submit(RADV_PS5_RING_WORDS / 2 + 1000, one);
   fake_submit(1000, one);
   fake_submit(3u * 1024u * 1024u, one);
   fake_submit(1000, one);
   CHECK(radv_ps5_queue_poll(&the_queue) == base);
   set_event();
   CHECK(wait_completed(base + 6, 20));
   mtx_lock(&gpu_lock);
   for (unsigned i = 0; i < handed; i++)
      CHECK(handed_seq[i] == base + i + 1);
   mtx_unlock(&gpu_lock);
   CHECK(__atomic_load_n(&the_queue.staged_pending, __ATOMIC_ACQUIRE) == 0);
   simple_mtx_lock(&the_queue.submit_lock);
   radv_ps5_queue_retire(&the_queue);
   CHECK(the_queue.in_flight_count == 0 && dedicated_live == 0);
   simple_mtx_unlock(&the_queue.submit_lock);
}

/* Ring ranges are given out in sequence order. With the first submission stuck, J3 does not fit after J2 and would wrap onto J1's
 * range, so it waits in host memory; J4 and J5 would fit after J2, but a later submission holding ring space that an earlier one is
 * going to need could never complete before the earlier is handed to AGC, so they wait in host memory behind it. */
static void
test_staging_keeps_sequence_order(void)
{
   reset();
   const uint64_t base = the_queue.submitted_seq;
   mtx_lock(&gpu_lock);
   gate_seq = base + 1;
   verify_words = true;
   mtx_unlock(&gpu_lock);
   const struct submit_opts one = {.parts = 1, .pattern = true};
   fake_submit(1500000, one);
   fake_submit(1900000, one);
   CHECK(__atomic_load_n(&the_queue.staged_pending, __ATOMIC_ACQUIRE) == 0);
   fake_submit(1200000, one);
   CHECK(__atomic_load_n(&the_queue.staged_pending, __ATOMIC_ACQUIRE) == 1);
   fake_submit(500000, one);
   fake_submit(1000, one);
   CHECK(__atomic_load_n(&the_queue.staged_pending, __ATOMIC_ACQUIRE) == 3);
   set_event();
   CHECK(wait_completed(base + 5, 20));
   mtx_lock(&gpu_lock);
   for (unsigned i = 0; i < handed; i++)
      CHECK(handed_seq[i] == base + i + 1);
   mtx_unlock(&gpu_lock);
   CHECK(__atomic_load_n(&the_queue.staged_pending, __ATOMIC_ACQUIRE) == 0);
}

/* More submissions than the 4096 ring records, with the first stuck: every vkQueueSubmit returns. */
static void
test_event_after_submit_over_records(void)
{
   const unsigned staged = event_after_submit(5000, 64, true);
   CHECK(staged >= 5000 - RADV_PS5_MAX_IN_FLIGHT);
}

/* Several submitters, a fast GPU: every submission reaches the GPU once, in sequence order, never more than the limit in flight. */
static void
test_many_submitters(void)
{
   reset();
   const uint64_t base = the_queue.submitted_seq;
   enum { THREADS = 4, EACH = 250 };
   struct app apps[THREADS];
   thrd_t threads[THREADS];
   for (unsigned t = 0; t < THREADS; t++) {
      apps[t] = (struct app){.n = EACH, .count = 1000, .opts = {.parts = 1 + t, .urgent = t == 3}};
      CHECK(thrd_create(&threads[t], app_body, &apps[t]) == thrd_success);
   }
   for (unsigned t = 0; t < THREADS; t++)
      thrd_join(threads[t], NULL);
   CHECK(wait_completed(base + THREADS * EACH, 20));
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
}

/* A sparse bind holds the queue (radv_ps5_queue_hold): the hold returns once every submission published before it has completed, the
 * feeder hands over nothing published meanwhile, and the submitters are not held up. */
static volatile bool hold_returned, hold_release, hold_ok;
static uint64_t bind_completed, bind_handed;

static int
hold_body(void *unused)
{
   (void)unused;
   const bool ok = radv_ps5_queue_hold(&the_queue);
   mtx_lock(&gpu_lock);
   bind_completed = gpu_completed;
   bind_handed = handed;
   mtx_unlock(&gpu_lock);
   hold_ok = ok;
   hold_returned = true;
   while (!hold_release)
      usleep(1000);
   if (ok)
      radv_ps5_queue_release(&the_queue);
   return 0;
}

static void
test_hold_orders_binds(void)
{
   reset();
   const uint64_t base = the_queue.submitted_seq;
   mtx_lock(&gpu_lock);
   gate_seq = base + 1;
   mtx_unlock(&gpu_lock);
   const struct submit_opts one = {.parts = 1};
   fake_submit(1000, one); /* base + 1, stuck until the event */
   fake_submit(1000, one); /* base + 2 */
   hold_returned = hold_release = hold_ok = false;
   thrd_t holder;
   CHECK(thrd_create(&holder, hold_body, NULL) == thrd_success);
   usleep(100000);
   CHECK(!hold_returned); /* the submissions before it have not completed */
   /* the submitters are not held up, by the hold or by the wait for it */
   fake_submit(1000, one); /* base + 3 */
   fake_submit(1000, one); /* base + 4 */
   usleep(100000);
   CHECK(!hold_returned);
   set_event();
   const uint64_t until = os_time_get_nano() + UINT64_C(10000000000);
   while (!hold_returned && os_time_get_nano() < until)
      usleep(1000);
   CHECK(hold_returned && hold_ok);
   CHECK(bind_completed >= base + 2); /* what was published before the hold has run... */
   CHECK(bind_handed == 2);           /* ... and nothing published after it was handed over */
   /* while the hold lasts the GPU is given nothing: the queue is idle for the bind */
   usleep(100000);
   mtx_lock(&gpu_lock);
   CHECK(handed == 2 && gpu_completed == base + 2);
   mtx_unlock(&gpu_lock);
   fake_submit(1000, one); /* base + 5, published during the hold */
   usleep(50000);
   mtx_lock(&gpu_lock);
   CHECK(handed == 2);
   mtx_unlock(&gpu_lock);
   hold_release = true;
   thrd_join(holder, NULL);
   CHECK(wait_completed(base + 5, 10));
   mtx_lock(&gpu_lock);
   CHECK(handed == 5);
   for (unsigned i = 0; i < handed; i++)
      CHECK(handed_seq[i] == base + i + 1);
   mtx_unlock(&gpu_lock);
   /* an idle queue is held and released at once, and two holds are two */
   CHECK(radv_ps5_queue_hold(&the_queue));
   CHECK(radv_ps5_queue_hold(&the_queue));
   radv_ps5_queue_release(&the_queue);
   fake_submit(1000, one);
   usleep(50000);
   mtx_lock(&gpu_lock);
   CHECK(handed == 5);
   mtx_unlock(&gpu_lock);
   radv_ps5_queue_release(&the_queue);
   CHECK(wait_completed(base + 6, 10));
}

/* The first use of a tessellation factor ring rides on a submission: the submitter does not wait, the feeder makes the AGC calls once
 * every submission before it has completed and before it is handed over. */
static void
test_tess_ring_change(void)
{
   reset();
   const uint64_t base = the_queue.submitted_seq;
   mtx_lock(&gpu_lock);
   gate_seq = base + 2;
   mtx_unlock(&gpu_lock);
   struct submit_opts plain = {.parts = 1};
   fake_submit(1000, plain);
   fake_submit(1000, plain);
   struct submit_opts tf = {.parts = 1, .tf = true};
   fake_submit(1000, tf);   /* returned although the GPU is stuck behind submission base + 2 */
   fake_submit(1000, plain);
   usleep(100000);
   mtx_lock(&gpu_lock);
   CHECK(tf_calls == 0 && hs_calls == 0); /* not while submissions before it are incomplete */
   CHECK(handed == 2);
   mtx_unlock(&gpu_lock);
   set_event();
   CHECK(wait_completed(base + 4, 20));
   mtx_lock(&gpu_lock);
   CHECK(tf_calls == 1 && hs_calls == 1);
   CHECK(tf_completed_at_call >= base + 2); /* the GPU was idle: everything before had completed */
   CHECK(tf_handed_at_call == 2);           /* and nothing after had been handed over */
   CHECK(handed == 4);
   mtx_unlock(&gpu_lock);
}

/* AGC refuses a submission: the queue is lost, the submissions behind it are dropped, and the submitters were never held up. */
static void
test_agc_refuses(void)
{
   reset();
   const uint64_t base = the_queue.submitted_seq;
   mtx_lock(&gpu_lock);
   fail_seq = base + 3;
   mtx_unlock(&gpu_lock);
   struct app app = {.n = 10, .count = 1000, .opts = {.parts = 1}};
   app_body(&app);
   CHECK(app.returned == 10);
   CHECK(wait_completed(base + 2, 5));
   const uint64_t until = os_time_get_nano() + UINT64_C(5000000000);
   while (!__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE) && os_time_get_nano() < until)
      usleep(1000);
   CHECK(__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE));
   usleep(100000);
   mtx_lock(&gpu_lock);
   CHECK(handed == 2 && gpu_completed == base + 2);
   mtx_unlock(&gpu_lock);
}

int
main(void)
{
   mtx_init(&gpu_lock, mtx_plain);
   cnd_init(&gpu_cond);
   the_queue.ring.cpu = calloc(RADV_PS5_RING_WORDS, sizeof(uint32_t));
   the_queue.ring.bytes = (uint64_t)RADV_PS5_RING_WORDS * 4;
   the_queue.marker = &marker_word;
   CHECK(the_queue.ring.cpu);
   thrd_t gpu;
   CHECK(thrd_create(&gpu, gpu_body, NULL) == thrd_success);

   test_event_after_submit();
   test_event_after_submit_over_ring();
   test_event_after_submit_large();
   test_staging_keeps_sequence_order();
   test_event_after_submit_over_records();
   test_many_submitters();
   test_hold_orders_binds();
   test_tess_ring_change();
   test_agc_refuses();

   printf("radv-ps5-feeder: ok\n");
   return 0;
}
