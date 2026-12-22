/* SPDX-License-Identifier: MIT */
/* Host model of what a 64 MiB device-local buffer meets when the direct pool is dry: the placement order (radv_ps5_place_fallbacks), the bounded wait for the guest's
 * balloon (radv_ps5_balloon_wait_for) and the flexible spill limits (radv_ps5_spill_fits), all from winsys/ps5/radv_ps5_placement.h (Mesa patch 0128), run against
 *   - gpud's REAL balloon policy (gpu-server/core/ps5_balloon_policy.h: ps5_balloon_policy_poll, every 250 ms, the standing 64 MiB reserve, starvation boost),
 *   - a model of the core's balloon (target clamp by the cap and by what the guest can give, no raise under guest pressure, inflation at a rate) and of the clock.
 * The allocation is the 7874.8 s BL4 request of the 2026-12-18 14:53 run: 64 MiB, domain VRAM, flags 0x644 (NO_CPU_ACCESS | NO_INTERPROCESS_SHARING | ZERO_VRAM |
 * PREFER_LOCAL_BO): not exportable (balloon GROUPS, not a run), scatter allowed.
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -I <mesa>/src/amd/vulkan/winsys/ps5 -I gpu-server/core -o radv-balloon-place deps/mesa/tests/radv-balloon-place.c */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_placement.h"
#include "ps5_balloon_policy.h"

#define MIB (UINT64_C(1) << 20)
#define GROUP UINT64_C(16384)

struct world {
   uint64_t now_ms;
   /* the guest and the core's balloon */
   uint64_t cap_bytes;            /* the core's cap for a starved GPU: 60 % of the guest's RAM */
   uint64_t reclaimable_bytes;    /* what the guest can give (free memory and what it can swap out) before its driver stops at the floor */
   bool pressure;                 /* hard guest pressure: no raise is accepted (the guest wins) */
   uint64_t inflate_bytes_per_ms;
   uint64_t target_bytes, actual_bytes, carry;
   bool core_has_runs;
   uint64_t run_stretch_cap;      /* fragmentation: the longest ready stretch cannot exceed this (0 = no limit) */
   /* the allocator's side */
   uint64_t lent_bytes, starved_bytes, waiting_bytes, demands, peak_target_bytes;
   /* gpud's policy */
   struct ps5_balloon_policy policy;
   int last_rc;
   uint64_t next_tick_ms;
   /* flexible memory */
   uint64_t flex_avail, spill_live;
   /* what the last allocation did */
   unsigned scatter_calls, balloon_calls, spill_calls;
   bool gave_up, served_after_wait;
};

static int io_query(void *c, uint64_t *target, uint64_t *actual)
{
   struct world *w = c;
   *target = w->target_bytes / 4096;
   *actual = w->actual_bytes / 4096;
   return 0;
}

static int io_set_target(void *c, uint64_t want_pages, uint64_t *kept)
{
   struct world *w = c;
   uint64_t want = want_pages * 4096, k;
   if (w->pressure)
      k = w->actual_bytes < w->target_bytes ? w->actual_bytes : w->target_bytes;   /* the hold: the target does not rise (kept 0 on an idle balloon) */
   else
      k = want > w->cap_bytes ? w->cap_bytes : want;   /* a starved target stays what was asked: the guest driver keeps the guest's floor itself */
   w->target_bytes = k;
   if (k > w->peak_target_bytes) w->peak_target_bytes = k;
   *kept = k / 4096;
   return 0;
}

static uint64_t io_lent(void *c) { return ((struct world *)c)->lent_bytes; }
static uint64_t io_waiting(void *c) { return ((struct world *)c)->waiting_bytes; }
static uint64_t io_starved(void *c)
{
   struct world *w = c;
   const uint64_t s = w->starved_bytes;
   w->starved_bytes = 0;
   return s;
}
static uint64_t io_now(void *c) { return ((struct world *)c)->now_ms; }
static void io_note(void *c, const char *what, int rc, uint64_t a, uint64_t b, const struct ps5_balloon_policy_in *in) { (void)c; (void)what; (void)rc; (void)a; (void)b; (void)in; }

static const struct ps5_balloon_io policy_io = {
   .query = io_query, .set_target = io_set_target, .lent_bytes = io_lent, .waiting_bytes = io_waiting, .starved_bytes = io_starved,
   .now_ms = io_now, .note = io_note,
};

/* one millisecond of the world: the guest inflates toward the target (if it is not under pressure), and every 250 ms gpud's policy thread polls */
static void tick_ms(struct world *w)
{
   w->now_ms++;
   if (!w->pressure && w->actual_bytes < w->target_bytes) {
      w->carry += w->inflate_bytes_per_ms;
      uint64_t d = w->carry;
      if (d > w->target_bytes - w->actual_bytes) d = w->target_bytes - w->actual_bytes;
      if (d > w->reclaimable_bytes) d = w->reclaimable_bytes;
      w->actual_bytes += d;
      w->reclaimable_bytes -= d;
      w->carry -= d;
      if (w->actual_bytes >= w->target_bytes) w->carry = 0;
   }
   if (w->actual_bytes > w->target_bytes) {   /* the guest gives back at once what is not lent */
      const uint64_t keep = w->target_bytes > w->lent_bytes ? w->target_bytes : w->lent_bytes;
      if (w->actual_bytes > keep) {
         w->reclaimable_bytes += w->actual_bytes - keep;
         w->actual_bytes = keep;
      }
   }
   if (w->now_ms >= w->next_tick_ms) {
      struct ps5_balloon_io io = policy_io;
      io.ctx = w;
      ps5_balloon_policy_poll(&w->policy, &io, &w->last_rc);
      w->next_tick_ms += 250;
   }
}

static void advance(struct world *w, uint64_t ms) { while (ms--) tick_ms(w); }

static void world_init(struct world *w, uint64_t guest_ram, uint64_t reclaimable, uint64_t rate_mib_s)
{
   memset(w, 0, sizeof(*w));
   w->cap_bytes = guest_ram / 5 * 3;
   w->reclaimable_bytes = reclaimable;
   w->inflate_bytes_per_ms = rate_mib_s * MIB / 1000;
   w->core_has_runs = true;
   w->flex_avail = 325 * MIB;          /* the 7874 s beacon: flex_avail=340787200 */
   w->next_tick_ms = 250;
}

/* ---- the allocator's callbacks, over the world: what radv_ps5_platform.c does with the real console calls ---- */
struct alloc_ctx {
   struct world *w;
   uint64_t bytes, max_ms;
   bool scatter_ok, run;
};

static bool wq_query(void *c, uint64_t *held, uint64_t *target)
{
   struct world *w = ((struct alloc_ctx *)c)->w;
   *held = w->actual_bytes;
   *target = w->target_bytes;
   return true;
}
static bool wq_runs(void *c, uint64_t *stretch)
{
   struct world *w = ((struct alloc_ctx *)c)->w;
   if (!w->core_has_runs) return false;
   uint64_t ready = w->actual_bytes > w->lent_bytes ? w->actual_bytes - w->lent_bytes : 0;
   if (w->run_stretch_cap && ready > w->run_stretch_cap) ready = w->run_stretch_cap;
   *stretch = ready / GROUP * GROUP;
   return true;
}
static uint64_t wq_lent(void *c) { return ((struct alloc_ctx *)c)->w->lent_bytes; }
static uint64_t wq_now(void *c) { return ((struct alloc_ctx *)c)->w->now_ms; }
static void wq_sleep(void *c, unsigned us) { advance(((struct alloc_ctx *)c)->w, (us + 999) / 1000); }
static void wq_demand(void *c, uint64_t bytes) { struct world *w = ((struct alloc_ctx *)c)->w; w->starved_bytes += bytes; w->waiting_bytes += bytes; w->demands++; }
static void wq_settle(void *c, uint64_t bytes) { struct world *w = ((struct alloc_ctx *)c)->w; assert(w->waiting_bytes >= bytes); w->waiting_bytes -= bytes; }
static void wq_lock(void *c) { (void)c; }
static void wq_unlock(void *c) { (void)c; }
static void wq_note(void *c, bool gave_up, uint64_t waited, uint64_t have, uint64_t target, uint64_t lent)
{
   struct world *w = ((struct alloc_ctx *)c)->w;
   (void)waited; (void)have; (void)target; (void)lent;
   if (gave_up) w->gave_up = true; else w->served_after_wait = true;
}

static bool cb_scatter(void *c)
{
   struct alloc_ctx *a = c;
   a->w->scatter_calls++;
   return a->scatter_ok;
}

static void wq_no_demand(void *c, uint64_t bytes) { (void)c; (void)bytes; }
static void wq_no_note(void *c, bool gave_up, uint64_t waited, uint64_t have, uint64_t target, uint64_t lent) { (void)c; (void)gave_up; (void)waited; (void)have; (void)target; (void)lent; }

/* radv_ps5_balloon_alloc: `wait` false takes only what is ready and records nothing. */
static bool cb_balloon(void *c, bool wait)
{
   struct alloc_ctx *a = c;
   struct world *w = a->w;
   const struct radv_ps5_balloon_wait_ops ops = {.ctx = a, .query = wq_query, .runs = wq_runs, .lent = wq_lent, .now_ms = wq_now, .sleep_us = wq_sleep,
                                                 .demand = wait ? wq_demand : wq_no_demand, .settle = wait ? wq_settle : wq_no_demand,
                                                 .note = wait ? wq_note : wq_no_note, .lock = wq_lock, .unlock = wq_unlock};
   w->balloon_calls++;
   if (!radv_ps5_balloon_wait_claim(&ops, a->bytes, a->run, wait ? a->max_ms : 0))
      return false;
   /* the take: GET one group per 16 KiB (or one run) from what the guest holds and has not lent */
   uint64_t ready = w->actual_bytes > w->lent_bytes ? w->actual_bytes - w->lent_bytes : 0, stretch = ready;
   if (a->run) {
      if (!w->core_has_runs) return false;
      wq_runs(a, &stretch);
   }
   if (stretch < a->bytes) return false;
   w->lent_bytes += a->bytes;
   return true;
}

static bool cb_spill(void *c)
{
   struct alloc_ctx *a = c;
   struct world *w = a->w;
   w->spill_calls++;
   if (!radv_ps5_spill_fits(a->bytes, w->flex_avail) || w->spill_live + a->bytes > RADV_PS5_SPILL_MAX_LIVE)
      return false;
   w->spill_live += a->bytes;
   w->flex_avail -= a->bytes;
   return true;
}

struct outcome {
   enum radv_ps5_placed placed;
   uint64_t waited_ms;
};

/* A buffer the direct pool could not place (sceKernelAllocateDirectMemory failed): the rest of radv_ps5_memory_alloc_bo. */
static struct outcome alloc_dry(struct world *w, uint64_t bytes, bool scatter_ok, bool run, uint64_t max_ms)
{
   struct alloc_ctx a = {.w = w, .bytes = bytes, .max_ms = max_ms, .scatter_ok = scatter_ok, .run = run};
   const struct radv_ps5_fallback_ops ops = {.ctx = &a, .scatter = cb_scatter, .balloon = cb_balloon, .spill = cb_spill};
   const uint64_t begun = w->now_ms;
   w->gave_up = w->served_after_wait = false;
   w->scatter_calls = w->balloon_calls = w->spill_calls = 0;
   struct outcome o = {.placed = radv_ps5_place_fallbacks(&ops, true, true)};
   o.waited_ms = w->now_ms - begun;
   return o;
}

#define BL4_BYTES (64 * MIB)
#define GUEST_RAM (4928 * MIB)   /* the guest of the 14:53 run: guest_ram_limit 5167382528 */

/* ---- 1. the order ---- */
static bool g_scatter, g_ready, g_later, g_spill;
static unsigned g_calls[4];
static bool o_scatter(void *c) { (void)c; g_calls[0]++; return g_scatter; }
static bool o_balloon(void *c, bool wait) { (void)c; g_calls[wait ? 3 : 1]++; return wait ? g_later : g_ready; }
static bool o_spill(void *c) { (void)c; g_calls[2]++; return g_spill; }

static void test_order(void)
{
   const struct radv_ps5_fallback_ops ops = {.scatter = o_scatter, .balloon = o_balloon, .spill = o_spill};
   for (unsigned m = 0; m < 16; m++) {
      g_scatter = m & 1; g_ready = m & 2; g_spill = m & 4; g_later = m & 8;
      for (unsigned t = 0; t < 4; t++) {
         const bool try_scatter = t & 1, try_balloon = t & 2;
         memset(g_calls, 0, sizeof(g_calls));
         const enum radv_ps5_placed p = radv_ps5_place_fallbacks(&ops, try_scatter, try_balloon);
         if (try_scatter && g_scatter) { assert(p == RADV_PS5_PLACED_SCATTER && g_calls[1] == 0 && g_calls[2] == 0); continue; }
         assert(g_calls[0] == (try_scatter ? 1u : 0u));
         if (try_balloon && g_ready) { assert(p == RADV_PS5_PLACED_BALLOON && g_calls[2] == 0 && g_calls[3] == 0); continue; }
         assert(g_calls[1] == (try_balloon ? 1u : 0u) && g_calls[2] == 1);
         if (g_spill) { assert(p == RADV_PS5_PLACED_SPILL && g_calls[3] == 0); continue; }   /* flexible memory is never waited past */
         assert(g_calls[3] == (try_balloon ? 1u : 0u));
         assert(p == (try_balloon && g_later ? RADV_PS5_PLACED_BALLOON : RADV_PS5_PLACED_NONE));
      }
   }
}

/* ---- 2. the balloon path with the standing reserve ---- */
static void test_standing_reserve(void)
{
   struct world w;
   world_init(&w, GUEST_RAM, 2048 * MIB, 100);
   advance(&w, 5000);   /* the session's first seconds: the policy holds its 64 MiB floor, with a context or without */
   assert(w.actual_bytes >= 64 * MIB && w.target_bytes >= 64 * MIB);
   {   /* one 64 MiB buffer comes out of the reserve at once: no wait, no demand */
      const struct outcome o = alloc_dry(&w, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
      assert(o.placed == RADV_PS5_PLACED_BALLOON && o.waited_ms == 0 && w.demands == 0 && w.spill_calls == 0 && w.scatter_calls == 1);
   }
   assert(w.lent_bytes == 64 * MIB);
   /* the second finds the reserve short: flexible memory takes it at once, nothing waits */
   const struct outcome s = alloc_dry(&w, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(s.placed == RADV_PS5_PLACED_SPILL && s.waited_ms == 0 && w.demands == 0);
   /* with flexible memory gone too it records the demand, the policy raises the target by what it needs, the guest inflates, and it is served */
   w.flex_avail = 0;
   const struct outcome o = alloc_dry(&w, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(o.placed == RADV_PS5_PLACED_BALLOON && w.demands == 1);
   assert(o.waited_ms > 0 && o.waited_ms <= RADV_PS5_BALLOON_WAIT_MAX_MS);
   printf("reserve: 1 x 64 MiB served at once from the 64 MiB reserve; the 2nd waited %llu ms (inflation 100 MiB/s)\n", (unsigned long long)o.waited_ms);
}

/* ---- 3. no reserve yet (a context's first allocation, before the guest has inflated anything) ---- */
static void test_cold_start(void)
{
   struct world w;
   world_init(&w, GUEST_RAM, 2048 * MIB, 100);
   w.flex_avail = 0;
   const struct outcome o = alloc_dry(&w, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(o.placed == RADV_PS5_PLACED_BALLOON);
   assert(o.waited_ms >= 250 && o.waited_ms <= RADV_PS5_BALLOON_WAIT_MAX_MS);   /* the policy's first tick, then the inflation */
   printf("cold start: 64 MiB served from the balloon after %llu ms\n", (unsigned long long)o.waited_ms);
}

/* ---- 4. the guest is under pressure and wins: the core keeps no target ---- */
static void test_pressure(void)
{
   struct world w;
   world_init(&w, GUEST_RAM, 2048 * MIB, 100);
   w.pressure = true;
   advance(&w, 3000);
   assert(w.actual_bytes == 0 && w.target_bytes == 0);               /* the 7834 s line: target 0 -> 278528 pages (kept 0) actual=0 */
   /* the flexible spill takes it without a wait: 325 MiB of flexible memory, a 256 MiB floor, 128 MiB live at most */
   const struct outcome o = alloc_dry(&w, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(o.placed == RADV_PS5_PLACED_SPILL && w.spill_live == BL4_BYTES && o.waited_ms == 0 && w.demands == 0);
   const struct outcome o2 = alloc_dry(&w, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(o2.placed == RADV_PS5_PLACED_NONE && w.gave_up && w.demands == 1);   /* 261 MiB of flexible memory left: under the floor + 64 MiB */
   assert(o2.waited_ms >= RADV_PS5_BALLOON_WAIT_ASK_MS && o2.waited_ms < RADV_PS5_BALLOON_WAIT_ASK_MS + 50);   /* not 3 s of a thrashing guest's time */
   printf("pressure: first 64 MiB spilled at once, second refused after %llu ms\n", (unsigned long long)o2.waited_ms);
   assert(!radv_ps5_spill_fits(BL4_BYTES, 325 * MIB - 64 * MIB));
   assert(radv_ps5_spill_fits(BL4_BYTES, 325 * MIB));
   assert(!radv_ps5_spill_fits(BL4_BYTES + 1, 4096 * MIB));
}

/* ---- 5. a guest that inflates too slowly, and one that stops ---- */
static void test_slow_and_stalled(void)
{
   struct world w;
   world_init(&w, GUEST_RAM, 2048 * MIB, 10);  /* 10 MiB/s (a slow guest): 64 MiB takes 6 s, and a buffer that waits for it lives */
   w.flex_avail = 0;
   const struct outcome o = alloc_dry(&w, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(o.placed == RADV_PS5_PLACED_BALLOON && o.waited_ms > 5000);
   /* 1 MiB/s for 256 MiB would be over four minutes: the maximum */
   struct world v;
   world_init(&v, GUEST_RAM, 2048 * MIB, 1);
   v.flex_avail = 0;
   const struct outcome m = alloc_dry(&v, 4 * BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(v.gave_up && m.waited_ms >= RADV_PS5_BALLOON_WAIT_MAX_MS - 10 && m.waited_ms <= RADV_PS5_BALLOON_WAIT_MAX_MS + 30 && v.waiting_bytes == 0);
   /* the guest can give only 20 MiB: the target stays asked, the driver stops at the floor, and the wait ends when nothing has moved for the stall bound */
   struct world s;
   world_init(&s, GUEST_RAM, 20 * MIB, 100);
   s.flex_avail = 0;
   const struct outcome q = alloc_dry(&s, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(s.gave_up && q.waited_ms >= RADV_PS5_BALLOON_WAIT_STALL_MS && q.waited_ms < RADV_PS5_BALLOON_WAIT_STALL_MS + 1000);
   assert(q.placed == RADV_PS5_PLACED_NONE && s.waiting_bytes == 0);
   /* the guest stops inflating (swap full): no progress for the stall bound */
   struct world t;
   world_init(&t, GUEST_RAM, 2048 * MIB, 100);
   advance(&t, 5000);
   t.flex_avail = 0;
   for (int i = 0; i < 4; i++) assert(alloc_dry(&t, BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS).placed == RADV_PS5_PLACED_BALLOON);
   t.inflate_bytes_per_ms = 0;
   const struct outcome r = alloc_dry(&t, 2 * BL4_BYTES, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(t.gave_up && r.waited_ms >= RADV_PS5_BALLOON_WAIT_STALL_MS && r.waited_ms < RADV_PS5_BALLOON_WAIT_STALL_MS + 50);
}

/* ---- the target is the need: a 625 MiB buffer (BL4's and SotTR's descriptor heap) asked for 2.1 GiB with the old twice-the-request boost ---- */
static void test_asks_only_the_need(void)
{
   const uint64_t big = 625 * MIB, reserve = ps5_balloon_policy_pages(0, 0) * 4096;
   struct world w;
   world_init(&w, 8192 * MIB, 6000 * MIB, 200);
   advance(&w, 2000);
   assert(alloc_dry(&w, big, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS).placed == RADV_PS5_PLACED_BALLOON);
   assert(w.peak_target_bytes <= big + reserve);
   advance(&w, 60000);
   assert(w.peak_target_bytes <= big + reserve && w.target_bytes == big + reserve);
   /* freed: the guest has it back within seconds, down to the reserve */
   w.lent_bytes = 0;
   advance(&w, PS5_BALLOON_RETURN_MS + 500);
   assert(w.target_bytes == reserve && w.actual_bytes == reserve);
}

/* ---- 6. exportable buffers (a run) ---- */
static void test_runs(void)
{
   struct world w;
   world_init(&w, GUEST_RAM, 2048 * MIB, 100);
   advance(&w, 5000);
   w.core_has_runs = false;   /* kernel pf111: GET_RUN / RUNS answer EINVAL: not demand, no wait */
   struct outcome o = alloc_dry(&w, BL4_BYTES, false, true, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(o.waited_ms == 0 && w.demands == 0 && o.placed != RADV_PS5_PLACED_BALLOON);
   w.core_has_runs = true;
   w.run_stretch_cap = 4 * MIB;   /* a long-running guest with no 2 MiB blocks free: no stretch of 64 MiB */
   w.flex_avail = 0;
   w.peak_target_bytes = 0;
   o = alloc_dry(&w, BL4_BYTES, false, true, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(w.gave_up && o.waited_ms <= RADV_PS5_BALLOON_WAIT_MAX_MS + 30);   /* waits for a stretch that does not come, bounded */
   assert(w.peak_target_bytes <= 3 * BL4_BYTES + ps5_balloon_policy_pages(0, 0) * 4096 && w.waiting_bytes == 0);   /* the extra blocks are asked once */
   w.run_stretch_cap = 0;
   o = alloc_dry(&w, BL4_BYTES, false, true, RADV_PS5_BALLOON_WAIT_MAX_MS);
   assert(o.placed == RADV_PS5_PLACED_BALLOON && o.waited_ms == 0);
}

/* ---- 7. the property: while the guest can give the memory up and is not under pressure, a 64 MiB buffer is never refused; the wait is always bounded ---- */
static uint64_t rng_state = 88172645463325252ull;
static uint64_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }

static void test_property(void)
{
   unsigned served = 0, refused_with_pressure = 0;
   for (int i = 0; i < 4000; i++) {
      struct world w;
      const uint64_t guest = (3072 + rnd() % 8192) * MIB;
      const uint64_t reclaimable = (rnd() % 4) ? (64 + rnd() % 3000) * MIB : (rnd() % 64) * MIB;
      const uint64_t rate = 20 + rnd() % 400;                      /* MiB/s */
      world_init(&w, guest, reclaimable, rate);
      w.pressure = rnd() % 5 == 0;
      if (rnd() % 2) w.flex_avail = 0;
      advance(&w, rnd() % 12000);                                   /* anywhere from the first tick to a long session */
      uint64_t want = 64 * MIB * (1 + rnd() % 3);
      const struct outcome o = alloc_dry(&w, want, false, false, RADV_PS5_BALLOON_WAIT_MAX_MS);
      assert(o.waited_ms <= RADV_PS5_BALLOON_WAIT_MAX_MS + 30);      /* always bounded */
      if (o.placed == RADV_PS5_PLACED_BALLOON) { served++; continue; }
      if (o.placed == RADV_PS5_PLACED_SPILL) { assert(o.waited_ms == 0); continue; }
      if (w.pressure) { refused_with_pressure++; assert(w.gave_up || w.balloon_calls == 0); continue; }
      /* no pressure and not served: the guest could not give it up (reclaimable or the cap), or inflation was too slow for the bound */
      const uint64_t can_give = w.actual_bytes + w.reclaimable_bytes > w.cap_bytes ? w.cap_bytes : w.actual_bytes + w.reclaimable_bytes;
      const uint64_t enough_ms = 250 + (want * 1000 / MIB) / rate + 250;    /* a tick, the inflation, a tick of slack */
      assert(can_give < w.lent_bytes + want || enough_ms >= RADV_PS5_BALLOON_WAIT_MAX_MS);
   }
   assert(served > 1000 && refused_with_pressure > 100);
}

int main(void)
{
   test_order();
   test_standing_reserve();
   test_cold_start();
   test_pressure();
   test_slow_and_stalled();
   test_asks_only_the_need();
   test_runs();
   test_property();
   puts("radv-balloon-place: ok");
   return 0;
}
