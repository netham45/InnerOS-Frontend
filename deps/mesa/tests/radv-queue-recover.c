/* Patch 0142 host test: the queue recovery of the RADV PS5 winsys (radv_ps5_queue_recover.h), run for real.
 *
 * radv-queue-recover.py cuts out of the winsys sources: the ring and feeder code and the recovery of radv_ps5_cs.c (radv-ps5-ring.inc, radv-ps5-feeder.inc,
 * radv-ps5-recover.inc), the per-device lost registry of radv_ps5_prt.c and the guilty-device selection of radv_ps5_winsys.c (radv-ps5-guilty.inc, compiled as the console builds it),
 * and compiles this file against them. The AGC, the GPU and the queue's other services are the fakes below: a GPU that runs the submissions it is handed in order, writes each one's
 * completion into the marker the submission names, checks that the words it runs are still what was written (a ring range reused or freed would show), can be wedged (it takes nothing
 * and finishes nothing, as a hung GPU), reset, and made to finish old work late.
 *
 * Several devices submit from their own threads; a loss is injected in the middle of the submissions (AGC refuses one: the feeder marks the queue lost, as the console does), then:
 *   - the background recovery (armed by the loss) brings the queue back: a new ring and marker, the sequence numbers go on, the devices that had unfinished submissions are lost and
 *     the others are not and go on submitting; the words they submit after the loss are run intact;
 *   - the old ring and marker are kept (not freed, not reused) and what the GPU finishes late of the old work (words checked, old marker written) changes nothing;
 *   - a probe that does not land leaves the queue lost and the next attempt, after the GPU takes work again, recovers it; PS5WL_RADV_QUEUE_RECOVERY=0 changes nothing at all; a feeder that
 *     does not finish what was published makes the recovery give up; no more than RADV_PS5_RECOVER_MAX recoveries.
 *
 *    cc -O1 -Wall -Werror -pthread -I <winsys/ps5 dir> -I <dir of the .inc files> radv-queue-recover.c -o radv-queue-recover && ./radv-queue-recover */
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

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

#define RADV_PS5_MAX_IN_FLIGHT 4096
#define RADV_PS5_RING_BYTES (UINT64_C(16) << 20)
#define RADV_PS5_RING_WORDS ((uint32_t)(RADV_PS5_RING_BYTES / 4))
#define RADV_PS5_PAGE_BYTES UINT64_C(0x4000)
#define RADV_PS5_LARGE_BYTES UINT64_C(0x200000)
#define OS_TIMEOUT_INFINITE UINT64_MAX
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define align(v, a) (((v) + (a) - 1) & ~((a) - 1))
#define p_atomic_read(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define p_atomic_set(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
/* the test's timing: short drain wait and delays of the background recovery */
#define RADV_PS5_RECOVER_DRAIN_NS (UINT64_C(300) * 1000000)
#define RADV_PS5_RECOVER_DELAYS_MS {30, 60, 120}

typedef pthread_mutex_t simple_mtx_t;
#define SIMPLE_MTX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#define simple_mtx_lock(m) pthread_mutex_lock(m)
#define simple_mtx_unlock(m) pthread_mutex_unlock(m)

#include "radv_ps5_suspend.h"
#include "radv_ps5_queue_recover.h"

static uint64_t
os_time_get_nano(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void
radv_ps5_sleep_us(unsigned us)
{
   usleep(us);
}

void
radv_ps5_cpu_flush(const void *address, size_t bytes)
{
   (void)address; (void)bytes;
}

static struct {
   uint64_t backlog_waits, backlog_us_sum, backlog_us_max, sp_n, sp_us_max, sp_fail;
} ps5m_gq;
#define ps5m_add(p, v) __atomic_fetch_add((p), (v), __ATOMIC_RELAXED)
#define ps5m_max(p, v) do { uint64_t _v = (v); if (_v > __atomic_load_n((p), __ATOMIC_RELAXED)) __atomic_store_n((p), _v, __ATOMIC_RELAXED); } while (0)

/* The queue, its records and the winsys, with the fields and types of radv_ps5_winsys.h that the extracted code touches. */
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
struct radv_ps5_stall_record {
   uint64_t published_seq;
   uint32_t device_id;
};
struct radv_ps5_bo;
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
   uint64_t completed_seq;
   bool lost;
   volatile uint32_t *marker;
   struct radv_ps5_memory marker_memory;
   simple_mtx_t deferred_lock;
   struct radv_ps5_bo *deferred_first, *deferred_last;
   unsigned deferred_count;
   uint64_t deferred_bytes;
   uint64_t tess_factor_ring_va;
   uint32_t tess_factor_ring_size;
   bool hs_offchip_param_set;
   struct radv_ps5_stall_record stall[RADV_PS5_MAX_IN_FLIGHT];
};
struct radv_ps5_winsys {
   uint32_t telemetry_id;
   struct radv_ps5_queue *queue;
};
#define RADV_PS5_MAX_DEVICES 8
static simple_mtx_t radv_ps5_devices_lock = SIMPLE_MTX_INITIALIZER;
static struct radv_ps5_winsys *radv_ps5_devices[RADV_PS5_MAX_DEVICES];

/* radv_ps5_winsys.h */
bool radv_ps5_queue_hold(struct radv_ps5_queue *queue);
void radv_ps5_queue_release(struct radv_ps5_queue *queue);
struct radv_ps5_queue *radv_ps5_queue_get(void);
void radv_ps5_device_lost_mark(const void *device);
bool radv_ps5_device_lost_test(const void *device);
void radv_ps5_device_lost_forget(const void *device);
int radv_ps5_read_gpu_clock_probe(void);

static struct radv_ps5_queue the_queue = {.submit_lock = PTHREAD_MUTEX_INITIALIZER, .deferred_lock = PTHREAD_MUTEX_INITIALIZER};

/* ---- memory: every allocation is tracked; a freed pointer is remembered so a freed old ring would show */
static unsigned mem_live;
static void *freed_ptrs[64];
static unsigned freed_n;
static simple_mtx_t mem_lock = PTHREAD_MUTEX_INITIALIZER;

bool
radv_ps5_memory_alloc(uint64_t bytes, uint64_t alignment, bool window32, struct radv_ps5_memory *out)
{
   (void)alignment; (void)window32;
   out->cpu = malloc(bytes);
   if (!out->cpu)
      return false;
   memset(out->cpu, 0, bytes > 65536 ? 65536 : bytes);
   out->bytes = bytes;
   out->physical = 1;
   pthread_mutex_lock(&mem_lock);
   mem_live++;
   pthread_mutex_unlock(&mem_lock);
   return true;
}

void
radv_ps5_memory_free(struct radv_ps5_memory *memory)
{
   if (memory->cpu) {
      pthread_mutex_lock(&mem_lock);
      if (freed_n < 64)
         freed_ptrs[freed_n++] = memory->cpu;
      mem_live--;
      pthread_mutex_unlock(&mem_lock);
      free(memory->cpu);
   }
   memory->cpu = NULL;
}

static bool
was_freed(const void *p)
{
   pthread_mutex_lock(&mem_lock);
   bool freed = false;
   for (unsigned i = 0; i < freed_n; i++)
      freed |= freed_ptrs[i] == p;
   pthread_mutex_unlock(&mem_lock);
   return freed;
}

/* ---- the fake GPU: runs what AGC was handed, in order, writing each completion into the marker the submission names */
static mtx_t gpu_lock;
static cnd_t gpu_cond;
struct handed_job {
   uint64_t seq;
   const uint32_t *words;
   uint32_t count;
   volatile uint32_t *marker;
};
static struct handed_job gpu_fifo[16384];
static unsigned gpu_put, gpu_get;
static bool gpu_wedged;            /* a hung GPU: it runs nothing more, takes work and finishes none */
static unsigned words_checked;
static unsigned stale_run;         /* jobs run whose marker is not the queue's current one: old work finishing late */

static void
run_job(const struct handed_job *job)
{
   CHECK(job->words[0] == (uint32_t)job->seq);
   CHECK(job->words[job->count - 1] == (uint32_t)job->seq * 7u);
   words_checked++;
   if (job->marker != the_queue.marker)
      stale_run++;
   *job->marker = (uint32_t)job->seq;
}

static int
gpu_body(void *unused)
{
   (void)unused;
   mtx_lock(&gpu_lock);
   for (;;) {
      while (gpu_get == gpu_put || gpu_wedged)
         cnd_wait(&gpu_cond, &gpu_lock);
      run_job(&gpu_fifo[gpu_get++ % 16384]);
      cnd_broadcast(&gpu_cond);
   }
   return 0;
}

int
radv_ps5_submit(uint32_t *words, uint32_t count, volatile uint32_t *marker, uint32_t marker_value)
{
   mtx_lock(&gpu_lock);
   gpu_fifo[gpu_put++ % 16384] = (struct handed_job){marker_value, words, count, marker};
   cnd_broadcast(&gpu_cond);
   mtx_unlock(&gpu_lock);
   return 0;
}

int radv_ps5_submit_part(uint32_t *words, uint32_t count) { (void)words; (void)count; return 0; }
int radv_ps5_suspend_point(void) { return 0; }
void radv_ps5_kick_urgent_hint(void) {}
int radv_ps5_set_tess_factor_ring(uint64_t va, uint32_t size) { (void)va; (void)size; return 0; }
int radv_ps5_set_hs_offchip_param(uint32_t granularity, uint32_t buffering) { (void)granularity; (void)buffering; return 0; }

/* The probe packet: it lands when the GPU is not wedged. */
uint64_t
radv_ps5_read_gpu_clock(void)
{
   mtx_lock(&gpu_lock);
   const bool ok = !gpu_wedged;
   mtx_unlock(&gpu_lock);
   return ok ? 12345 : 0;
}

void radv_ps5_queue_mark_lost(struct radv_ps5_queue *queue);

/* As radv_ps5_winsys.c: the marker holds the low 32 bits of the newest sequence the GPU has run. */
uint64_t
radv_ps5_queue_poll(struct radv_ps5_queue *queue)
{
   const uint32_t marker = *queue->marker;
   const uint64_t submitted = p_atomic_read(&queue->submitted_seq);
   const uint64_t completed = submitted - (uint32_t)((uint32_t)submitted - marker);
   uint64_t known = p_atomic_read(&queue->completed_seq);
   while (completed > known) {
      uint64_t seen = known;
      if (__atomic_compare_exchange_n(&queue->completed_seq, &seen, completed, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
         known = completed;
         break;
      }
      known = seen;
   }
   return known;
}

/* Waits for the GPU to reach seq. As the winsys: a marker that makes no progress for the stall time (150 ms here, 10 s there) marks the queue lost; false when the queue is lost. */
bool
radv_ps5_queue_wait_seq(struct radv_ps5_queue *queue, uint64_t seq, uint64_t abs_timeout_ns)
{
   (void)abs_timeout_ns;
   uint64_t last = radv_ps5_queue_poll(queue);
   uint64_t progress_at = os_time_get_nano();
   const uint64_t until = progress_at + UINT64_C(5000000000);
   for (;;) {
      const uint64_t completed = radv_ps5_queue_poll(queue);
      if (completed >= seq)
         return true;
      if (__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE))
         return false;
      const uint64_t now = os_time_get_nano();
      if (completed != last) {
         last = completed;
         progress_at = now;
      } else if (now - progress_at > UINT64_C(150000000)) {
         radv_ps5_queue_mark_lost(queue);
         return false;
      }
      if (now > until)
         return false;
      usleep(500);
   }
}

void
radv_ps5_queue_mark_lost(struct radv_ps5_queue *queue)
{
   __atomic_store_n(&queue->lost, true, __ATOMIC_RELEASE);
   radv_ps5_queue_recovery_arm(queue);          /* as radv_ps5_winsys.c */
}

static int gpu_lost_sticky = 1;
void radv_ps5_gpu_lost_clear(void) { gpu_lost_sticky = 0; }

struct radv_ps5_queue *radv_ps5_queue_get(void) { return &the_queue; }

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
#include "radv-ps5-device-lost.inc"
#define __PROSPERO__ 1
#include "radv-ps5-guilty.inc"
#undef __PROSPERO__
#include "radv-ps5-recover.inc"

/* ---- a device: what radv_ps5_cs_submit does once a submission is planned, under submit_lock, for the device `dev` */
#define DEVICES 4
static struct radv_ps5_winsys devices[DEVICES];

static int
device_submit(unsigned dev, uint32_t count, uint64_t *seq_out)
{
   struct radv_ps5_queue *const queue = &the_queue;
   if (radv_ps5_device_lost_test(&devices[dev]))
      return -4;
   simple_mtx_lock(&queue->submit_lock);
   if (__atomic_load_n(&queue->lost, __ATOMIC_ACQUIRE)) {
      simple_mtx_unlock(&queue->submit_lock);
      return -4;
   }
   const uint64_t seq = queue->submitted_seq + 1;
   queue->submitted_seq = seq;
   bool staged = false;
   uint32_t *const words = radv_ps5_queue_place(queue, count, seq, &staged);
   CHECK(words);
   words[0] = (uint32_t)seq;
   words[count - 1] = (uint32_t)seq * 7u;
   queue->stall[seq % RADV_PS5_MAX_IN_FLIGHT] = (struct radv_ps5_stall_record){.published_seq = seq, .device_id = devices[dev].telemetry_id};
   struct radv_ps5_job *const job = malloc(sizeof(*job) + sizeof(uint32_t));
   CHECK(job);
   job->starts[0] = 0;
   job->parts = 1;
   job->count = count;
   job->urgent = false;
   job->staged = staged ? words : NULL;
   job->set_tf_ring = job->set_hs_offchip = false;
   job->issue = (struct radv_ps5_issue){.words = staged ? NULL : words, .seq = seq, .marker = queue->marker};
   radv_ps5_feeder_publish(queue, job);
   simple_mtx_unlock(&queue->submit_lock);
   if (seq_out)
      *seq_out = seq;
   return 0;
}

static bool
wait_completed(uint64_t seq, unsigned millis)
{
   const uint64_t until = os_time_get_nano() + (uint64_t)millis * 1000000u;
   while (radv_ps5_queue_poll(&the_queue) < seq) {
      if (os_time_get_nano() > until) {
         fprintf(stderr, "wait_completed(%" PRIu64 ") timed out: completed=%" PRIu64 " submitted=%" PRIu64 " lost=%d feeder=%" PRIu64 "/%" PRIu64 " fifo=%u/%u wedged=%d marker=%u\n", seq,
                 radv_ps5_queue_poll(&the_queue), the_queue.submitted_seq, the_queue.lost, radv_ps5_feeder.finished, radv_ps5_feeder.published, gpu_get, gpu_put, gpu_wedged, *the_queue.marker);
         return false;
      }
      usleep(500);
   }
   return true;
}

static bool
wait_lost(bool lost, unsigned millis)
{
   const uint64_t until = os_time_get_nano() + (uint64_t)millis * 1000000u;
   while (__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE) != lost) {
      if (os_time_get_nano() > until)
         return false;
      usleep(500);
   }
   return true;
}

struct app {
   unsigned dev;
   volatile bool stop, pause, paused;
   volatile unsigned ok, refused;
   volatile uint64_t ok_after_loss;   /* submissions accepted after a refusal */
   volatile bool saw_loss;
};
static struct app apps[DEVICES];

static int
app_body(void *arg)
{
   struct app *const app = arg;
   unsigned i = 0;
   while (!app->stop) {
      if (app->pause) {
         app->paused = true;
         usleep(500);
         continue;
      }
      app->paused = false;
      if (the_queue.submitted_seq - radv_ps5_queue_poll(&the_queue) > 200 && !__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE)) {
         usleep(300);   /* a bounded backlog, as an application that waits for its frames */
         continue;
      }
      uint64_t seq;
      const int rc = device_submit(app->dev, 64 + (i++ % 7) * 32, &seq);
      if (rc == 0) {
         app->ok++;
         if (app->saw_loss)
            app->ok_after_loss++;
      } else {
         app->refused++;
         app->saw_loss = true;
         usleep(300);
      }
      if ((i & 7) == 0)
         usleep(200);   /* give the GPU thread time */
   }
   return 0;
}

static void
wedge(bool on)
{
   mtx_lock(&gpu_lock);
   gpu_wedged = on;
   cnd_broadcast(&gpu_cond);
   mtx_unlock(&gpu_lock);
}

static void
pause_apps(bool devs[DEVICES], bool on)
{
   for (unsigned i = 0; i < DEVICES; i++)
      if (devs[i])
         apps[i].pause = on;
   for (unsigned i = 0; i < DEVICES; i++)
      while (devs[i] && on && !apps[i].paused)
         usleep(200);
}

int
main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   mtx_init(&gpu_lock, mtx_plain);
   cnd_init(&gpu_cond);
   thrd_t gpu;
   CHECK(thrd_create(&gpu, gpu_body, NULL) == thrd_success);
   CHECK(radv_ps5_memory_alloc(RADV_PS5_RING_BYTES, RADV_PS5_LARGE_BYTES, true, &the_queue.ring));
   CHECK(radv_ps5_memory_alloc(RADV_PS5_PAGE_BYTES, RADV_PS5_PAGE_BYTES, true, &the_queue.marker_memory));
   the_queue.marker = (volatile uint32_t *)the_queue.marker_memory.cpu;
   for (unsigned i = 0; i < DEVICES; i++) {
      devices[i] = (struct radv_ps5_winsys){.telemetry_id = 100 + i, .queue = &the_queue};
      radv_ps5_devices[i] = &devices[i];
   }
   unsetenv("PS5WL_RADV_QUEUE_RECOVERY");
   const uint8_t *const ring0 = the_queue.ring.cpu;
   const volatile uint32_t *const marker0 = the_queue.marker;

   /* ---- 0. the normal path: nothing lost, recover is a no-op, the ring and marker are the ones the queue started with */
   CHECK(radv_ps5_queue_recover(&the_queue));
   CHECK(ps5wl_radv_queue_lost() == 0 && ps5wl_radv_queue_generation() == 0 && ps5wl_radv_queue_recover() == 1);
   uint64_t seq;
   CHECK(device_submit(0, 100, &seq) == 0);
   CHECK(wait_completed(seq, 2000));
   CHECK(the_queue.ring.cpu == ring0 && the_queue.marker == marker0 && gpu_lost_sticky == 1);
   puts("normal path: untouched (no recovery, same ring and marker)");

   /* ---- 1. four devices submit; devices 2 and 3 go quiet with nothing in flight; the GPU wedges; 0 and 1 keep submitting into it; AGC refuses one submission: the stall check marks the queue
    * lost mid-submit. The background recovery swaps the ring and marker and marks the devices with unfinished submissions (0 and 1) lost; its probe does not land (the GPU is wedged) so the
    * queue stays lost; then the GPU takes work again: it runs the old submissions late (their words are checked, they write the OLD marker), and the next attempt's probe lands. */
   for (unsigned i = 0; i < DEVICES; i++) {
      apps[i].dev = i;
      thrd_t t;
      CHECK(thrd_create(&t, app_body, &apps[i]) == thrd_success);
      thrd_detach(t);
   }
   while (the_queue.submitted_seq < 300)
      usleep(500);
   bool quiet[DEVICES] = {false, false, true, true};
   pause_apps(quiet, true);
   CHECK(wait_completed(the_queue.submitted_seq, 3000));            /* 2 and 3 have nothing in flight; 0 and 1 go on */
   wedge(true);                                                     /* 0 and 1 go on submitting into the wedged GPU: the first two are handed, the rest wait */
   CHECK(wait_lost(true, 5000));                                    /* the feeder waits for the wedged GPU, the marker does not move: the queue is lost, mid-submit */
   usleep(50000);                                                   /* the first background attempt (30 ms): it swaps, its probe does not land */
   CHECK(__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE) && ps5wl_radv_queue_generation() == 0 && gpu_lost_sticky == 1);
   CHECK(the_queue.ring.cpu != ring0 && the_queue.marker != marker0);               /* swapped once */
   CHECK(!was_freed(ring0) && !was_freed((const void *)marker0));                  /* the old ring and marker are kept, not freed */
   CHECK(radv_ps5_device_lost_test(&devices[0]) && radv_ps5_device_lost_test(&devices[1]));   /* unfinished submissions: guilty */
   CHECK(!radv_ps5_device_lost_test(&devices[2]) && !radv_ps5_device_lost_test(&devices[3])); /* nothing in flight: innocent */
   const uint64_t swapped_seq = the_queue.submitted_seq;
   const unsigned stale_before = stale_run;
   wedge(false);                                                    /* the GPU takes work again: old submissions finish late */
   CHECK(wait_lost(false, 5000));
   CHECK(ps5wl_radv_queue_generation() == 1 && gpu_lost_sticky == 0);
   CHECK(the_queue.submitted_seq >= swapped_seq);                    /* the sequence goes on */
   CHECK(stale_run > stale_before);                                 /* the old work ran, from the old ring (words intact), into the old marker */
   const unsigned swaps_after_first = radv_ps5_recover_swaps;
   CHECK(swaps_after_first == 1);                                   /* the failed probe did not swap again */
   puts("mid-submit loss with a wedged GPU: ring and marker swapped once, old ring kept, guilty devices lost, innocent ones not, probe retried until it landed");

   /* the innocent devices submit again and everything they submit completes, in order, intact; the guilty ones are refused */
   const unsigned ok2 = apps[2].ok, ok3 = apps[3].ok;
   pause_apps(quiet, false);
   usleep(300000);
   CHECK(apps[2].ok > ok2 + 20 && apps[3].ok > ok3 + 20);
   CHECK(device_submit(0, 100, NULL) == -4 && device_submit(1, 100, NULL) == -4);
   apps[0].stop = apps[1].stop = true;
   const uint64_t newest = the_queue.submitted_seq;
   CHECK(wait_completed(newest, 3000));
   const unsigned checked = words_checked;
   usleep(50000);
   CHECK(words_checked >= checked);
   puts("innocent devices submit and complete after the recovery; the guilty are refused");

   /* ---- 2. the old marker belongs to the old queue: a late write of it does not move the new one */
   const uint64_t done_now = radv_ps5_queue_poll(&the_queue);
   *(volatile uint32_t *)marker0 = (uint32_t)(done_now + 1000);
   CHECK(radv_ps5_queue_poll(&the_queue) == done_now);
   puts("a write of the old marker changes nothing");

   /* ---- 3. the kill switch: PS5WL_RADV_QUEUE_RECOVERY=0 changes nothing at all */
   apps[2].stop = apps[3].stop = true;
   usleep(50000);
   CHECK(wait_completed(the_queue.submitted_seq, 3000));            /* nothing in flight: the next loss has no guilty device */
   setenv("PS5WL_RADV_QUEUE_RECOVERY", "0", 1);
   const uint8_t *const ring1 = the_queue.ring.cpu;
   radv_ps5_queue_mark_lost(&the_queue);
   usleep(300000);                                                  /* the arm must not start a recovery */
   CHECK(__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE) && !radv_ps5_queue_recover(&the_queue) && ps5wl_radv_queue_recover() == 0);
   CHECK(the_queue.ring.cpu == ring1 && ps5wl_radv_queue_generation() == 1 && ps5wl_radv_queue_lost() == 1 && radv_ps5_recover_swaps == 1);
   puts("kill switch: the queue stays lost, nothing swapped");
   unsetenv("PS5WL_RADV_QUEUE_RECOVERY");

   /* ---- 4. a feeder that has not finished what was published: the recovery gives up, nothing swapped */
   __atomic_fetch_add(&radv_ps5_feeder.published, 1, __ATOMIC_RELEASE);
   CHECK(!radv_ps5_queue_recover(&the_queue));
   CHECK(the_queue.ring.cpu == ring1 && radv_ps5_recover_swaps == 1);
   CHECK(!was_freed(ring0) && !was_freed((const void *)marker0));    /* the ring it had taken is still there for the next attempt */
   __atomic_fetch_add(&radv_ps5_feeder.finished, 1, __ATOMIC_RELEASE);
   puts("feeder busy: gives up after the drain time, nothing swapped");

   /* ---- 5. the queue recovers when asked (the compositor's call), on the ring and marker the first recovery put aside: no more memory ... */
   const unsigned live = mem_live;
   CHECK(ps5wl_radv_queue_recover() == 1 && ps5wl_radv_queue_generation() == 2 && !ps5wl_radv_queue_lost());
   CHECK(the_queue.ring.cpu == ring0 && the_queue.marker == marker0 && mem_live == live);
   {
      const int rc = device_submit(2, 100, &seq);   /* device 2 had nothing in flight: it goes on */
      if (rc != 0)
         fprintf(stderr, "device 2 refused: rc=%d lost_dev=%d lost_queue=%d\n", rc, radv_ps5_device_lost_test(&devices[2]), the_queue.lost);
      CHECK(rc == 0 && wait_completed(seq, 3000));
   }
   /* ... a third time ... */
   radv_ps5_queue_mark_lost(&the_queue);
   CHECK(wait_lost(false, 5000) && ps5wl_radv_queue_generation() == 3 && radv_ps5_recover_swaps == 3);
   CHECK(the_queue.ring.cpu == ring1 && mem_live == live);
   /* ... and no more than RADV_PS5_RECOVER_MAX swaps: the fourth loss stays lost */
   radv_ps5_queue_mark_lost(&the_queue);
   usleep(500000);
   CHECK(__atomic_load_n(&the_queue.lost, __ATOMIC_ACQUIRE) && !radv_ps5_queue_recover(&the_queue) && ps5wl_radv_queue_generation() == 3 && radv_ps5_recover_swaps == 3);
   puts("recoveries are bounded: the fourth loss stays lost");
   puts("RADV_QUEUE_RECOVER PASS");
   return 0;
}
