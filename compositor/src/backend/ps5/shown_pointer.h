/* The pointer, drawn by the CPU into the picture that is on screen: a guest image VideoOut reads itself, or a composite of ours.  Moving it needs no composite, no flip and
 * no GPU work, so it never keeps a fullscreen image from being scanned out directly.
 *
 * What it covers is kept and put back before a picture leaves the screen: the guest repaints only what changed in an old buffer, and so does wlroots in ours.  A pixel that no
 * longer holds what was drawn was painted by the picture's owner meanwhile and is left alone.  The GPU must not read a picture with the pointer in it: ps5_pointer_lift takes it
 * out of a guest's image before a composite samples that image, and keeps it out until the composite is on its way to the screen.  Only that image loses it: taken out of a
 * picture on screen that nobody reads, the pointer would be gone for a refresh with every composite.
 *
 * VideoOut's tiles are made of 8x8 pixel blocks that are 256 consecutive bytes (tiling.h); all access is by whole block.  Every call takes the pointer's own lock, which is held for
 * the pixel work only. */
#ifndef PS5WL_SHOWN_POINTER_H
#define PS5WL_SHOWN_POINTER_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5_POINTER_BLOCK 64u         /* pixels */

/* A picture in VideoOut's tiled layout that fills the screen, whatever its own size. */
struct ps5_pointer_picture {
	unsigned id;             /* the caller's name for it */
	uint32_t *pixels;
	uint32_t width, height;
	bool bgra;               /* byte order; else RGBA */
};

struct ps5_pointer_kept { uint32_t *under, *drawn; size_t blocks; };
struct ps5_pointer_spot {
	bool used;
	bool lifted;                     /* the GPU reads the picture: no pointer in it until the next frame is shown */
	struct ps5_pointer_picture picture;
	int x, y, w, h;                  /* blocks the pointer covers; w == 0: none */
	struct ps5_pointer_kept kept;    /* w * h blocks */
};
struct ps5_pointer {
	pthread_mutex_t mu;
	uint32_t screen_width, screen_height;
	int x, y;
	/* premultiplied ARGB, width per row; NULL: hidden */
	uint32_t *image;
	uint32_t width, height;
	int shown_width, shown_height, hot_x, hot_y;     /* in screen pixels */
	/* the image at the size it has in a picture of that size */
	uint32_t *fitted;
	uint32_t fitted_width, fitted_height;
	/* the picture on screen, the one flipping to it, and the one a failed flip left behind */
	struct ps5_pointer_spot spot[3];
	struct ps5_pointer_kept spare;
};

void ps5_pointer_init(struct ps5_pointer *p, uint32_t screen_width, uint32_t screen_height);
void ps5_pointer_finish(struct ps5_pointer *p);

/* The image: src is premultiplied ARGB with src_width per row, of which the box (sx, sy, sw, sh) is shown as large as width x height screen pixels.  NULL hides the pointer.
 * False: no memory (nothing changed).  This and ps5_pointer_move take effect at the next ps5_pointer_redraw or ps5_pointer_show. */
struct ps5_pointer_image {
	const uint32_t *src;
	uint32_t src_width, src_height;
	double sx, sy, sw, sh;
	int width, height, hot_x, hot_y;
};
bool ps5_pointer_set(struct ps5_pointer *p, const struct ps5_pointer_image *image);
void ps5_pointer_move(struct ps5_pointer *p, int x, int y);

/* The picture is about to be flipped to.  frame: a new frame, not the picture on screen again.  True when a pixel of it changed. */
bool ps5_pointer_show(struct ps5_pointer *p, const struct ps5_pointer_picture *picture, bool frame);
/* The flip to picture `id` completed: every other picture gets its own pixels back. */
void ps5_pointer_shown(struct ps5_pointer *p, unsigned id);
/* The pointer moved or changed.  True when a pixel of a picture on screen changed. */
bool ps5_pointer_redraw(struct ps5_pointer *p);
/* The compositor's GPU is about to read the picture at `pixels`: it has its own pixels when this returns, until the next frame is shown. */
void ps5_pointer_lift(struct ps5_pointer *p, const uint32_t *pixels);

#endif
