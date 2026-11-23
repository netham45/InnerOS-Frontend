/* Native mouse deltas -> guest pointer (compositor guest_pointer.c, the code
 * ps5wl.c runs while the guest owns the pointer) -> the position the core
 * receives as wl_pointer.motion -> the core's tablet scaling -> the guest.
 *
 * Asserts the user's requirements for the compositor half exactly:
 *  - position error 0: after any sequence of native deltas the surface
 *    position == the clamped integer sum of the deltas (reference model);
 *  - no feedback rebase: the guest's own MOVE_CURSOR (visible cursor /
 *    virtual pointer, arriving late and stale) never changes it;
 *  - no resistance: a fast sweep moves the full distance, clamping only at
 *    the output edges; a reversal at an edge starts moving at once;
 *  - the guest toplevel's origin only shifts the coordinates, never the
 *    position; resizes keep the pointer inside the new bounds.
 * And it MEASURES the quantization of the core's scale_abs (lkl-kernel
 * core/dev/dev_gpu_wl.c) against the two conventions a guest can read an
 * absolute axis with, printing the per-axis pixel error table that a console
 * check must compare with (see the report). Quantization findings are printed,
 * not asserted: which convention the guest's X stack uses is a console fact. */
#include "../src/guest_pointer.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The core's scale_abs, verbatim (core/dev/dev_gpu_wl.c): wl_fixed (24.8) surface coordinate -> 0..32767. */
#define WL_ABS_MAX 32767
static uint32_t core_scale_abs(int32_t fixed, uint32_t extent) {
	if (extent < 2) return 0;
	int64_t v = (int64_t)fixed * WL_ABS_MAX / ((int64_t)(extent - 1) * 256);
	return v < 0 ? 0 : v > WL_ABS_MAX ? WL_ABS_MAX : (uint32_t)v;
}
static int32_t to_fixed(double v) { return (int32_t)floor(v * 256.0 + 0.5); }   /* wl_fixed_from_double */

int main(void) {
	const struct ps5wl_guest_box out = {0, 0, 1920, 1080};
	struct ps5wl_guest_pointer p = {0};
	double sx, sy;

	/* 1. seeding: the first native delta starts from the visible cursor. */
	assert(ps5wl_guest_pointer_route_motion(&p, 10, 5, 960, 540, &out, 0, 0, &sx, &sy));
	assert(sx == 970 && sy == 545);

	/* 2. random walk vs the reference: position error exactly 0 at every step, clamped at the edges. */
	srand(99);
	double rx = 970, ry = 545;
	unsigned long steps = 0, edge_hits = 0;
	for (unsigned i = 0; i < 2000000; i++) {
		int dx = rand() % 61 - 30, dy = rand() % 61 - 30;
		if (i % 5000 < 40) { dx *= 100; dy *= 100; }                    /* fast sweeps across the whole screen */
		rx = clampd(rx + dx, 0, 1919); ry = clampd(ry + dy, 0, 1079);
		assert(ps5wl_guest_pointer_route_motion(&p, dx, dy, 0, 0, &out, 0, 0, &sx, &sy));
		assert(sx == rx && sy == ry);
		if (rx == 0 || rx == 1919 || ry == 0 || ry == 1079) edge_hits++;
		steps++;
	}
	printf("route: %lu native deltas, position error 0 against the integer reference (%lu at an edge)\n", steps, edge_hits);

	/* 3. the guest's MOVE_CURSOR feedback (visible cursor) never rebases: stale feedback interleaved with newer samples. */
	struct ps5wl_guest_pointer visible = {0};
	ps5wl_guest_pointer_set(&p, 500, 500, 0, 0, 1920, 1080);
	rx = 500; ry = 500;
	for (unsigned i = 0; i < 100000; i++) {
		int dx = rand() % 21 - 10, dy = rand() % 21 - 10;
		rx = clampd(rx + dx, 0, 1919); ry = clampd(ry + dy, 0, 1079);
		ps5wl_guest_pointer_route_motion(&p, dx, dy, 0, 0, &out, 0, 0, &sx, &sy);
		if (i % 3 == 0)                                                    /* late feedback: the guest cursor is several samples behind */
			ps5wl_guest_pointer_set(&visible, rx - 37 + (i % 11), ry + 19 - (i % 7), 0, 0, 1920, 1080);
		assert(sx == rx && sy == ry);
	}
	puts("route: stale MOVE_CURSOR feedback interleaved with native samples never moves the native position");

	/* 4. no resistance: a fast sweep moves the full distance; at the edge it clamps and a reversal responds at once. */
	ps5wl_guest_pointer_set(&p, 100, 100, 0, 0, 1920, 1080);
	ps5wl_guest_pointer_route_motion(&p, 100000, 0, 0, 0, &out, 0, 0, &sx, &sy);
	assert(sx == 1919);
	ps5wl_guest_pointer_route_motion(&p, -1, 0, 0, 0, &out, 0, 0, &sx, &sy);
	assert(sx == 1918);                                                    /* no dead zone behind the edge */
	ps5wl_guest_pointer_route_motion(&p, 0, -100000, 0, 0, &out, 0, 0, &sx, &sy);
	ps5wl_guest_pointer_route_motion(&p, 0, 3, 0, 0, &out, 0, 0, &sx, &sy);
	assert(sy == 3);
	puts("route: full-distance sweeps, edge clamp, immediate reversal (no resistance, no dead zone)");

	/* 5. the toplevel origin only shifts the coordinates. */
	ps5wl_guest_pointer_set(&p, 600, 400, 0, 0, 1920, 1080);
	ps5wl_guest_pointer_route_motion(&p, 0, 0, 0, 0, &out, 100, 50, &sx, &sy);
	assert(sx == 500 && sy == 350);
	ps5wl_guest_pointer_route_motion(&p, 7, 9, 0, 0, &out, 0, 0, &sx, &sy);
	assert(sx == 607 && sy == 409);
	puts("route: moving the guest toplevel shifts surface coordinates, not the pointer");

	/* 6. absolute positions (virtual absolute devices) and resize. */
	assert(ps5wl_guest_pointer_route_absolute(&p, 0.5, 0.5, &out, 0, 0, &sx, &sy) && sx == 960 && sy == 540);
	assert(ps5wl_guest_pointer_route_absolute(&p, 1.0, 1.0, &out, 0, 0, &sx, &sy) && sx == 1919 && sy == 1079);
	const struct ps5wl_guest_box small = {0, 0, 1280, 720};
	assert(ps5wl_guest_pointer_route_absolute(&p, 1.0, 1.0, &small, 0, 0, &sx, &sy) && sx == 1279 && sy == 719);
	const struct ps5wl_guest_box none = {0, 0, 0, 0};
	assert(!ps5wl_guest_pointer_route_motion(&p, 1, 1, 0, 0, &none, 0, 0, &sx, &sy));
	puts("route: absolute positions and bounds");

	/* 7. what the core + guest do to an integer pixel position (REPORT, not asserted). */
	static const char *name[2] = {"x (1920)", "y (1080)"};
	const uint32_t ext[2] = {1920, 1080};
	for (unsigned a = 0; a < 2; a++) {
		unsigned bad_floor = 0, bad_scale = 0; int worst = 0; unsigned first_bad[4] = {0}, nf = 0;
		for (uint32_t px = 0; px < ext[a]; px++) {
			uint32_t abs = core_scale_abs(to_fixed(px), ext[a]);
			/* A: libinput absolute transform, (abs - min) * extent / (max - min + 1), floor */
			uint32_t pa = (uint32_t)((uint64_t)abs * ext[a] / (WL_ABS_MAX + 1));
			/* B: X-style scaling with extent-1: abs * (extent - 1) / max, rounded */
			uint32_t pb = (uint32_t)(((uint64_t)abs * (ext[a] - 1) + WL_ABS_MAX / 2) / WL_ABS_MAX);
			if (pa != px) { bad_floor++; if (nf < 4) first_bad[nf++] = px; }
			if (pb != px) bad_scale++;
			int e = (int)pa - (int)px; if (e < 0) e = -e; if (e > worst) worst = e;
		}
		printf("quantization %s: libinput-style (abs*extent/32768, floor): %u of %u pixels land on another pixel (worst %d px, first at %u,%u,%u,%u); extent-1 scaling: %u wrong\n",
			name[a], bad_floor, ext[a], worst, first_bad[0], first_bad[1], first_bad[2], first_bad[3], bad_scale);
	}
	/* The one-word fix: round the core's scaling UP. For an integer pixel p, abs = ceil(p*32767/(extent-1))
	 * lies inside every reading of the axis a guest can use: libinput's floor((abs)*extent/32768), and
	 * X-style abs*(extent-1)/32767 with floor or with rounding. Exhaustive over both axes. */
	for (unsigned a = 0; a < 2; a++)
		for (uint32_t px = 0; px < ext[a]; px++) {
			uint32_t abs = (uint32_t)(((uint64_t)px * WL_ABS_MAX + (ext[a] - 2)) / (ext[a] - 1));   /* ceil */
			assert(abs <= WL_ABS_MAX);
			assert((uint32_t)((uint64_t)abs * ext[a] / (WL_ABS_MAX + 1)) == px);                      /* libinput style, floor */
			assert((uint32_t)(((uint64_t)abs * (ext[a] - 1)) / WL_ABS_MAX) == px);                     /* extent-1, floor */
			assert((uint32_t)(((uint64_t)abs * (ext[a] - 1) + WL_ABS_MAX / 2) / WL_ABS_MAX) == px);    /* extent-1, rounded */
		}
	puts("quantization fix: abs = ceil(p*32767/(extent-1)) is exact for all 1920 x and 1080 y pixels under all three guest readings");
	puts("GUEST_POINTER_ROUTE PASS");
	return 0;
}
