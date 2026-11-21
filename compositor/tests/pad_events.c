#include "../src/backend/ps5/pad_events.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define EV_KEY 1
#define EV_ABS 3

static int has(const struct ps5wl_pad_batches *out, unsigned kind, unsigned type,
		unsigned code, int value)
{
	int found = 0;
	for (unsigned i = 0; i < out->count; ++i) {
		const struct ps5wl_pad_batch *b = &out->batch[i];
		assert(b->count > 0 && b->count <= PS5WL_PAD_BATCH_MAX);
		for (unsigned j = 0; j < b->count; ++j)
			if (b->kind == kind && b->event[j].type == type &&
				b->event[j].code == code && b->event[j].value == value)
				found++;
	}
	return found;
}

static int events(const struct ps5wl_pad_batches *out, unsigned kind)
{
	int n = 0;
	for (unsigned i = 0; i < out->count; ++i)
		if (out->batch[i].kind == kind) n += (int)out->batch[i].count;
	return n;
}

/* The core adds SYN_REPORT at each batch boundary. libinput must never see
 * a fresh tracking ID at its previous slot's old position before fresh X/Y
 * arrive in the following frame: that produces its touch-jump rejection. */
static void complete_contacts(const struct ps5wl_pad_batches *out)
{
	for (unsigned i = 0; i < out->count; ++i) {
		const struct ps5wl_pad_batch *b = &out->batch[i];
		if (b->kind != PS5WL_PAD_TOUCHPAD)
			continue;
		for (unsigned j = 0; j < b->count; ++j) {
			if (b->event[j].type != EV_ABS ||
				b->event[j].code != 0x39 || b->event[j].value < 0)
				continue;
			int x = 0, y = 0;
			for (unsigned k = j + 1; k < b->count &&
				!(b->event[k].type == EV_ABS && b->event[k].code == 0x2f); ++k) {
				x |= b->event[k].type == EV_ABS && b->event[k].code == 0x35;
				y |= b->event[k].type == EV_ABS && b->event[k].code == 0x36;
			}
			assert(x && y);
		}
	}
}

static int key_frame(const struct ps5wl_pad_batches *out, unsigned code)
{
	for (unsigned i = 0; i < out->count; ++i)
		for (unsigned j = 0; j < out->batch[i].count; ++j)
			if (out->batch[i].kind == PS5WL_PAD_TOUCHPAD &&
				out->batch[i].event[j].type == EV_KEY &&
				out->batch[i].event[j].code == code)
				return (int)i;
	return -1;
}

int main(void)
{
	struct ps5wl_pad_state state = {0};
	struct ps5wl_pad_batches out;
	struct ps5wl_pad_sample pad = { .lx = 128, .ly = 128, .rx = 128, .ry = 128 };

	ps5wl_pad_events(&state, &pad, &out);
	assert(events(&out, PS5WL_PAD_GAMEPAD) == 8);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_ABS, 0, 128) == 1);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_ABS, 16, 0) == 1);
	ps5wl_pad_events(&state, &pad, &out);
	assert(out.count == 0);

	pad.buttons = 0x4000 | 0x2000 | 0x10; /* Cross, Circle and D-pad up are not mouse clicks. */
	pad.lx = 17;
	ps5wl_pad_events(&state, &pad, &out);
	assert(events(&out, PS5WL_PAD_TOUCHPAD) == 0);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_KEY, 0x130, 1) == 1);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_KEY, 0x131, 1) == 1);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_KEY, 0x220, 1) == 1);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_ABS, 0, 17) == 1);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_ABS, 17, -1) == 1);

	pad.buttons = PS5WL_PAD_TOUCH_PRESS; /* Physical touchpad click only: BTN_LEFT. */
	pad.fingers = 1;
	pad.touch[0] = (struct ps5wl_pad_finger){ .id = 42, .x = 100, .y = 200 };
	ps5wl_pad_events(&state, &pad, &out);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x2f, 0) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, 42) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x35, 100) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x36, 200) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0, 100) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 1, 200) == 1);
	complete_contacts(&out);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x14a, 1) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x145, 1) == 1);
	assert(key_frame(&out, 0x14a) == key_frame(&out, 0x145));
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x110, 1) == 1);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_KEY, 0x130, 0) == 1);
	pad.touch[0].x = 120;
	pad.touch[0].y = 230;
	ps5wl_pad_events(&state, &pad, &out);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, 42) == 0);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x35, 120) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0, 120) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 1, 230) == 1);
	complete_contacts(&out);

	pad.buttons = 0;
	pad.fingers = 2;
	pad.touch[1] = (struct ps5wl_pad_finger){ .id = 87, .x = 1510, .y = 870 };
	ps5wl_pad_events(&state, &pad, &out);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x2f, 1) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, 87) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x14d, 1) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x145, 0) == 1);
	assert(key_frame(&out, 0x145) == key_frame(&out, 0x14d));
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x110, 0) == 1);

	struct ps5wl_pad_finger swap = pad.touch[0];
	pad.touch[0] = pad.touch[1];
	pad.touch[1] = swap;
	pad.touch[0].x = 1511;
	ps5wl_pad_events(&state, &pad, &out);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x2f, 1) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x35, 1511) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, -1) == 0);
	ps5wl_pad_events(&state, &pad, &out);
	assert(out.count == 0);

	pad.fingers = 0;
	ps5wl_pad_events(&state, &pad, &out);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, -1) == 2);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x14a, 0) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x14d, 0) == 1);
	assert(key_frame(&out, 0x14a) == key_frame(&out, 0x14d));
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_KEY, 0x110, 1) == 0); /* no synthetic tap */

	memset(&state, 0, sizeof(state));
	pad.buttons = 0x0000ffff;
	pad.fingers = 2;
	pad.touch[0] = (struct ps5wl_pad_finger){ .id = 1, .x = 5000, .y = 5000 };
	pad.touch[1] = (struct ps5wl_pad_finger){ .id = 2, .x = 123, .y = 234 };
	ps5wl_pad_events(&state, &pad, &out);
	assert(out.count <= PS5WL_PAD_BATCHES_MAX);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x35, 1919) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x36, 1079) == 1);
	assert(has(&out, PS5WL_PAD_GAMEPAD, EV_KEY, 0x13b, 1) == 1);
	complete_contacts(&out);
	/* Two simultaneous replacement contacts exceed eight events. Splitting
	 * either contact's ID from its X/Y made libinput treat stale coordinates
	 * as a new finger, then discard the next frame as a >20mm touch jump. */
	pad.touch[0] = (struct ps5wl_pad_finger){ .id = 3, .x = 30, .y = 60 };
	pad.touch[1] = (struct ps5wl_pad_finger){ .id = 4, .x = 1880, .y = 1000 };
	ps5wl_pad_events(&state, &pad, &out);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, -1) == 2);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, 3) == 1);
	assert(has(&out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0x39, 4) == 1);
	complete_contacts(&out);
	puts("PASS: DualSense MT touchpad, real click, slots, 2-finger, gamepad, bounded batches");
	return 0;
}
