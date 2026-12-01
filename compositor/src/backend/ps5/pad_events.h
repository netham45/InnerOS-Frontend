#ifndef PS5WL_PAD_EVENTS_H
#define PS5WL_PAD_EVENTS_H

#include <stdbool.h>
#include <stdint.h>

#define PS5WL_PAD_BATCH_MAX 8
#define PS5WL_PAD_BATCHES_MAX 8
#define PS5WL_PAD_TOUCHPAD 2u
#define PS5WL_PAD_GAMEPAD 3u
#define PS5WL_PAD_MOUSE 4u         /* LKL_INPUT_MOUSE: the native mouse as the guest's relative pointer (guest_mouse.h) */
#define PS5WL_PAD_GAMEPAD_2 5u
#define PS5WL_PAD_COUNT 4u

static inline unsigned ps5wl_pad_gamepad_kind(unsigned slot)
{
	return slot ? PS5WL_PAD_GAMEPAD_2 + slot - 1 : PS5WL_PAD_GAMEPAD;
}
#define PS5WL_PAD_TOUCH_PRESS 0x00100000u

struct ps5wl_pad_finger {
	uint16_t x, y;
	uint8_t id;
};

struct ps5wl_pad_sample {
	uint32_t buttons;
	uint8_t lx, ly, rx, ry, l2, r2;
	uint8_t fingers;
	struct ps5wl_pad_finger touch[2];
};

struct ps5wl_pad_event {
	uint16_t type, code;
	int32_t value;
};

struct ps5wl_pad_rumble {
	uint16_t strong, weak;
};

struct ps5wl_pad_batch {
	unsigned kind, count;
	struct ps5wl_pad_event event[PS5WL_PAD_BATCH_MAX];
};

struct ps5wl_pad_batches {
	unsigned count;
	struct ps5wl_pad_batch batch[PS5WL_PAD_BATCHES_MAX];
};

struct ps5wl_pad_state {
	bool initialized;
	uint32_t buttons;
	uint8_t axes[6];
	int8_t hat_x, hat_y;
	bool active[2], pressed;
	uint8_t id[2];
	uint16_t x[2], y[2];
	uint8_t fingers;
};

/* Each returned batch has <=8 events; the core appends EV_SYN/SYN_REPORT. */
void ps5wl_pad_events(struct ps5wl_pad_state *state, const struct ps5wl_pad_sample *sample,
		struct ps5wl_pad_batches *out);

#endif
