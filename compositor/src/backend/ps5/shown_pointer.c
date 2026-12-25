/* See shown_pointer.h. */
#include "shown_pointer.h"
#include "tiling.h"

#include <immintrin.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(PS5_POINTER_BLOCK * 4 == 256, "a block is 256 bytes");

#ifdef PS5WL_LINEAR_PICTURES
/* The test bed: its software Vulkan driver renders the screen buffers in plain rows.  A block is still handled in the display's pixel order. */
static uint32_t *block_at(const struct ps5_pointer_picture *pic, int x, int y) { return pic->pixels + (size_t)y * 8 * pic->width + (size_t)x * 8; }
static void block_drop(const struct ps5_pointer_picture *pic, const uint32_t *mem) { (void)pic; (void)mem; }
static void block_load(const struct ps5_pointer_picture *pic, uint32_t *out, uint32_t *mem) {
	for (uint32_t y = 0; y < 8; y++) for (uint32_t x = 0; x < 8; x++) out[tile_offset(x, y)] = mem[(size_t)y * pic->width + x];
}
static void block_store(const struct ps5_pointer_picture *pic, uint32_t *mem, const uint32_t *in) {
	for (uint32_t y = 0; y < 8; y++) for (uint32_t x = 0; x < 8; x++) mem[(size_t)y * pic->width + x] = in[tile_offset(x, y)];
}
#else
/* The block at (x, y), both in blocks. */
static uint32_t *block_at(const struct ps5_pointer_picture *pic, int x, int y) {
	const uint32_t pitch = (pic->width + 127) / 128 * 128, px = (uint32_t)x * 8, py = (uint32_t)y * 8;
	return pic->pixels + (size_t)(py / 128) * (128 * pitch) + ((px / 512) * 65536 + (tile_offset(px % 512, 0) ^ tile_offset(0, py % 128)));
}

/* The memory may be write-combined or cached, and what the GPU wrote there may be newer than a cached copy: the lines are dropped before they are read.  Streaming loads read
 * write-combined memory a line at a time, and streaming stores leave nothing behind in the cache for the display to miss. */
static void block_drop(const struct ps5_pointer_picture *pic, const uint32_t *mem) {
	(void)pic;
	for (unsigned i = 0; i < PS5_POINTER_BLOCK; i += 16) _mm_clflush(mem + i);
}
__attribute__((target("sse4.1"))) static void block_load(const struct ps5_pointer_picture *pic, uint32_t *out, uint32_t *mem) {
	(void)pic;
	for (unsigned i = 0; i < PS5_POINTER_BLOCK; i += 4)
		_mm_storeu_si128((__m128i *)(void *)(out + i), _mm_stream_load_si128((__m128i *)(void *)(mem + i)));
}
static void block_store(const struct ps5_pointer_picture *pic, uint32_t *mem, const uint32_t *in) {
	(void)pic;
	for (unsigned i = 0; i < PS5_POINTER_BLOCK; i += 4)
		_mm_stream_si128((__m128i *)(void *)(mem + i), _mm_loadu_si128((const __m128i *)(const void *)(in + i)));
}
#endif

static bool kept_reserve(struct ps5_pointer_kept *k, size_t blocks) {
	if (blocks <= k->blocks) return true;
	uint32_t *under = malloc(blocks * PS5_POINTER_BLOCK * 4), *drawn = malloc(blocks * PS5_POINTER_BLOCK * 4);
	if (!under || !drawn) { free(under); free(drawn); return false; }
	free(k->under); free(k->drawn);
	*k = (struct ps5_pointer_kept){ under, drawn, blocks };
	return true;
}

/* The picture's own pixels in block i of the spot: what the pointer covered, except where the owner has painted since. */
static void own_pixels(const struct ps5_pointer_spot *s, size_t i, const uint32_t *now, uint32_t *own) {
	const uint32_t *under = s->kept.under + i * PS5_POINTER_BLOCK, *drawn = s->kept.drawn + i * PS5_POINTER_BLOCK;
	for (unsigned k = 0; k < PS5_POINTER_BLOCK; k++) own[k] = now[k] == drawn[k] ? under[k] : now[k];
}

static uint32_t blend_channel(uint32_t src, uint32_t dst, uint32_t alpha) {
	const uint32_t v = src + (dst * (255 - alpha) + 127) / 255;
	return v > 255 ? 255 : v;
}
static uint32_t blend(uint32_t argb, uint32_t dst, bool bgra) {
	const uint32_t a = argb >> 24, r = argb >> 16 & 255, g = argb >> 8 & 255, b = argb & 255;
	const uint32_t low = bgra ? b : r, high = bgra ? r : b;
	return (dst & 0xff000000u) | blend_channel(high, dst >> 16 & 255, a) << 16 | blend_channel(g, dst >> 8 & 255, a) << 8 | blend_channel(low, dst & 255, a);
}

struct rect { int x, y, w, h; };          /* pixels of the picture; w <= 0: nothing */

/* The pointer's image over the pixels of block (bx, by). */
static void overlay(const struct ps5_pointer *p, const struct ps5_pointer_picture *pic, const struct rect *r, int bx, int by, const uint32_t *own, uint32_t *out) {
	memcpy(out, own, PS5_POINTER_BLOCK * 4);
	for (int y = 0; y < 8; y++) {
		const int py = by * 8 + y, iy = py - r->y;
		if (iy < 0 || iy >= r->h || py >= (int)pic->height) continue;
		for (int x = 0; x < 8; x++) {
			const int px = bx * 8 + x, ix = px - r->x;
			if (ix < 0 || ix >= r->w || px >= (int)pic->width) continue;
			const uint32_t argb = p->fitted[(size_t)iy * p->fitted_width + (size_t)ix];
			if (!argb) continue;
			uint32_t *dst = &out[tile_offset((uint32_t)x, (uint32_t)y)];
			*dst = blend(argb, *dst, pic->bgra);
		}
	}
}

/* Bilinear between the source pixels' centres; exact when the sizes agree. */
static void fit(uint32_t *out, uint32_t w, uint32_t h, const uint32_t *src, uint32_t sw, uint32_t sh) {
	for (uint32_t y = 0; y < h; y++) {
		const int64_t fy = (((int64_t)(2 * y + 1) * sh << 16) / h - 65536) / 2;
		const int64_t y0 = fy < 0 ? 0 : fy >> 16, y1 = fy < 0 ? 0 : y0 + 1 < sh ? y0 + 1 : sh - 1;
		const uint64_t ty = fy < 0 ? 0 : (uint64_t)fy >> 8 & 255;
		for (uint32_t x = 0; x < w; x++) {
			const int64_t fx = (((int64_t)(2 * x + 1) * sw << 16) / w - 65536) / 2;
			const int64_t x0 = fx < 0 ? 0 : fx >> 16, x1 = fx < 0 ? 0 : x0 + 1 < sw ? x0 + 1 : sw - 1;
			const uint64_t tx = fx < 0 ? 0 : (uint64_t)fx >> 8 & 255;
			uint32_t pixel = 0;
			for (unsigned c = 0; c < 32; c += 8) {
				const uint64_t top = (src[y0 * sw + x0] >> c & 255) * (256 - tx) + (src[y0 * sw + x1] >> c & 255) * tx;
				const uint64_t bottom = (src[y1 * sw + x0] >> c & 255) * (256 - tx) + (src[y1 * sw + x1] >> c & 255) * tx;
				pixel |= (uint32_t)((top * (256 - ty) + bottom * ty + 32768) >> 16) << c;
			}
			out[(size_t)y * w + x] = pixel;
		}
	}
}

static int scaled(int v, uint32_t to, uint32_t from) {       /* rounded down, also below zero */
	const int64_t n = (int64_t)v * to;
	return (int)(n >= 0 ? n / from : -((-n + from - 1) / from));
}

/* Where the pointer is in this picture, with p->fitted at that size. */
static struct rect place(struct ps5_pointer *p, const struct ps5_pointer_picture *pic) {
	const struct rect nothing = {0};
	if (!p->image) return nothing;
	struct rect r = {
		.x = scaled(p->x - p->hot_x, pic->width, p->screen_width), .y = scaled(p->y - p->hot_y, pic->height, p->screen_height),
		.w = (int)(((int64_t)p->shown_width * pic->width + p->screen_width / 2) / p->screen_width),
		.h = (int)(((int64_t)p->shown_height * pic->height + p->screen_height / 2) / p->screen_height),
	};
	if (r.w < 1) r.w = 1;
	if (r.h < 1) r.h = 1;
	if (r.x >= (int)pic->width || r.y >= (int)pic->height || r.x + r.w <= 0 || r.y + r.h <= 0) return nothing;
	if (!p->fitted || p->fitted_width != (uint32_t)r.w || p->fitted_height != (uint32_t)r.h) {
		uint32_t *fitted = malloc((size_t)r.w * (size_t)r.h * 4);
		if (!fitted) return nothing;
		fit(fitted, (uint32_t)r.w, (uint32_t)r.h, p->image, p->width, p->height);
		free(p->fitted);
		p->fitted = fitted; p->fitted_width = (uint32_t)r.w; p->fitted_height = (uint32_t)r.h;
	}
	return r;
}

static bool in_blocks(const struct rect *b, int x, int y) { return x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h; }

/* Takes the pointer out of the picture and, where `draw` says so, puts it in at its present place; a block both cover is written once.  True: a pixel changed. */
static bool paint(struct ps5_pointer *p, struct ps5_pointer_spot *s, bool draw) {
	const struct ps5_pointer_picture *pic = &s->picture;
	const struct rect r = draw ? place(p, pic) : (struct rect){0};
	const struct rect old = { s->x, s->y, s->w, s->h };
	struct rect new = {0};
	if (r.w > 0) {
		const int right = r.x + r.w < (int)pic->width ? r.x + r.w : (int)pic->width, bottom = r.y + r.h < (int)pic->height ? r.y + r.h : (int)pic->height;
		new.x = (r.x > 0 ? r.x : 0) / 8; new.y = (r.y > 0 ? r.y : 0) / 8;
		new.w = (right + 7) / 8 - new.x; new.h = (bottom + 7) / 8 - new.y;
		if (!kept_reserve(&p->spare, (size_t)new.w * (size_t)new.h)) new = (struct rect){0};
	}
	if (!old.w && !new.w) return false;
	for (int y = 0; y < new.h; y++) for (int x = 0; x < new.w; x++) block_drop(pic, block_at(pic, new.x + x, new.y + y));
	for (int y = 0; y < old.h; y++) for (int x = 0; x < old.w; x++)
		if (!in_blocks(&new, old.x + x, old.y + y)) block_drop(pic, block_at(pic, old.x + x, old.y + y));
	_mm_mfence();
	bool changed = false;
	uint32_t now[PS5_POINTER_BLOCK], own[PS5_POINTER_BLOCK];
	for (int y = 0; y < new.h; y++) for (int x = 0; x < new.w; x++) {
		const int bx = new.x + x, by = new.y + y;
		uint32_t *const mem = block_at(pic, bx, by);
		uint32_t *const under = p->spare.under + ((size_t)y * (size_t)new.w + (size_t)x) * PS5_POINTER_BLOCK;
		uint32_t *const drawn = p->spare.drawn + ((size_t)y * (size_t)new.w + (size_t)x) * PS5_POINTER_BLOCK;
		block_load(pic, now, mem);
		if (in_blocks(&old, bx, by)) own_pixels(s, (size_t)(by - old.y) * (size_t)old.w + (size_t)(bx - old.x), now, under);
		else memcpy(under, now, sizeof(now));
		overlay(p, pic, &r, bx, by, under, drawn);
		if (memcmp(now, drawn, sizeof(now))) { block_store(pic, mem, drawn); changed = true; }
	}
	for (int y = 0; y < old.h; y++) for (int x = 0; x < old.w; x++) {
		const int bx = old.x + x, by = old.y + y;
		if (in_blocks(&new, bx, by)) continue;
		uint32_t *const mem = block_at(pic, bx, by);
		block_load(pic, now, mem);
		own_pixels(s, (size_t)y * (size_t)old.w + (size_t)x, now, own);
		if (memcmp(now, own, sizeof(now))) { block_store(pic, mem, own); changed = true; }
	}
	_mm_mfence();
	if (new.w) {
		const struct ps5_pointer_kept kept = s->kept;
		s->kept = p->spare; p->spare = kept;
	}
	s->x = new.x; s->y = new.y; s->w = new.w; s->h = new.h;
	return changed;
}

static bool wanted(const struct ps5_pointer *p, const struct ps5_pointer_spot *s) { return !(p->lifted && s->picture.sampled); }

void ps5_pointer_init(struct ps5_pointer *p, uint32_t screen_width, uint32_t screen_height) {
	*p = (struct ps5_pointer){ .screen_width = screen_width, .screen_height = screen_height };
	pthread_mutex_init(&p->mu, NULL);
}

void ps5_pointer_finish(struct ps5_pointer *p) {
	for (unsigned i = 0; i < sizeof(p->spot) / sizeof(p->spot[0]); i++) { free(p->spot[i].kept.under); free(p->spot[i].kept.drawn); }
	free(p->spare.under); free(p->spare.drawn);
	free(p->image); free(p->fitted);
	pthread_mutex_destroy(&p->mu);
}

bool ps5_pointer_set(struct ps5_pointer *p, const struct ps5_pointer_image *image) {
	uint32_t *copy = NULL;
	uint32_t w = 0, h = 0;
	if (image && image->width > 0 && image->height > 0) {
		uint32_t x0 = image->sx > 0 ? (uint32_t)image->sx : 0, y0 = image->sy > 0 ? (uint32_t)image->sy : 0;
		if (x0 >= image->src_width) x0 = image->src_width - 1;
		if (y0 >= image->src_height) y0 = image->src_height - 1;
		w = image->sw >= 1 ? (uint32_t)image->sw : 1; h = image->sh >= 1 ? (uint32_t)image->sh : 1;
		if (w > image->src_width - x0) w = image->src_width - x0;
		if (h > image->src_height - y0) h = image->src_height - y0;
		copy = malloc((size_t)w * h * 4);
		if (!copy) return false;
		for (uint32_t y = 0; y < h; y++) memcpy(copy + (size_t)y * w, image->src + (size_t)(y0 + y) * image->src_width + x0, (size_t)w * 4);
	}
	pthread_mutex_lock(&p->mu);
	free(p->image); free(p->fitted);
	p->image = copy; p->fitted = NULL;
	if (copy) {
		p->width = w; p->height = h;
		p->shown_width = image->width; p->shown_height = image->height; p->hot_x = image->hot_x; p->hot_y = image->hot_y;
	}
	pthread_mutex_unlock(&p->mu);
	return true;
}

void ps5_pointer_move(struct ps5_pointer *p, int x, int y) {
	pthread_mutex_lock(&p->mu);
	p->x = x; p->y = y;
	pthread_mutex_unlock(&p->mu);
}

bool ps5_pointer_show(struct ps5_pointer *p, const struct ps5_pointer_picture *picture, bool frame) {
	pthread_mutex_lock(&p->mu);
	/* A composite that is flipped to has been rendered, and a guest image is only flipped to when none was being made. */
	if (frame) p->lifted = false;
	struct ps5_pointer_spot *s = NULL, *unused = NULL;
	for (unsigned i = 0; i < sizeof(p->spot) / sizeof(p->spot[0]); i++) {
		if (p->spot[i].used && p->spot[i].picture.id == picture->id) s = &p->spot[i];
		else if (!p->spot[i].used) unused = &p->spot[i];
	}
	if (!s && (s = unused)) { s->used = true; s->picture = *picture; }
	const bool changed = s && wanted(p, s) && paint(p, s, true);
	pthread_mutex_unlock(&p->mu);
	return changed;
}

void ps5_pointer_shown(struct ps5_pointer *p, unsigned id) {
	pthread_mutex_lock(&p->mu);
	for (unsigned i = 0; i < sizeof(p->spot) / sizeof(p->spot[0]); i++) {
		struct ps5_pointer_spot *s = &p->spot[i];
		if (!s->used || s->picture.id == id) continue;
		(void)paint(p, s, false);
		s->used = false;
	}
	pthread_mutex_unlock(&p->mu);
}

bool ps5_pointer_redraw(struct ps5_pointer *p) {
	bool changed = false;
	pthread_mutex_lock(&p->mu);
	for (unsigned i = 0; i < sizeof(p->spot) / sizeof(p->spot[0]); i++)
		if (p->spot[i].used && wanted(p, &p->spot[i])) changed |= paint(p, &p->spot[i], true);
	pthread_mutex_unlock(&p->mu);
	return changed;
}

void ps5_pointer_lift(struct ps5_pointer *p) {
	pthread_mutex_lock(&p->mu);
	p->lifted = true;
	for (unsigned i = 0; i < sizeof(p->spot) / sizeof(p->spot[0]); i++)
		if (p->spot[i].used && p->spot[i].picture.sampled) (void)paint(p, &p->spot[i], false);
	pthread_mutex_unlock(&p->mu);
}
