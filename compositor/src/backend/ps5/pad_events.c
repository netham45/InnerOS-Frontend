#include "pad_events.h"

#include <string.h>

#define EV_KEY 1
#define EV_ABS 3
#define BTN_LEFT 0x110
#define BTN_TOUCH 0x14a
#define BTN_TOOL_FINGER 0x145
#define BTN_TOOL_DOUBLETAP 0x14d
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39

static void emit(struct ps5wl_pad_batches *out, unsigned kind, uint16_t type,
		uint16_t code, int32_t value)
{
	struct ps5wl_pad_batch *batch = out->count ? &out->batch[out->count - 1] : NULL;
	if (batch == NULL || batch->kind != kind || batch->count == PS5WL_PAD_BATCH_MAX) {
		/* At most 17 buttons, 8 axes (including hats), two 7-event
		 * replacement contacts and 4 tools/clicks: 43 events < 8 * 8. */
		batch = &out->batch[out->count++];
		batch->kind = kind;
	}
	batch->event[batch->count++] = (struct ps5wl_pad_event){ type, code, value };
}

static void gamepad(struct ps5wl_pad_state *state, const struct ps5wl_pad_sample *sample,
		struct ps5wl_pad_batches *out)
{
	static const struct { uint32_t button; uint16_t code; } keys[] = {
		{ 0x4000, 0x130 }, { 0x2000, 0x131 }, { 0x1000, 0x133 }, { 0x8000, 0x134 },
		{ 0x0400, 0x136 }, { 0x0800, 0x137 }, { 0x0100, 0x138 }, { 0x0200, 0x139 },
		{ 0x0001, 0x13a }, { 0x0008, 0x13b }, { 0x10000, 0x13c },
		{ 0x0002, 0x13d }, { 0x0004, 0x13e },
		{ 0x0010, 0x220 }, { 0x0040, 0x221 }, { 0x0080, 0x222 }, { 0x0020, 0x223 },
	};
	static const uint16_t axis_codes[] = { 0, 1, 3, 4, 2, 5 }; /* X, Y, RX, RY, Z, RZ */
	const uint8_t axes[] = { sample->lx, sample->ly, sample->rx, sample->ry,
		sample->l2, sample->r2 };
	const int8_t hat_x = !!(sample->buttons & 0x0020) - !!(sample->buttons & 0x0080);
	const int8_t hat_y = !!(sample->buttons & 0x0040) - !!(sample->buttons & 0x0010);

	for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
		if ((state->buttons ^ sample->buttons) & keys[i].button)
			emit(out, PS5WL_PAD_GAMEPAD, EV_KEY, keys[i].code,
				!!(sample->buttons & keys[i].button));
	}
	for (unsigned i = 0; i < sizeof(axes) / sizeof(axes[0]); ++i) {
		if (!state->initialized || state->axes[i] != axes[i])
			emit(out, PS5WL_PAD_GAMEPAD, EV_ABS, axis_codes[i], axes[i]);
		state->axes[i] = axes[i];
	}
	if (!state->initialized || state->hat_x != hat_x)
		emit(out, PS5WL_PAD_GAMEPAD, EV_ABS, 16, hat_x);
	if (!state->initialized || state->hat_y != hat_y)
		emit(out, PS5WL_PAD_GAMEPAD, EV_ABS, 17, hat_y);
	state->buttons = sample->buttons;
	state->hat_x = hat_x;
	state->hat_y = hat_y;
}
/* The core emits SYN_REPORT after every <=8-event batch. A new tracking ID
 * must never reach libinput in one frame with the preceding contact's X/Y:
 * that looks like a >20mm jump on the very next frame. */
static void touch_reserve(struct ps5wl_pad_batches *out, unsigned need)
{
	if (!out->count)
		return;
	struct ps5wl_pad_batch *batch = &out->batch[out->count - 1];
	if (batch->kind == PS5WL_PAD_TOUCHPAD &&
		batch->count + need > PS5WL_PAD_BATCH_MAX) {
		batch = &out->batch[out->count++];
		batch->kind = PS5WL_PAD_TOUCHPAD;
	}
}

static void touchpad(struct ps5wl_pad_state *state, const struct ps5wl_pad_sample *sample,
		struct ps5wl_pad_batches *out)
{
	const unsigned fingers = sample->fingers > 2 ? 2 : sample->fingers;
	int assignment[2] = { -1, -1 };
	bool used[2] = { false, false };

	/* The SDK may reorder its two touch records. Keep a Linux MT slot with
	 * the same finger identifier instead of reporting a lift/new contact. */
	for (unsigned i = 0; i < fingers; ++i)
		for (unsigned slot = 0; slot < 2; ++slot)
			if (state->active[slot] && !used[slot] &&
				state->id[slot] == sample->touch[i].id) {
				assignment[slot] = (int)i;
				used[slot] = true;
				break;
			}
	for (unsigned i = 0; i < fingers; ++i) {
		bool matched = false;
		for (unsigned slot = 0; slot < 2; ++slot)
			if (assignment[slot] == (int)i) matched = true;
		if (!matched)
			for (unsigned slot = 0; slot < 2; ++slot)
				if (!used[slot]) {
					assignment[slot] = (int)i;
					used[slot] = true;
					break;
				}
	}
	const int primary = assignment[0] >= 0 ? 0 : assignment[1] >= 0 ? 1 : -1;
	const int old_primary = state->active[0] ? 0 : state->active[1] ? 1 : -1;
	for (unsigned slot = 0; slot < 2; ++slot) {
		const int which = assignment[slot];
		const bool now = which >= 0;
		const bool new_contact = now && (!state->active[slot] ||
			state->id[slot] != sample->touch[which].id);
		const uint16_t x = now ? (sample->touch[which].x > 1919 ? 1919 : sample->touch[which].x) : 0;
		const uint16_t y = now ? (sample->touch[which].y > 1079 ? 1079 : sample->touch[which].y) : 0;
		const bool moved = now && (new_contact || state->x[slot] != x || state->y[slot] != y);
		const bool pointer_changed = now && (int)slot == primary &&
			(moved || old_primary != primary);
		const bool release = state->active[slot] && (!now || new_contact);
		const unsigned slot_events = (release || new_contact || moved || pointer_changed) +
			release + new_contact + (moved ? 2u : 0u) +
			(pointer_changed ? 2u : 0u);
		if (slot_events) {
			touch_reserve(out, slot_events);
			emit(out, PS5WL_PAD_TOUCHPAD, EV_ABS, ABS_MT_SLOT, slot);
			if (release)
				emit(out, PS5WL_PAD_TOUCHPAD, EV_ABS, ABS_MT_TRACKING_ID, -1);
			if (new_contact)
				emit(out, PS5WL_PAD_TOUCHPAD, EV_ABS, ABS_MT_TRACKING_ID,
					sample->touch[which].id);
			if (moved) {
				emit(out, PS5WL_PAD_TOUCHPAD, EV_ABS, ABS_MT_POSITION_X, x);
				emit(out, PS5WL_PAD_TOUCHPAD, EV_ABS, ABS_MT_POSITION_Y, y);
			}
			if (pointer_changed) {
				emit(out, PS5WL_PAD_TOUCHPAD, EV_ABS, 0, x); /* ABS_X: INPUT_MT_POINTER */
				emit(out, PS5WL_PAD_TOUCHPAD, EV_ABS, 1, y); /* ABS_Y */
			}
		}
		state->active[slot] = now;
		if (now) {
			state->id[slot] = sample->touch[which].id;
			state->x[slot] = x;
			state->y[slot] = y;
		}
	}
	const bool pressed = !!(sample->buttons & PS5WL_PAD_TOUCH_PRESS);
	const unsigned key_events =
		(!!state->fingers != !!fingers) +
		((state->fingers == 1) != (fingers == 1)) +
		((state->fingers == 2) != (fingers == 2)) +
		(pressed != state->pressed);
	if (key_events)
		touch_reserve(out, key_events);
	if (!!state->fingers != !!fingers)
		emit(out, PS5WL_PAD_TOUCHPAD, EV_KEY, BTN_TOUCH, fingers != 0);
	if ((state->fingers == 1) != (fingers == 1))
		emit(out, PS5WL_PAD_TOUCHPAD, EV_KEY, BTN_TOOL_FINGER, fingers == 1);
	if ((state->fingers == 2) != (fingers == 2))
		emit(out, PS5WL_PAD_TOUCHPAD, EV_KEY, BTN_TOOL_DOUBLETAP, fingers == 2);
	if (pressed != state->pressed)
		emit(out, PS5WL_PAD_TOUCHPAD, EV_KEY, BTN_LEFT, pressed);
	state->fingers = fingers;
	state->pressed = pressed;
}

void ps5wl_pad_events(struct ps5wl_pad_state *state, const struct ps5wl_pad_sample *sample,
		struct ps5wl_pad_batches *out)
{
	memset(out, 0, sizeof(*out));
	gamepad(state, sample, out);
	touchpad(state, sample, out);
	state->initialized = true;
}
