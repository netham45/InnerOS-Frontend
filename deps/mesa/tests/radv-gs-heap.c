/* SPDX-License-Identifier: MIT */
/* Host test of the heaps of geometry shaders run as compute that are sized from a bound known at record time (winsys/ps5/radv_ps5_gs_heap.h).
 * The model below is radv_gs_compute_unroll and radv_gs_compute_setup's allocations (cl/radv_gs_compute.cl) on a heap with poly's guard (heap_alloc: an allocation
 * that does not fit overflows the heap, and every later draw is dropped).  The property: a primitive restart draw that is recorded with its bound taken from a
 * bounded heap is never dropped, and no draw that the 64 MiB heap draws is dropped by the bounded ones.
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -I src/amd/vulkan/winsys/ps5 -o radv-gs-heap deps/mesa/tests/radv-gs-heap.c && ./radv-gs-heap */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "radv_ps5_gs_heap.h"

#define MIB (UINT64_C(1) << 20)
#define OVERHEAD (256u + (64u << 10)) /* RADV_GS_COMPUTE_HEAP_HEADER + RADV_GS_COMPUTE_HEAP_GUARD */

/* ---- mesa_vertices_per_prim, u_decomposed_prims_for_vertices and u_decomposed_prim for the modes the model uses ---- */
enum mode { POINTS, LINES, LINE_LOOP, LINE_STRIP, TRIANGLES, TRIANGLE_STRIP, TRIANGLE_FAN, LINES_ADJ, LINE_STRIP_ADJ, TRIANGLES_ADJ, TRIANGLE_STRIP_ADJ, NMODES };

static unsigned
vpp(enum mode m)
{
   static const unsigned t[NMODES] = {1, 2, 2, 2, 3, 3, 3, 4, 4, 6, 6};
   return t[m];
}

static unsigned
decomposed_prims(enum mode m, int v)
{
   switch (m) {
   case POINTS: return v;
   case LINES: return v / 2;
   case LINE_LOOP: return v >= 2 ? v : 0;
   case LINE_STRIP: return v >= 2 ? v - 1 : 0;
   case TRIANGLES: return v / 3;
   case TRIANGLE_STRIP:
   case TRIANGLE_FAN: return v >= 3 ? v - 2 : 0;
   case LINES_ADJ: return v / 4;
   case LINE_STRIP_ADJ: return v >= 4 ? v - 3 : 0;
   case TRIANGLES_ADJ: return v / 6;
   case TRIANGLE_STRIP_ADJ: return v >= 6 ? 1 + (v - 6) / 2 : 0;
   default: return 0;
   }
}

static enum mode
decomposed(enum mode m)
{
   switch (m) {
   case LINE_LOOP:
   case LINE_STRIP: return LINES;
   case TRIANGLE_STRIP:
   case TRIANGLE_FAN: return TRIANGLES;
   case LINE_STRIP_ADJ: return LINES_ADJ;
   case TRIANGLE_STRIP_ADJ: return TRIANGLES_ADJ;
   default: return m;
   }
}

/* ---- the heap of the shaders: heap_alloc with the guard ---- */
struct mheap {
   uint64_t size, bottom;
   bool overflowed;
};

static bool
heap_alloc(struct mheap *h, uint64_t size_B)
{
   if (h->overflowed)
      return false;
   if (size_B > h->size) {
      h->overflowed = true;
      return false;
   }
   const uint64_t a = (size_B + 15) & ~UINT64_C(15);
   if (a > h->size - h->bottom) {
      h->overflowed = true;
      return false;
   }
   h->bottom += a;
   return true;
}

struct draw {
   enum mode mode;
   uint32_t count, instances, index_size, vs_slots, count_stride, max_indices;
   bool dynamic_indexed;
   uint32_t restarts; /* how many of the count indices are restart indices */
   unsigned seed;
};

static uint32_t
rnd(unsigned *s)
{
   *s = *s * 1664525u + 1013904223u;
   return *s >> 8;
}

/* The unrolled draw's vertex count: the input cut at `restarts` places, each piece decomposed (radv_gs_compute_unroll). */
static uint64_t
unrolled_verts(const struct draw *d)
{
   unsigned s = d->seed;
   uint64_t prims = 0;
   uint32_t left = d->count, cuts = d->restarts;

   while (left) {
      uint32_t piece = cuts ? rnd(&s) % (left / (cuts + 1) * 2 + 1) : left;
      if (piece > left)
         piece = left;
      prims += decomposed_prims(d->mode, (int)piece);
      left -= piece;
      if (left && cuts) {
         left--; /* the restart index */
         cuts--;
      } else if (!cuts) {
         break;
      }
   }
   return prims * vpp(d->mode);
}

/* The two shaders' allocations of a restart draw; false when one of them did not fit. Draws that the shaders refuse before they allocate return true. */
static bool
run_draw(struct mheap *h, const struct draw *d)
{
   const uint64_t max_prims = d->count <= INT32_MAX ? decomposed_prims(d->mode, (int)d->count) : 0;
   if (!d->count || !max_prims || !heap_alloc(h, max_prims * vpp(d->mode) * d->index_size))
      return !d->count || !max_prims;
   const uint64_t vc = unrolled_verts(d);
   assert(vc <= max_prims * vpp(d->mode));
   if (!vc || !d->instances || vc > INT32_MAX)
      return true;
   const uint64_t prims = decomposed_prims(decomposed(d->mode), (int)vc) * (uint64_t)d->instances;
   if (prims * (d->max_indices > 1 ? d->max_indices : 1) > UINT32_MAX)
      return true;
   const uint64_t vs_B = vc * d->instances * d->vs_slots * 16;
   const uint64_t count_B = prims * d->count_stride;
   const uint64_t index_B = d->dynamic_indexed ? prims * d->max_indices * 4 : 0;
   return heap_alloc(h, vs_B) && (!count_B || heap_alloc(h, count_B)) && (!index_B || heap_alloc(h, index_B));
}

static uint64_t
bound_of(const struct draw *d)
{
   const uint64_t max_prims = d->count <= INT32_MAX ? decomposed_prims(d->mode, (int)d->count) : 0;
   const uint64_t max_verts = max_prims * vpp(d->mode);
   const uint64_t out_prims = max_verts <= INT32_MAX ? decomposed_prims(decomposed(d->mode), (int)max_verts) : 0;
   return radv_ps5_gs_heap_bound(radv_ps5_gs_heap_restart_need(max_prims, vpp(d->mode), d->index_size, out_prims, d->instances, d->vs_slots, d->count_stride,
                                                                d->max_indices, d->dynamic_indexed),
                                 OVERHEAD);
}

static struct draw
random_draw(unsigned *s, bool large)
{
   struct draw d = {
      .mode = rnd(s) % NMODES,
      .count = 1 + rnd(s) % (large ? 600000 : 20000),
      .instances = 1 + rnd(s) % (large ? 4 : 8),
      .index_size = (rnd(s) & 1) ? 4 : 2,
      .vs_slots = rnd(s) % 33,
      .count_stride = (uint32_t[]){0, 4, 8, 16}[rnd(s) % 4],
      .max_indices = rnd(s) % 3 ? 3 + rnd(s) % 254 : 0,
      .dynamic_indexed = rnd(s) & 1,
      .restarts = rnd(s) % 4 ? rnd(s) % 200 : 0,
      .seed = rnd(s),
   };
   if (d.restarts >= d.count)
      d.restarts = 0;
   return d;
}

/* A command buffer's bounded heap, driven as radv_gs_compute_heap drives it. */
struct cb {
   struct radv_ps5_gs_bheap slot;
   struct mheap heap;
   uint64_t total;
   unsigned chunks;
};

static bool
cb_draw(struct cb *cb, uint32_t peak, const struct draw *d, uint64_t bound)
{
   const uint32_t bytes = radv_ps5_gs_bheap_next_size(&cb->slot, bound, peak, OVERHEAD);
   if (bytes) {
      cb->heap = (struct mheap){.size = bytes - OVERHEAD};
      radv_ps5_gs_bheap_adopt(&cb->slot, bytes, OVERHEAD);
      cb->chunks++;
   }
   radv_ps5_gs_bheap_take(&cb->slot, bound);
   cb->total += bound;
   return run_draw(&cb->heap, d);
}

int
main(void)
{
   /* ---- the policy ---- */
   assert(radv_ps5_gs_heap_alloc_bytes(0) == 0 && radv_ps5_gs_heap_alloc_bytes(1) == 16 && radv_ps5_gs_heap_alloc_bytes(16) == 16 &&
          radv_ps5_gs_heap_alloc_bytes(17) == 32);
   assert(radv_ps5_gs_bheap_size_for(1, OVERHEAD) == 1 * MIB && radv_ps5_gs_bheap_size_for(1 * MIB, OVERHEAD) == 2 * MIB &&
          radv_ps5_gs_bheap_size_for(3 * MIB - OVERHEAD, OVERHEAD) == 3 * MIB && radv_ps5_gs_bheap_size_for(64 * MIB, OVERHEAD) == 64 * MIB &&
          radv_ps5_gs_bheap_size_for(UINT64_MAX, OVERHEAD) == 64 * MIB);
   /* A demand the 64 MiB heap cannot hold goes to it, as ever; one it can hold does not. */
   assert(radv_ps5_gs_heap_bound(64 * MIB, OVERHEAD) == RADV_PS5_GS_HEAP_UNBOUNDED &&
          radv_ps5_gs_heap_bound(64 * MIB - OVERHEAD + 1, OVERHEAD) == RADV_PS5_GS_HEAP_UNBOUNDED &&
          radv_ps5_gs_heap_bound(64 * MIB - OVERHEAD, OVERHEAD) == 64 * MIB - OVERHEAD && radv_ps5_gs_heap_bound(0, OVERHEAD) == 0);
   /* The first heap is the peak at least and the draw at least; a replacement twice the old one. */
   struct radv_ps5_gs_bheap h = {0};
   assert(radv_ps5_gs_bheap_next_size(&h, 100, 0, OVERHEAD) == 1 * MIB);
   assert(radv_ps5_gs_bheap_next_size(&h, 100, 5 * MIB, OVERHEAD) == radv_ps5_gs_bheap_size_for(5 * MIB, OVERHEAD));
   assert(radv_ps5_gs_bheap_next_size(&h, 9 * MIB, 5 * MIB, OVERHEAD) == radv_ps5_gs_bheap_size_for(9 * MIB, OVERHEAD));
   radv_ps5_gs_bheap_adopt(&h, 1 * MIB, OVERHEAD);
   assert(h.cap == 1 * MIB - OVERHEAD && h.avail == h.cap);
   assert(radv_ps5_gs_bheap_next_size(&h, h.cap, 0, OVERHEAD) == 0);
   radv_ps5_gs_bheap_take(&h, h.cap - 16);
   assert(radv_ps5_gs_bheap_next_size(&h, 16, 0, OVERHEAD) == 0);
   assert(radv_ps5_gs_bheap_next_size(&h, 17, 0, OVERHEAD) == 2 * MIB);
   assert(radv_ps5_gs_bheap_next_size(&h, 3 * MIB, 0, OVERHEAD) == radv_ps5_gs_bheap_size_for(3 * MIB, OVERHEAD));
   assert(radv_ps5_gs_bheap_next_size(&h, 40 * MIB, 0, OVERHEAD) == radv_ps5_gs_bheap_size_for(40 * MIB, OVERHEAD));
   /* Reset: a single heap is kept unless it is more than twice what the peak asks for. */
   assert(radv_ps5_gs_bheap_keep(4 * MIB, 3 * MIB - OVERHEAD, OVERHEAD) && radv_ps5_gs_bheap_keep(6 * MIB, 3 * MIB - OVERHEAD, OVERHEAD) &&
          !radv_ps5_gs_bheap_keep(7 * MIB, 3 * MIB - OVERHEAD, OVERHEAD) && !radv_ps5_gs_bheap_keep(64 * MIB, 100, OVERHEAD));
   assert(radv_ps5_gs_heap_peak(0, 5) == 5 && radv_ps5_gs_heap_peak(9, 5) == 9 && radv_ps5_gs_heap_peak(9, UINT64_MAX) == 64 * MIB);
   /* Saturation. */
   assert(radv_ps5_gs_heap_sat_mul(UINT64_MAX, 2) == UINT64_MAX && radv_ps5_gs_heap_sat_mul(0, UINT64_MAX) == 0 && radv_ps5_gs_heap_sat_add(UINT64_MAX, 1) == UINT64_MAX &&
          radv_ps5_gs_heap_alloc_bytes(UINT64_MAX) == UINT64_MAX);

   /* ---- the demand of a restart draw: a triangle list of 300000 indices, 2 instances, 8 slots, 16 byte counts, no output indices ---- */
   {
      const uint64_t need = radv_ps5_gs_heap_restart_need(100000, 3, 4, 100000, 2, 8, 16, 0, false);
      assert(need == 1200000 + 300000ull * 2 * 8 * 16 + 100000ull * 2 * 16);
   }
   /* Above INT32_MAX vertices the setup refuses the draw before it allocates: only the unroll's allocation counts. */
   assert(radv_ps5_gs_heap_restart_need(UINT64_C(1) << 31, 3, 4, 0, 1, 8, 16, 0, false) == (UINT64_C(3) << 31) * 4);

   /* ---- the must-not-drop case: the first draw makes a 1 MiB heap, the next draw (3 MiB) overflows it unless the heap is replaced, and a 48 MiB one after it too ---- */
   {
      struct cb cb = {0};
      struct draw small = {.mode = TRIANGLES, .count = 3000, .instances = 1, .index_size = 4, .vs_slots = 2, .count_stride = 0};
      struct draw big = {.mode = TRIANGLES, .count = 3 * 8000, .instances = 1, .index_size = 4, .vs_slots = 8, .count_stride = 16};
      struct draw bigger = {.mode = TRIANGLES, .count = 3 * 20000, .instances = 2, .index_size = 4, .vs_slots = 16, .count_stride = 16, .dynamic_indexed = true, .max_indices = 100};
      assert(cb_draw(&cb, 0, &small, bound_of(&small)) && cb.chunks == 1);
      const uint64_t b = bound_of(&big);
      assert(b > 1 * MIB && b < 8 * MIB);
      assert(cb_draw(&cb, 0, &big, b) && cb.chunks == 2 && !cb.heap.overflowed);
      assert(bound_of(&bigger) > 4 * MIB && bound_of(&bigger) < RADV_PS5_GS_HEAP_MAX);
      assert(cb_draw(&cb, 0, &bigger, bound_of(&bigger)) && cb.chunks == 3 && !cb.heap.overflowed);
      /* The same draws without the bound's reservation (a heap of the first draw's size, no replacement) are dropped: the overflow this avoids. */
      struct mheap fixed = {.size = 1 * MIB - OVERHEAD};
      assert(run_draw(&fixed, &small) && !run_draw(&fixed, &big) && fixed.overflowed);
   }

   /* ---- the property, over random recordings: no draw the 64 MiB heap draws is dropped, and no bounded draw is dropped ---- */
   unsigned s = 12345;
   uint32_t peak = 0;
   unsigned recordings = 0, bounded_draws = 0, replaced = 0, baseline_dropped = 0, unbounded_draws = 0;
   for (unsigned r = 0; r < 3000; r++) {
      struct mheap base = {.size = RADV_PS5_GS_HEAP_MAX - OVERHEAD}, unb = base;
      struct cb cb = {0};
      const unsigned n = 1 + rnd(&s) % 40;
      for (unsigned i = 0; i < n; i++) {
         const struct draw d = random_draw(&s, rnd(&s) % 8 == 0);
         const uint64_t bound = bound_of(&d);
         const bool base_ok = run_draw(&base, &d);
         bool ours;
         if (bound == RADV_PS5_GS_HEAP_UNBOUNDED) {
            ours = run_draw(&unb, &d);
            unbounded_draws++;
         } else {
            ours = cb_draw(&cb, peak, &d, bound);
            bounded_draws++;
            /* The bound held. */
            assert(ours);
         }
         if (!base_ok)
            baseline_dropped++;
         assert(!base_ok || ours);
      }
      replaced += cb.chunks > 1;
      peak = radv_ps5_gs_heap_peak(peak, cb.total);
      recordings++;
   }
   assert(bounded_draws > 10000 && baseline_dropped > 0 && replaced > 0 && unbounded_draws > 0);
   printf("recordings %u: bounded draws %u, unbounded %u, recordings with a replaced heap %u, draws the 64 MiB heap dropped %u\n", recordings, bounded_draws, unbounded_draws, replaced,
          baseline_dropped);
   puts("PS5 RADV GS-as-compute bounded heap sizing passed");
   return 0;
}
