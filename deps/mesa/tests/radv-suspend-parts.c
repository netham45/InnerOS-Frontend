/* Patch 0087 host test: how a submission is cut into AGC submissions and when the suspend points are made (radv_ps5_suspend.h, which
 * radv_ps5_cs.c runs its submissions through), with a fake AGC that records the calls.
 *
 * Run the full ordered Mesa prepare first, then from the frontend root:
 *    cc -O1 -Wall -Werror -I build/mesa/sources/mesa-26.2.0/src/amd/vulkan/winsys/ps5 \
 *       deps/mesa/tests/radv-suspend-parts.c -o build/host/radv-suspend-parts && build/host/radv-suspend-parts
 * (deps/mesa/tests/radv-suspend-parts.py does that and also checks the wiring in the winsys sources.) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_suspend.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

/* The submission's constants in radv_ps5_cs.c. */
#define SUBMIT_MAX_DW ((1u << 20) - 64)
#define COMPLETION_WORDS 8u
#define ROOM (SUBMIT_MAX_DW - COMPLETION_WORDS)

/* radv_ps5_cs.c as it was before the patch, for the one case that must not change: the planning loop with a soft room of the hard room. */
struct old_plan {
   uint32_t count, fill, largest;
   unsigned parts;
   bool too_large;
};

static void
old_plan_run(struct old_plan *p, uint32_t preamble, const uint32_t *units, unsigned n, bool *starts)
{
   const uint32_t room = ROOM;
   p->count = preamble + COMPLETION_WORDS;
   p->fill = preamble;
   p->largest = 0;
   p->parts = 1;
   p->too_large = false;
   for (unsigned u = 0; u < n; u++) {
      starts[u] = false;
      if (preamble + units[u] > room)
         p->too_large = true;
      if (p->fill > preamble && p->fill + units[u] > room) {
         starts[u] = true;
         if (p->fill > p->largest)
            p->largest = p->fill;
         p->parts++;
         p->count += RADV_PS5_PART_TAIL_DW + preamble;
         p->fill = preamble;
      }
      p->fill += units[u];
      p->count += units[u];
   }
}

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t
rnd(uint32_t bound)
{
   rng ^= rng << 13;
   rng ^= rng >> 7;
   rng ^= rng << 17;
   return (uint32_t)(rng % bound);
}

static unsigned
plan_run(struct radv_ps5_part_plan *plan, uint32_t preamble, uint32_t soft, const uint32_t *units, unsigned n, bool *starts)
{
   radv_ps5_part_plan_init(plan, preamble, COMPLETION_WORDS, ROOM, soft);
   unsigned flagged = 0;
   for (unsigned u = 0; u < n; u++) {
      starts[u] = radv_ps5_part_plan_add(plan, units[u]);
      flagged += starts[u];
   }
   return flagged;
}

static void
test_plan_basic(void)
{
   bool starts[16];
   struct radv_ps5_part_plan plan;

   /* nothing to cut: one part, preamble + words + completion */
   const uint32_t small[] = {1000, 2000, 3000};
   CHECK(plan_run(&plan, 100, RADV_PS5_SUSPEND_PART_DW, small, 3, starts) == 0);
   CHECK(plan.parts == 1 && plan.count == 100 + 6000 + COMPLETION_WORDS && !plan.too_large);

   /* three command buffers of 30 Kwords: two fit one part, the third starts the next (and repeats the preamble) */
   const uint32_t three[] = {30000, 30000, 30000};
   CHECK(plan_run(&plan, 100, RADV_PS5_SUSPEND_PART_DW, three, 3, starts) == 1);
   CHECK(!starts[0] && !starts[1] && starts[2]);
   CHECK(plan.parts == 2 && plan.count == 100 + 90000 + RADV_PS5_PART_TAIL_DW + 100 + COMPLETION_WORDS);
   CHECK(plan.largest == 100 + 60000 && plan.fill == 100 + 30000);

   /* a unit that fills the room by itself is a part of its own and never split */
   const uint32_t big[] = {100000, 100000, 10};
   CHECK(plan_run(&plan, 100, RADV_PS5_SUSPEND_PART_DW, big, 3, starts) == 2);
   CHECK(!starts[0] && starts[1] && starts[2]);
   CHECK(plan.parts == 3 && !plan.too_large);

   /* the first unit never starts a part, however big, and nothing after an empty part is split off it */
   const uint32_t first[] = {RADV_PS5_SUSPEND_PART_DW * 3};
   CHECK(plan_run(&plan, 100, RADV_PS5_SUSPEND_PART_DW, first, 1, starts) == 0);
   CHECK(plan.parts == 1);

   /* a heavy frame: 349,089 words in 5 command buffers is five parts, each about the size the system waits for */
   const uint32_t frame[] = {72000, 66000, 70000, 68089, 73000};
   CHECK(plan_run(&plan, 120, RADV_PS5_SUSPEND_PART_DW, frame, 5, starts) == 4);
   CHECK(plan.parts == 5);

   /* a unit larger than one AGC submission can carry is refused, the soft room notwithstanding */
   const uint32_t huge[] = {ROOM};
   plan_run(&plan, 100, RADV_PS5_SUSPEND_PART_DW, huge, 1, starts);
   CHECK(plan.too_large);
   const uint32_t fits[] = {ROOM - 100};
   plan_run(&plan, 100, RADV_PS5_SUSPEND_PART_DW, fits, 1, starts);
   CHECK(!plan.too_large);

   /* soft rooms above the hard room are the hard room */
   radv_ps5_part_plan_init(&plan, 100, COMPLETION_WORDS, ROOM, ~0u);
   CHECK(plan.soft_room == ROOM);
}

static void
test_plan_matches_old_when_soft_is_hard(void)
{
   for (unsigned round = 0; round < 20000; round++) {
      uint32_t units[24];
      bool a[24], b[24];
      const unsigned n = 1 + rnd(24);
      const uint32_t preamble = 16 + rnd(600);
      for (unsigned u = 0; u < n; u++)
         units[u] = rnd(4) == 0 ? rnd(ROOM) : 1 + rnd(80000);
      struct old_plan old;
      struct radv_ps5_part_plan plan;
      old_plan_run(&old, preamble, units, n, a);
      plan_run(&plan, preamble, ROOM, units, n, b);
      CHECK(!memcmp(a, b, n * sizeof(bool)));
      CHECK(plan.count == old.count && plan.fill == old.fill && plan.largest == old.largest && plan.parts == old.parts &&
            plan.too_large == old.too_large);
   }
}

static void
test_plan_properties(void)
{
   for (unsigned round = 0; round < 20000; round++) {
      uint32_t units[24];
      bool starts[24];
      const unsigned n = 1 + rnd(24);
      const uint32_t preamble = 16 + rnd(600);
      uint32_t total = 0;
      for (unsigned u = 0; u < n; u++) {
         units[u] = 1 + rnd(150000);
         total += units[u];
      }
      struct radv_ps5_part_plan plan;
      plan_run(&plan, preamble, RADV_PS5_SUSPEND_PART_DW, units, n, starts);
      CHECK(!starts[0]);
      /* every part is within the soft room, unless it is one unit; the words add up */
      uint32_t fill = preamble, words_in_part = 0, sum = preamble + COMPLETION_WORDS;
      unsigned parts = 1, units_in_part = 0;
      for (unsigned u = 0; u < n; u++) {
         if (starts[u]) {
            CHECK(units_in_part >= 1);
            parts++;
            fill = preamble;
            units_in_part = 0;
            sum += RADV_PS5_PART_TAIL_DW + preamble;
            words_in_part = 0;
         }
         fill += units[u];
         words_in_part += units[u];
         units_in_part++;
         sum += units[u];
         CHECK(units_in_part == 1 || fill <= RADV_PS5_SUSPEND_PART_DW);
      }
      CHECK(parts == plan.parts && sum == plan.count &&
            sum == preamble * parts + total + COMPLETION_WORDS + RADV_PS5_PART_TAIL_DW * (parts - 1));
      (void)words_in_part;
      /* a unit goes to the next part only when it would not fit in this one */
      fill = preamble;
      for (unsigned u = 0; u < n; u++) {
         if (starts[u]) {
            CHECK(fill + units[u] > RADV_PS5_SUSPEND_PART_DW);
            fill = preamble;
         }
         fill += units[u];
      }
   }
}

/* The fake AGC: a log of the calls it was made, in order. */
struct fake {
   char log[512];
   unsigned log_len;
   unsigned submits, suspends;
   unsigned refuse_at;          /* part AGC refuses, or ~0 */
   unsigned suspend_result;     /* what the fake suspend point returns */
   uint32_t covered_end;        /* the end of the last part made */
   bool contiguous;
   unsigned parts_seen;
};

static void
note(struct fake *f, char kind, unsigned part)
{
   f->log_len += snprintf(f->log + f->log_len, sizeof(f->log) - f->log_len, "%c%u ", kind, part);
}

static int
fake_submit(void *user, unsigned part, unsigned parts, uint32_t start, uint32_t end)
{
   struct fake *f = user;
   note(f, 'S', part);
   f->submits++;
   f->parts_seen = parts;
   if (start != f->covered_end || end <= start)
      f->contiguous = false;
   f->covered_end = end;
   return part == f->refuse_at ? (int)0x80d11000 : 0;
}

static void
fake_suspend(void *user, unsigned part)
{
   struct fake *f = user;
   note(f, 'P', part);
   f->suspends++;
}

static const struct radv_ps5_agc_ops fake_ops = {.submit = fake_submit, .suspend_point = fake_suspend};

static void
fake_init(struct fake *f)
{
   memset(f, 0, sizeof(*f));
   f->refuse_at = ~0u;
   f->contiguous = true;
}

static void
test_cadence(void)
{
   struct fake f;
   unsigned issued;

   /* one part: no suspend point of ours (the kick thread's follows it) */
   fake_init(&f);
   const uint32_t one[] = {0};
   CHECK(radv_ps5_issue_parts(&fake_ops, &f, one, 1, 5000, &issued) == 0);
   CHECK(!strcmp(f.log, "S0 ") && issued == 1 && f.covered_end == 5000 && f.contiguous);

   /* n parts: a suspend point after every part but the last, in order, the parts adjoining */
   fake_init(&f);
   const uint32_t four[] = {0, 70000, 140000, 210000};
   CHECK(radv_ps5_issue_parts(&fake_ops, &f, four, 4, 280000, &issued) == 0);
   CHECK(!strcmp(f.log, "S0 P0 S1 P1 S2 P2 S3 ") && issued == 4 && f.suspends == 3 && f.covered_end == 280000 && f.contiguous);

   /* a refused part ends the submission: nothing after it, no suspend point for it */
   fake_init(&f);
   f.refuse_at = 2;
   CHECK(radv_ps5_issue_parts(&fake_ops, &f, four, 4, 280000, &issued) == (int)0x80d11000);
   CHECK(!strcmp(f.log, "S0 P0 S1 P1 S2 ") && issued == 2);

   /* the first part refused */
   fake_init(&f);
   f.refuse_at = 0;
   CHECK(radv_ps5_issue_parts(&fake_ops, &f, four, 4, 280000, &issued) != 0);
   CHECK(!strcmp(f.log, "S0 ") && issued == 0);

   /* the last part refused: the suspend points before it were made all the same */
   fake_init(&f);
   f.refuse_at = 3;
   CHECK(radv_ps5_issue_parts(&fake_ops, &f, four, 4, 280000, &issued) != 0);
   CHECK(!strcmp(f.log, "S0 P0 S1 P1 S2 P2 S3 ") && issued == 3);
}

/* Plan and issue together, as the winsys does: the AGC calls of a heavy frame. */
static void
test_frame(void)
{
   const uint32_t units[] = {72000, 66000, 70000, 68089, 73000};
   bool starts[5];
   struct radv_ps5_part_plan plan;
   plan_run(&plan, 120, RADV_PS5_SUSPEND_PART_DW, units, 5, starts);
   uint32_t part_starts[8];
   unsigned parts = 1;
   uint32_t at = 120;
   part_starts[0] = 0;
   for (unsigned u = 0; u < 5; u++) {
      if (starts[u]) {
         at += RADV_PS5_PART_TAIL_DW;
         part_starts[parts++] = at;
         at += 120;
      }
      at += units[u];
   }
   CHECK(parts == plan.parts && at + COMPLETION_WORDS == plan.count);
   struct fake f;
   fake_init(&f);
   unsigned issued;
   CHECK(radv_ps5_issue_parts(&fake_ops, &f, part_starts, parts, plan.count, &issued) == 0);
   CHECK(!strcmp(f.log, "S0 P0 S1 P1 S2 P2 S3 P3 S4 ") && f.covered_end == plan.count && f.contiguous);
}

static void
test_backlog(void)
{
   const uint32_t cap = RADV_PS5_BACKLOG_MAX_DW;
   /* nothing in flight: a submission goes ahead however large */
   CHECK(!radv_ps5_backlog_must_wait(0, 5u * cap, 0, cap));
   /* in flight: it fits up to the cap, and waits above it */
   CHECK(!radv_ps5_backlog_must_wait(100000, cap - 100000, 1, cap));
   CHECK(radv_ps5_backlog_must_wait(100000, cap - 100000 + 1, 1, cap));
   CHECK(radv_ps5_backlog_must_wait(cap, 1, 1, cap));
   /* 64-bit sums do not wrap */
   CHECK(radv_ps5_backlog_must_wait(UINT64_C(1) << 33, 1, 3, cap));

   /* A submitter and a GPU that runs words in order: the words behind the newest suspend point never exceed the cap, but for the
    * submission that comes in on an empty queue, however many submissions come. */
   uint64_t in_flight_words = 0;
   unsigned in_flight_count = 0;
   uint32_t fifo[4096];
   unsigned first = 0;
   uint64_t worst = 0;
   unsigned waits = 0;
   for (unsigned round = 0; round < 100000; round++) {
      const uint32_t count = rnd(8) == 0 ? 349089 : 1 + rnd(60000);
      /* the GPU may have finished some */
      while (in_flight_count && rnd(3) == 0) {
         in_flight_words -= fifo[first++ % 4096];
         in_flight_count--;
      }
      while (radv_ps5_backlog_must_wait(in_flight_words, count, in_flight_count, cap)) {
         /* wait for the oldest */
         in_flight_words -= fifo[first++ % 4096];
         in_flight_count--;
         waits++;
      }
      fifo[(first + in_flight_count) % 4096] = count;
      in_flight_count++;
      in_flight_words += count;
      const uint64_t others = in_flight_words - count;
      if (in_flight_count > 1 && in_flight_words > worst)
         worst = in_flight_words;
      CHECK(others + count <= cap || in_flight_count == 1);
   }
   CHECK(worst <= cap);
   CHECK(waits > 0);
}

/* The throughput cost of RADV_PS5_HW_SUBMISSION_LIMIT, in a model of the software queue: the submitter publishes without ever
 * waiting; the feeder hands submission i to AGC once it is published and fewer than `limit` handed ones are incomplete
 * (radv_ps5_feed_decide), asking for the suspend point at once whenever it has to wait; otherwise the kick thread's cadence applies
 * (a suspend point once RADV_PS5_KICK_INTERVAL_NS after the last, at once for a drained queue); the GPU runs submissions in order
 * once a suspend point made them visible. Times in microseconds. */
#define SIM_MAX 4096
#define SIM_NONE UINT64_MAX
struct sim {
   uint64_t makespan;     /* when the last submission completed */
   uint64_t behind_max;   /* the most a newcomer's work waited behind our earlier submissions (visible to the GPU, not yet run) */
   unsigned depth_max;    /* the most submissions handed to AGC and incomplete at once */
};

static struct sim
sim_queue(unsigned limit, const uint32_t *cpu, const uint32_t *gpu, unsigned n)
{
   const uint64_t kick_iv = RADV_PS5_KICK_INTERVAL_NS / 1000;
   uint64_t issue_t[SIM_MAX], start[SIM_MAX], done[SIM_MAX];
   unsigned pending_first = 0, pending_end = 0; /* handed to AGC, not yet visible to the GPU */
   uint64_t pending_kt = SIM_NONE, last_kick = 0, gpu_free = 0, feeder_t = 0, p = 0;
   struct sim r = {0, 0, 0};
   unsigned oldest = 0; /* the first handed submission that is not known complete */

#define FIRE(at) do { \
      for (unsigned j = pending_first; j < pending_end; j++) { \
         start[j] = gpu_free > (at) ? gpu_free : (at); \
         done[j] = start[j] + gpu[j]; \
         gpu_free = done[j]; \
         const uint64_t vis = (at) > issue_t[j] ? (at) : issue_t[j]; \
         if (start[j] - vis > r.behind_max) \
            r.behind_max = start[j] - vis; \
      } \
      pending_first = pending_end; \
      last_kick = (at); \
      pending_kt = SIM_NONE; \
   } while (0)

   for (unsigned i = 0; i < n; i++) {
      p += cpu[i]; /* published at p: the submitter never waits */
      uint64_t t = p > feeder_t ? p : feeder_t;
      if (pending_kt != SIM_NONE && pending_kt <= t)
         FIRE(pending_kt);
      for (;;) {
         while (oldest < pending_first && done[oldest] <= t)
            oldest++;
         if (i - oldest < limit)
            break;
         /* the feeder waits for the oldest, after asking for the suspend point of what it handed over */
         if (pending_first < pending_end)
            FIRE(t < pending_kt ? t : pending_kt);
         t = done[oldest] > t ? done[oldest] : t;
         if (pending_kt != SIM_NONE && pending_kt <= t)
            FIRE(pending_kt);
      }
      if (i - oldest + 1 > r.depth_max)
         r.depth_max = i - oldest + 1;
      issue_t[i] = t;
      pending_end = i + 1;
      if (pending_kt == SIM_NONE) {
         const bool idle = pending_first == i && gpu_free <= t;
         pending_kt = idle ? t : (last_kick + kick_iv > t ? last_kick + kick_iv : t);
      }
      feeder_t = t;
   }
   if (pending_first < pending_end)
      FIRE(pending_kt);
#undef FIRE
   r.makespan = gpu_free;
   return r;
}

static void
test_hw_limit(void)
{
   CHECK(RADV_PS5_HW_SUBMISSION_LIMIT == 2); /* amdgpu_sched_hw_submission's default */

   /* The rule the feeder runs by (radv_ps5_feed_decide): two handed over and incomplete is full; what completed is forgotten first. */
   struct radv_ps5_feed f;
   radv_ps5_feed_init(&f);
   uint64_t wait_seq = 0;
   CHECK(f.next == 1);
   CHECK(radv_ps5_feed_decide(&f, 0, 100, &wait_seq) == RADV_PS5_FEED_ISSUE);
   radv_ps5_feed_issued(&f, 100);
   CHECK(radv_ps5_feed_decide(&f, 0, 100, &wait_seq) == RADV_PS5_FEED_ISSUE);
   radv_ps5_feed_issued(&f, 100);
   CHECK(f.next == 3);
   CHECK(radv_ps5_feed_decide(&f, 0, 100, &wait_seq) == RADV_PS5_FEED_WAIT && wait_seq == 1);
   CHECK(radv_ps5_feed_decide(&f, 1, 100, &wait_seq) == RADV_PS5_FEED_ISSUE); /* the oldest completed */
   radv_ps5_feed_issued(&f, 100);
   CHECK(radv_ps5_feed_decide(&f, 1, 100, &wait_seq) == RADV_PS5_FEED_WAIT && wait_seq == 2);
   CHECK(radv_ps5_feed_decide(&f, 3, 100, &wait_seq) == RADV_PS5_FEED_ISSUE && f.count == 0 && f.sum_words == 0); /* all forgotten */
   radv_ps5_feed_dropped(&f);
   CHECK(f.next == 5);
   /* the word backlog: one submission always goes, a second waits when both would not fit under the cap */
   radv_ps5_feed_init(&f);
   CHECK(radv_ps5_feed_decide(&f, 0, 5u * RADV_PS5_BACKLOG_MAX_DW, &wait_seq) == RADV_PS5_FEED_ISSUE);
   radv_ps5_feed_issued(&f, 5u * RADV_PS5_BACKLOG_MAX_DW);
   CHECK(radv_ps5_feed_decide(&f, 0, 1, &wait_seq) == RADV_PS5_FEED_WAIT && wait_seq == 1);
   /* with nothing completing, the first two are handed over and every later one has to wait */
   radv_ps5_feed_init(&f);
   for (unsigned i = 0; i < 100; i++) {
      const enum radv_ps5_feed_step step = radv_ps5_feed_decide(&f, 0, 1, &wait_seq);
      if (i < RADV_PS5_HW_SUBMISSION_LIMIT) {
         CHECK(step == RADV_PS5_FEED_ISSUE);
         radv_ps5_feed_issued(&f, 1);
      } else {
         CHECK(step == RADV_PS5_FEED_WAIT && wait_seq == 1);
      }
   }

   static uint32_t cpu[SIM_MAX], gpu[SIM_MAX];
   const unsigned n = 1000;
   const unsigned limits[] = {RADV_PS5_HW_SUBMISSION_LIMIT, 4, 29};
   const char *const names[] = {"gpu-bound frames", "cpu-bound frames", "balanced frames", "random frames", "tiny submits", "frame of small submits"};
   printf("hw submission limit model (us; makespan / newcomer behind-max / depth-max), %u submissions\n", n);
   for (unsigned c = 0; c < 6; c++) {
      for (unsigned i = 0; i < n; i++) {
         switch (c) {
         case 0: cpu[i] = 4000; gpu[i] = 16000; break;
         case 1: cpu[i] = 16000; gpu[i] = 4000; break;
         case 2: cpu[i] = 8000; gpu[i] = 8000; break;
         case 3: cpu[i] = 1000 + rnd(19000); gpu[i] = 1000 + rnd(19000); break;
         case 4: cpu[i] = 100; gpu[i] = 300; break;
         default: cpu[i] = (i % 11) == 10 ? 2000 : 150; gpu[i] = (i % 11) == 10 ? 9000 : 700; break;
         }
      }
      struct sim ref = sim_queue(4095, cpu, gpu, n);
      printf("  %-22s unbounded %9llu / %9llu / %4u\n", names[c], (unsigned long long)ref.makespan, (unsigned long long)ref.behind_max,
             ref.depth_max);
      for (unsigned l = 0; l < 3; l++) {
         struct sim s = sim_queue(limits[l], cpu, gpu, n);
         printf("    limit %-4u %9llu / %9llu / %4u  (%+.2f%%)\n", limits[l], (unsigned long long)s.makespan,
                (unsigned long long)s.behind_max, s.depth_max, 100.0 * ((double)s.makespan / (double)ref.makespan - 1.0));
      }
      /* The production limit: at most two handed over; a newcomer waits behind at most one of our submissions (the longest is 20 ms)
       * where the unbounded queue made it wait for seconds; and the throughput is the unbounded queue's within 2%, the software queue
       * keeping the slack the submitter used to bank by blocking. */
      struct sim s = sim_queue(RADV_PS5_HW_SUBMISSION_LIMIT, cpu, gpu, n);
      CHECK(s.depth_max <= RADV_PS5_HW_SUBMISSION_LIMIT);
      CHECK(s.behind_max <= 20000);
      CHECK((double)s.makespan <= 1.02 * (double)ref.makespan);
      if (c == 0)
         CHECK(ref.behind_max > 100 * s.behind_max);
      if (c >= 4)
         CHECK(ref.behind_max > 10 * s.behind_max);
   }
}

/* The kick thread's rule: once per RADV_PS5_KICK_INTERVAL_NS, at once for a sync-fd export or a drained queue. */
static void
test_kick_delay(void)
{
   const uint64_t last = 1000000000;
   const uint64_t iv = RADV_PS5_KICK_INTERVAL_NS;
   CHECK(iv == 6000000);
   /* nothing since the last suspend point: wait out the rest of the interval */
   CHECK(radv_ps5_kick_delay_ns(last, last, false, false) == iv);
   CHECK(radv_ps5_kick_delay_ns(last + 1000000, last, false, false) == iv - 1000000);
   CHECK(radv_ps5_kick_delay_ns(last + iv - 1, last, false, false) == 1);
   /* the interval is over: now */
   CHECK(radv_ps5_kick_delay_ns(last + iv, last, false, false) == 0);
   CHECK(radv_ps5_kick_delay_ns(last + 10 * iv, last, false, false) == 0);
   /* a sync-fd export or a drained queue: now, however recent the last one */
   CHECK(radv_ps5_kick_delay_ns(last, last, true, false) == 0);
   CHECK(radv_ps5_kick_delay_ns(last, last, false, true) == 0);
   CHECK(radv_ps5_kick_delay_ns(last + 1, last, true, true) == 0);
   /* none made yet, or a clock that went back: never wait */
   CHECK(radv_ps5_kick_delay_ns(last, 0, false, false) == 0);
   CHECK(radv_ps5_kick_delay_ns(last - 1, last, false, false) == 0);
   /* never more than the interval, and it falls as time passes */
   for (uint64_t t = 0; t < 2 * iv; t += 997) {
      const uint64_t d = radv_ps5_kick_delay_ns(last + t, last, false, false);
      CHECK(d <= iv && (t >= iv ? d == 0 : d == iv - t));
   }
}

int
main(void)
{
   CHECK(RADV_PS5_SUSPEND_PART_DW < ROOM && RADV_PS5_BACKLOG_MAX_DW >= RADV_PS5_SUSPEND_PART_DW);
   test_plan_basic();
   test_plan_matches_old_when_soft_is_hard();
   test_plan_properties();
   test_cadence();
   test_frame();
   test_backlog();
   test_kick_delay();
   test_hw_limit();
   printf("radv-suspend-parts: ok\n");
   return 0;
}
