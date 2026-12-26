/* The pointer in the shown picture (src/backend/ps5/shown_pointer.c) against a plain model: at every step the tiled picture on screen holds its owner's pixels with the image over
 * them, and a picture that left the screen, or that the GPU is about to read, holds exactly its owner's pixels. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shown_pointer.h"
#include "tiling.h"

#define SCREEN_W 3840
#define SCREEN_H 2160
#define CURSOR 64

struct picture { struct ps5_pointer_picture p; uint32_t *own; size_t pixels; };
static uint32_t cursor[CURSOR * CURSOR];
static struct ps5_pointer pointer;

static size_t at(uint32_t w, uint32_t x, uint32_t y) {
	const uint32_t pitch = (w + 127) / 128 * 128;
	return (size_t)(y / 128) * (128 * pitch) + ((x / 512) * 65536 + tile_offset(x % 512, y % 128));
}
static struct picture make(unsigned id, uint32_t w, uint32_t h, bool bgra) {
	struct picture pic = { .pixels = (size_t)((w + 127) / 128) * ((h + 127) / 128) * 16384 };
	void *memory = NULL;
	assert(!posix_memalign(&memory, 65536, pic.pixels * 4));
	pic.p = (struct ps5_pointer_picture){ id, memory, w, h, bgra };
	pic.own = malloc(pic.pixels * 4);
	for (size_t i = 0; i < pic.pixels; i++) pic.own[i] = 0xff000000u | (uint32_t)(i * 2654435761u >> 8);
	memcpy(memory, pic.own, pic.pixels * 4);
	return pic;
}
static bool clean(const struct picture *pic) { return !memcmp(pic->p.pixels, pic->own, pic->pixels * 4); }

static uint32_t over(uint32_t argb, uint32_t dst, bool bgra) {
	uint32_t out = dst & 0xff000000u;
	for (unsigned c = 0; c < 3; c++) {
		const uint32_t s = argb >> (8 * (bgra ? c : 2 - c)) & 255, d = dst >> (8 * c) & 255;
		out |= (s + (d * (255 - (argb >> 24)) + 127) / 255) << (8 * c);
	}
	return out;
}
/* The picture holds its own pixels with the 1:1 image at (left, top), and nothing else changed. */
static void check_at(const struct picture *pic, int left, int top) {
	size_t differ = 0, expect = 0;
	for (int y = 0; y < CURSOR; y++) for (int x = 0; x < CURSOR; x++) {
		const int px = left + x, py = top + y;
		if (px < 0 || py < 0 || px >= (int)pic->p.width || py >= (int)pic->p.height) continue;
		const size_t i = at(pic->p.width, (uint32_t)px, (uint32_t)py);
		const uint32_t want = over(cursor[y * CURSOR + x], pic->own[i], pic->p.bgra);
		assert(pic->p.pixels[i] == want);
		expect += want != pic->own[i];
	}
	for (size_t i = 0; i < pic->pixels; i++) differ += pic->p.pixels[i] != pic->own[i];
	assert(differ == expect);
}
static void set_cursor(int shown, int hot) {
	const struct ps5_pointer_image image = { .src = cursor, .src_width = CURSOR, .src_height = CURSOR, .sw = CURSOR, .sh = CURSOR,
		.width = shown, .height = shown, .hot_x = hot, .hot_y = hot };
	assert(ps5_pointer_set(&pointer, &image));
}

int main(void) {
	for (unsigned y = 0; y < CURSOR; y++) for (unsigned x = 0; x < CURSOR; x++) {
		const uint32_t a = x > y ? 0 : x * 4;                        /* transparent, half and nearly opaque */
		cursor[y * CURSOR + x] = a << 24 | a << 16 | (a / 2) << 8 | a / 4;
	}
	ps5_pointer_init(&pointer, SCREEN_W, SCREEN_H);
	struct picture ours = make(0, SCREEN_W, SCREEN_H, false), a = make(3, SCREEN_W, SCREEN_H, true), b = make(4, SCREEN_W, SCREEN_H, false);

	/* moving, over every edge and tile border */
	set_cursor(CURSOR, 5);
	ps5_pointer_move(&pointer, 100, 100);
	assert(ps5_pointer_show(&pointer, &a.p, true));
	check_at(&a, 95, 95);
	static const int places[][2] = { {101, 100}, {130, 125}, {512, 128}, {513, 127}, {0, 0}, {3, 2}, {3839, 2159}, {3800, 1000}, {1000, 2150}, {1027, 1531} };
	for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
		ps5_pointer_move(&pointer, places[i][0], places[i][1]);
		assert(ps5_pointer_redraw(&pointer));
		check_at(&a, places[i][0] - 5, places[i][1] - 5);
	}
	assert(!ps5_pointer_redraw(&pointer));                           /* nothing moved: nothing written */

	/* flipping: in both pictures until the flip is done, then out of the old one */
	ps5_pointer_show(&pointer, &b.p, true);
	check_at(&a, 1022, 1526); check_at(&b, 1022, 1526);
	ps5_pointer_move(&pointer, 700, 700);
	ps5_pointer_redraw(&pointer);
	check_at(&a, 695, 695); check_at(&b, 695, 695);
	ps5_pointer_shown(&pointer, b.p.id);
	assert(clean(&a));
	check_at(&b, 695, 695);

	/* the owner paints into the picture on screen, under the pointer and beside it: what it painted stays */
	for (uint32_t y = 690; y < 730; y++) for (uint32_t x = 690; x < 730; x++) {
		const size_t i = at(SCREEN_W, x, y);
		b.p.pixels[i] = b.own[i] = 0xff000000u | x << 8 | y;
	}
	assert(ps5_pointer_show(&pointer, &b.p, true));
	ps5_pointer_shown(&pointer, b.p.id);
	check_at(&b, 695, 695);

	/* a composite is made of another image: the one on screen keeps the pointer, also while that moves */
	ps5_pointer_lift(&pointer, a.p.pixels);
	check_at(&b, 695, 695);
	ps5_pointer_move(&pointer, 720, 720);
	assert(ps5_pointer_redraw(&pointer));
	check_at(&b, 715, 715);

	/* a composite is made of the image on screen: the pointer is out of it, and stays out while it is flipped again, until the composite is shown */
	ps5_pointer_lift(&pointer, b.p.pixels);
	assert(clean(&b));
	ps5_pointer_move(&pointer, 710, 710);
	ps5_pointer_redraw(&pointer);
	ps5_pointer_show(&pointer, &b.p, false);
	assert(clean(&b));
	ps5_pointer_show(&pointer, &ours.p, true);
	check_at(&ours, 705, 705);
	ps5_pointer_shown(&pointer, ours.p.id);
	assert(clean(&b));
	ps5_pointer_lift(&pointer, b.p.pixels);                          /* the next composite of it: ours is on screen now and keeps the pointer */
	check_at(&ours, 705, 705);
	ps5_pointer_show(&pointer, &a.p, true);
	ps5_pointer_shown(&pointer, a.p.id);
	assert(clean(&ours));
	check_at(&a, 705, 705);

	/* hidden, and off the screen */
	assert(ps5_pointer_set(&pointer, NULL) && ps5_pointer_redraw(&pointer) && clean(&a));
	set_cursor(CURSOR, 5);
	ps5_pointer_move(&pointer, 5000, 700);
	ps5_pointer_redraw(&pointer);
	assert(clean(&a));

	/* a guest mode the display scales up: the image keeps its size and its place on the screen, so its own pixels in the picture */
	struct picture small = make(5, 1920, 1080, true), odd = make(6, 3680, 2070, false);
	set_cursor(2 * CURSOR, 10);
	ps5_pointer_move(&pointer, 2010, 1010);
	ps5_pointer_show(&pointer, &small.p, true);
	ps5_pointer_shown(&pointer, small.p.id);
	assert(clean(&a));
	check_at(&small, 1000, 500);
	ps5_pointer_show(&pointer, &odd.p, true);                        /* its rows are padded to whole tiles */
	assert(!clean(&odd));
	ps5_pointer_shown(&pointer, odd.p.id);
	assert(clean(&small));
	ps5_pointer_show(&pointer, &a.p, true);                          /* scaled up in the picture itself: larger than what was kept before */
	ps5_pointer_shown(&pointer, a.p.id);
	assert(clean(&odd) && !clean(&a));
	assert(ps5_pointer_set(&pointer, NULL) && ps5_pointer_redraw(&pointer) && clean(&a));

	ps5_pointer_finish(&pointer);
	struct picture *const all[] = { &ours, &a, &b, &small, &odd };
	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) { free(all[i]->p.pixels); free(all[i]->own); }
	puts("shown-pointer: ok");
	return 0;
}
