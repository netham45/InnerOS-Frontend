#include "quitprompt.h"

#include <ctype.h>
#include <drm_fourcc.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <xkbcommon/xkbcommon-keysyms.h>

/* 5x7 glyphs, one row per byte (bit 4 = leftmost pixel). */
static const uint8_t glyph_az[26][7] = {
	{0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},   /* A */
	{0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},   /* B */
	{0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},   /* C */
	{0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},   /* D */
	{0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},   /* E */
	{0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},   /* F */
	{0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},   /* G */
	{0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},   /* H */
	{0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},   /* I */
	{0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},   /* J */
	{0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},   /* K */
	{0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},   /* L */
	{0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},   /* M */
	{0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},   /* N */
	{0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},   /* O */
	{0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},   /* P */
	{0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},   /* Q */
	{0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},   /* R */
	{0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},   /* S */
	{0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},   /* T */
	{0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},   /* U */
	{0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},   /* V */
	{0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A},   /* W */
	{0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},   /* X */
	{0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},   /* Y */
	{0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},   /* Z */
};

static const uint8_t *glyph_for(char c) {
	static const uint8_t question[7] = {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04};
	static const uint8_t equals[7] = {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00};
	static const uint8_t slash[7] = {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10};
	static const uint8_t dot[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04};
	static const uint8_t dash[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
	static const uint8_t blank[7] = {0};
	static const uint8_t box[7] = {0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1F};   /* anything outside the font */

	c = (char)toupper((unsigned char)c);
	if (c >= 'A' && c <= 'Z') {
		return glyph_az[c - 'A'];
	}
	switch (c) {
	case ' ': return blank;
	case '?': return question;
	case '=': return equals;
	case '/': return slash;
	case '.': return dot;
	case '-': return dash;
	default: return box;
	}
}

enum ps5wl_prompt_key ps5wl_prompt_key(uint32_t keysym) {
	switch (keysym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
	case XKB_KEY_y:
	case XKB_KEY_Y:
		return PS5WL_PROMPT_CONFIRM;
	case XKB_KEY_f:
	case XKB_KEY_F:
		return PS5WL_PROMPT_FORCE;
	case XKB_KEY_Escape:
	case XKB_KEY_n:
	case XKB_KEY_N:
	case XKB_KEY_BackSpace:
		return PS5WL_PROMPT_CANCEL;
	default:
		return PS5WL_PROMPT_NONE;
	}
}

#define PAD 5           /* in glyph pixels */
#define BORDER 2        /* in screen pixels */
#define BG 0xF00F161Eu       /* #101820 at alpha 0xF0, premultiplied */
#define FG 0xFFFFFFFFu

uint32_t *ps5wl_prompt_render(const char *const *lines, unsigned nlines, unsigned scale, int *width, int *height) {
	unsigned maxlen = 0;
	unsigned cell_w, cell_h, line_h, i, x, y;
	uint32_t *px;
	int w, h;

	if (nlines == 0 || scale == 0) {
		return NULL;
	}
	for (i = 0; i < nlines; i++) {
		size_t n = strlen(lines[i]);

		if (n > maxlen) {
			maxlen = (unsigned)n;
		}
	}
	cell_w = 6 * scale;                 /* 5 columns + 1 spacing */
	cell_h = 7 * scale;
	line_h = cell_h + 3 * scale;        /* leading */
	w = (int)(maxlen * cell_w + 2 * PAD * scale);
	h = (int)(nlines * line_h + 2 * PAD * scale - 3 * scale);
	px = malloc((size_t)w * (size_t)h * sizeof(*px));
	if (px == NULL) {
		return NULL;
	}
	for (y = 0; y < (unsigned)h; y++) {
		for (x = 0; x < (unsigned)w; x++) {
			bool border = x < BORDER || y < BORDER || x >= (unsigned)w - BORDER || y >= (unsigned)h - BORDER;

			px[y * (unsigned)w + x] = border ? FG : BG;
		}
	}
	for (i = 0; i < nlines; i++) {
		size_t len = strlen(lines[i]);
		unsigned line_w = (unsigned)len * cell_w - scale;           /* centred: no trailing spacing */
		unsigned x0 = ((unsigned)w - line_w) / 2;
		unsigned y0 = PAD * scale + i * line_h;
		size_t c;

		for (c = 0; c < len; c++) {
			const uint8_t *g = glyph_for(lines[i][c]);
			unsigned row, col;

			for (row = 0; row < 7; row++) {
				for (col = 0; col < 5; col++) {
					unsigned sx, sy;

					if (!(g[row] & (1u << (4 - col)))) {
						continue;
					}
					for (sy = 0; sy < scale; sy++) {
						for (sx = 0; sx < scale; sx++) {
							px[(y0 + row * scale + sy) * (unsigned)w + x0 + (unsigned)c * cell_w + col * scale + sx] = FG;
						}
					}
				}
			}
		}
	}
	*width = w;
	*height = h;
	return px;
}

struct prompt_buffer {
	struct wlr_buffer base;
	uint32_t *pixels;
	int stride;
};

static void buffer_destroy(struct wlr_buffer *buffer) {
	struct prompt_buffer *b = wl_container_of(buffer, b, base);

	free(b->pixels);
	free(b);
}

static bool buffer_begin(struct wlr_buffer *buffer, uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct prompt_buffer *b = wl_container_of(buffer, b, base);

	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}
	*data = b->pixels;
	*format = DRM_FORMAT_ARGB8888;
	*stride = (size_t)b->stride;
	return true;
}

static void buffer_end(struct wlr_buffer *buffer) {
	(void)buffer;
}

static const struct wlr_buffer_impl buffer_impl = {
	.destroy = buffer_destroy,
	.begin_data_ptr_access = buffer_begin,
	.end_data_ptr_access = buffer_end,
};

struct ps5wl_quit_prompt {
	struct wlr_scene *scene;
	struct wlr_output_layout *layout;
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *dim;
	struct wlr_scene_buffer *box_running;   /* initial guest Quit choices */
	struct wlr_scene_buffer *box_pending;   /* power button already sent: force still available */
	struct wlr_scene_buffer *box_plain;     /* "EXIT?" (no guest session) */
	int w_running, h_running, w_pending, h_pending, w_plain, h_plain;
	bool visible;
};

static struct wlr_scene_buffer *make_box(struct wlr_scene_tree *tree, const char *const *lines, unsigned n,
		unsigned scale, int *w, int *h) {
	struct prompt_buffer *b;
	struct wlr_scene_buffer *sb;
	uint32_t *px = ps5wl_prompt_render(lines, n, scale, w, h);

	if (px == NULL) {
		return NULL;
	}
	b = calloc(1, sizeof(*b));
	if (b == NULL) {
		free(px);
		return NULL;
	}
	b->pixels = px;
	b->stride = *w * 4;
	wlr_buffer_init(&b->base, &buffer_impl, *w, *h);
	sb = wlr_scene_buffer_create(tree, &b->base);
	wlr_buffer_drop(&b->base);          /* the scene buffer holds the reference */
	return sb;
}

struct ps5wl_quit_prompt *ps5wl_quit_prompt_create(struct wlr_scene *scene, struct wlr_output_layout *layout) {
	static const char *const running[] = {
		"QUIT GUEST?", "", "ENTER / Y / CROSS = SHUT DOWN",
		"F / SQUARE = FORCE OFF", "ESC / N / CIRCLE = CANCEL",
	};
	static const char *const pending[] = {
		"WAITING FOR GUEST SHUTDOWN", "", "F / SQUARE = FORCE OFF",
		"ESC / N / CIRCLE = CONTINUE WAITING",
	};
	static const char *const plain[] = {
		"EXIT?", "", "ENTER OR Y OR CROSS = YES", "ESC OR N OR CIRCLE = NO",
	};
	struct ps5wl_quit_prompt *p = calloc(1, sizeof(*p));
	const float dim_color[4] = {0.0f, 0.0f, 0.0f, 0.55f};

	if (p == NULL) {
		return NULL;
	}
	p->scene = scene;
	p->layout = layout;
	p->tree = wlr_scene_tree_create(&scene->tree);
	if (p->tree == NULL) {
		free(p);
		return NULL;
	}
	p->dim = wlr_scene_rect_create(p->tree, 1, 1, dim_color);
	p->box_running = make_box(p->tree, running, 5, 3, &p->w_running, &p->h_running);
	p->box_pending = make_box(p->tree, pending, 4, 3, &p->w_pending, &p->h_pending);
	p->box_plain = make_box(p->tree, plain, 4, 3, &p->w_plain, &p->h_plain);
	if (p->dim == NULL || p->box_running == NULL || p->box_pending == NULL || p->box_plain == NULL) {
		ps5wl_quit_prompt_destroy(p);
		return NULL;
	}
	wlr_scene_node_set_enabled(&p->tree->node, false);
	return p;
}

void ps5wl_quit_prompt_show(struct ps5wl_quit_prompt *p, bool session_running, bool shutdown_pending) {
	struct wlr_box all = {0};
	struct wlr_scene_buffer *box = !session_running ? p->box_plain :
		shutdown_pending ? p->box_pending : p->box_running;
	int w = box == p->box_plain ? p->w_plain : box == p->box_pending ? p->w_pending : p->w_running;
	int h = box == p->box_plain ? p->h_plain : box == p->box_pending ? p->h_pending : p->h_running;

	wlr_output_layout_get_box(p->layout, NULL, &all);
	if (all.width <= 0 || all.height <= 0) {
		all.x = 0;
		all.y = 0;
		all.width = 1280;
		all.height = 720;
	}
	wlr_scene_node_set_position(&p->dim->node, all.x, all.y);
	wlr_scene_rect_set_size(p->dim, all.width, all.height);
	wlr_scene_node_set_enabled(&p->box_running->node, box == p->box_running);
	wlr_scene_node_set_enabled(&p->box_pending->node, box == p->box_pending);
	wlr_scene_node_set_enabled(&p->box_plain->node, box == p->box_plain);
	wlr_scene_node_set_position(&box->node, all.x + (all.width - w) / 2, all.y + (all.height - h) / 2);
	wlr_scene_node_set_enabled(&p->tree->node, true);
	wlr_scene_node_raise_to_top(&p->tree->node);
	p->visible = true;
}

void ps5wl_quit_prompt_hide(struct ps5wl_quit_prompt *p) {
	wlr_scene_node_set_enabled(&p->tree->node, false);
	p->visible = false;
}

bool ps5wl_quit_prompt_visible(const struct ps5wl_quit_prompt *p) {
	return p->visible;
}

void ps5wl_quit_prompt_destroy(struct ps5wl_quit_prompt *p) {
	if (p == NULL) {
		return;
	}
	if (p->tree != NULL) {
		wlr_scene_node_destroy(&p->tree->node);
	}
	free(p);
}
