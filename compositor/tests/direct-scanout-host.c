/* The pure part of direct scanout (src/backend/ps5/direct_scanout.c): which images VideoOut can display, how guest images share its 16 slots and 4 attribute sets without
 * ever touching a set that is on screen, when a frame is reported done, and the bounded path log.  The fake VideoOut enforces the real rules: a set is registered once
 * with at least two buffers, slots are not shared, and unregistering a set holding the displayed buffer is a bug.  tests/direct-scanout-backend-host.c runs the whole backend. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "direct_scanout.h"

static struct { void *slot[PS5_VO_SLOTS]; int set_of[PS5_VO_SLOTS]; bool set[PS5_VO_SETS]; unsigned registers, unregisters; int fail_next; const void *on_screen; } vo;

static int fake_register(void *ctx, unsigned set, unsigned first, void *const *data, unsigned n, enum ps5_vo_format format) {
	(void)ctx; (void)format;
	if (vo.fail_next) { vo.fail_next--; return -1; }
	assert(set >= 1 && set < PS5_VO_SETS && !vo.set[set]);
	if (n < 2) return (int)0x80290001;      /* libSceVideoOut: INVALID_VALUE */
	assert(first >= PS5_VO_FIRST_SLOT && first + n <= PS5_VO_SLOTS);
	for (unsigned i = 0; i < n; i++) {
		assert(vo.slot[first + i] == NULL);
		vo.slot[first + i] = data[i];
		vo.set_of[first + i] = (int)set;
	}
	vo.set[set] = true;
	vo.registers++;
	return 0;
}
static int fake_unregister(void *ctx, unsigned set) {
	(void)ctx;
	assert(vo.set[set]);
	for (unsigned s = 0; s < PS5_VO_SLOTS; s++)
		if (vo.slot[s] && vo.set_of[s] == (int)set) {
			assert(vo.slot[s] != vo.on_screen);         /* the display is reading it */
			vo.slot[s] = NULL;
		}
	vo.set[set] = false;
	vo.unregisters++;
	return 0;
}

static struct ps5_direct direct;
static char memory[PS5_VO_GUESTS + 2];
static struct ps5_scanout_image image_of(unsigned i) {
	return (struct ps5_scanout_image){ .data = &memory[i], .bytes = 10u << 20, .width = 1920, .height = 1080, .format = PS5_VO_RGBA8 };
}
static void reset(void) {
	memset(&vo, 0, sizeof(vo));
	const struct ps5_direct_ops ops = { .register_set = fake_register, .unregister_set = fake_unregister };
	ps5_direct_init(&direct, &ops);
}
/* A guest image first seen: claimed by W, registered by D. */
static int show(unsigned i, uint32_t in_use) {
	const struct ps5_scanout_image image = image_of(i);
	int e = ps5_direct_find(&direct, &memory[i]);
	if (e < 0) {
		e = ps5_direct_claim(&direct, &memory[i], &image);
		assert(e >= 0);
		ps5_direct_add(&direct, e, in_use);
	} else if (ps5_direct_want(&direct, e)) {
		ps5_direct_add(&direct, e, in_use);
	}
	return e;
}
/* The flip of entry e completes: what is on screen is what the slot holds. */
static void flip(int e, unsigned i) {
	assert(ps5_direct_slot(&direct, e) >= 0);
	assert(vo.slot[ps5_direct_slot(&direct, e)] == &memory[i]);
	vo.on_screen = &memory[i];
	ps5_direct_touch(&direct, e);
}

static void test_qualify(void) {
	struct ps5_scanout_image image = { .data = (void *)(uintptr_t)(4 * PS5_VO_ALIGNMENT), .bytes = 32u << 20, .width = 3840, .height = 2160 };
	const size_t buffer = 32u << 20;
	assert(ps5_scanout_qualify(&image, 3840, 2160, buffer) == PS5_PATH_DIRECT);
	image.linear = true;
	assert(ps5_scanout_qualify(&image, 3840, 2160, buffer) == PS5_PATH_LINEAR);
	image.linear = false;
	assert(ps5_scanout_qualify(&image, 1920, 1080, buffer) == PS5_PATH_SIZE);
	image.data = (void *)(uintptr_t)(4 * PS5_VO_ALIGNMENT + 0x10000);        /* 64 KiB aligned only */
	assert(ps5_scanout_qualify(&image, 3840, 2160, buffer) == PS5_PATH_ALIGNMENT);
	image.data = (void *)(uintptr_t)PS5_VO_ALIGNMENT;
	image.scattered = true;
	assert(ps5_scanout_qualify(&image, 3840, 2160, buffer) == PS5_PATH_EXTENT);
	image.scattered = false;
	image.bytes = 33423360;                                                  /* the image alone, not a whole scanout */
	assert(ps5_scanout_qualify(&image, 3840, 2160, buffer) == PS5_PATH_EXTENT);
	assert(ps5_vo_pixel_format(PS5_VO_RGBA8) == 0x8000000022000000ULL);
	assert(ps5_vo_pixel_format(PS5_VO_BGRA8) == 0x8000000000000000ULL);
}

/* Three images take a set each; more share sets; the set on screen is never touched and every shown image ends up registered without further churn. */
static void test_slots(void) {
	reset();
	int e[7];
	uint32_t shown = 0;
	for (unsigned round = 0; round < 6; round++) {
		for (unsigned i = 0; i < 7; i++) {
			e[i] = show(i, shown);
			if (ps5_direct_state(&direct, e[i]) == PS5_GUEST_REGISTERED) {
				flip(e[i], i);
				shown = 1u << e[i];
			}
			(void)ps5_direct_collect(&direct, shown);
		}
	}
	const unsigned registers = vo.registers;
	for (unsigned i = 0; i < 7; i++) {                              /* settled: all registered, a full cycle registers nothing */
		e[i] = show(i, shown);
		assert(ps5_direct_state(&direct, e[i]) == PS5_GUEST_REGISTERED);
		flip(e[i], i);
		shown = 1u << e[i];
	}
	assert(vo.registers == registers);

	/* Removing the image on screen releases nothing and leaves its registration until another frame is on screen. */
	const int last = e[6];
	ps5_direct_remove(&direct, last);
	assert(ps5_direct_collect(&direct, 1u << last) == 0);
	assert(ps5_direct_state(&direct, last) == PS5_GUEST_REGISTERED && ps5_direct_slot(&direct, last) >= 0);
	flip(e[0], 0);
	(void)ps5_direct_collect(&direct, 1u << e[0]);                  /* kept if it shares a set with the image now on screen */
	vo.on_screen = NULL;                                            /* one of the compositor's own buffers: no guest set is in use */
	(void)ps5_direct_collect(&direct, 0);
	assert(ps5_direct_state(&direct, last) == PS5_GUEST_RELEASED);
	for (unsigned s = 0; s < PS5_VO_SLOTS; s++)
		assert(vo.slot[s] != &memory[6]);
	ps5_direct_free(&direct, last);
	assert(ps5_direct_find(&direct, &memory[6]) < 0);

	/* A new VideoOut handle: the same images in the same slots. */
	int slots[6];
	for (unsigned i = 0; i < 6; i++)
		slots[i] = ps5_direct_slot(&direct, ps5_direct_find(&direct, &memory[i]));
	memset(vo.slot, 0, sizeof(vo.slot));
	memset(vo.set, 0, sizeof(vo.set));
	ps5_direct_reregister(&direct);
	for (unsigned i = 0; i < 6; i++) {
		const int j = ps5_direct_find(&direct, &memory[i]);
		if (slots[i] < 0)
			continue;
		assert(ps5_direct_slot(&direct, j) == slots[i] && vo.slot[slots[i]] == &memory[i]);
	}
}

static void test_register_failure(void) {
	reset();
	vo.fail_next = 1;
	const int e = show(0, 0);
	assert(ps5_direct_state(&direct, e) == PS5_GUEST_FAILED && ps5_direct_slot(&direct, e) < 0);
	assert(!ps5_direct_want(&direct, e));       /* not asked again */
	ps5_direct_remove(&direct, e);
	assert(ps5_direct_collect(&direct, 0) == 1 && ps5_direct_state(&direct, e) == PS5_GUEST_RELEASED);
}

static void test_done(void) {
	struct ps5_done_gate g;
	/* Composited over one of our own buffers: done at its render. */
	ps5_done_commit(&g, 1, false, false);
	assert(ps5_done_render(&g, 1, true));
	assert(!ps5_done_flip(&g, 1));
	/* Direct: the display reads the image until the next flip, so done waits for this one. */
	ps5_done_commit(&g, 2, true, false);
	assert(ps5_done_flip(&g, 2));
	assert(!ps5_done_flip(&g, 2));
	/* Composited while a guest image is on screen: render alone is not enough, in either order. */
	ps5_done_commit(&g, 3, false, true);
	assert(!ps5_done_render(&g, 3, true));
	assert(ps5_done_flip(&g, 3));
	ps5_done_commit(&g, 4, false, true);
	assert(!ps5_done_flip(&g, 4));
	assert(ps5_done_render(&g, 4, true));
	/* A render that did not complete is no proof. */
	ps5_done_commit(&g, 5, false, true);
	assert(!ps5_done_render(&g, 5, false));
	assert(!ps5_done_flip(&g, 5));
}

static void test_path_log(void) {
	struct ps5_path_log log;
	unsigned suppressed = 0, lines = 0;
	ps5_path_init(&log);
	assert(ps5_path_note(&log, PS5_PATH_DIRECT, 1000000000ull, &suppressed) && suppressed == 0);
	assert(!ps5_path_note(&log, PS5_PATH_DIRECT, 1000000001ull, &suppressed));      /* unchanged: silent */
	for (unsigned i = 0; i < 100; i++)                                              /* a flapping cursor is bounded */
		lines += ps5_path_note(&log, i & 1 ? PS5_PATH_DIRECT : PS5_PATH_CURSOR, 2000000000ull + i, &suppressed);
	assert(lines > 0 && lines < 20);
	assert(ps5_path_note(&log, PS5_PATH_LINEAR, 20000000000ull, &suppressed) && suppressed > 0);
	assert(!strcmp(ps5_scanout_path_name(PS5_PATH_LINEAR), "linear"));
}

int main(void) {
	test_qualify();
	test_slots();
	test_register_failure();
	test_done();
	test_path_log();
	puts("direct-scanout: ok");
	return 0;
}
