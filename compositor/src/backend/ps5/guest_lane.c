#include "guest_lane.h"

#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "../../keyroute.h"

#define EV_KEY 1
#define BATCH PS5WL_PAD_BATCH_MAX

void ps5wl_lane_init(struct ps5wl_lane *lane, const struct ps5wl_lane_sink *sink)
{
	memset(lane, 0, sizeof(*lane));
	lane->sink = *sink;
	lane->pads_foreground = true;
}

static int post(struct ps5wl_lane *lane, unsigned kind, const struct ps5wl_pad_event *events, unsigned count)
{
	return lane->sink.post ? lane->sink.post(lane->sink.data, kind, events, count) : -1;
}

/* ---- keyboard ---------------------------------------------------------------------------------------------------------------------- */

/* The keysym the compositor's key table (keyroute.c) names for an evdev code.  Only the keys it tests; the embedded keymap is US. */
static uint32_t keysym_of(uint32_t code)
{
	switch (code) {
	case 1: return XKB_KEY_Escape;
	case KR_KEYCODE_BACKSPACE: return XKB_KEY_BackSpace;
	case 15: return XKB_KEY_Tab;
	case 59: return XKB_KEY_F1;
	default: return 0;
	}
}

static int post_key(struct ps5wl_lane *lane, uint32_t code, bool down)
{
	const struct ps5wl_pad_event ev = { EV_KEY, (uint16_t)code, down ? 1 : 0 };
	return post(lane, PS5WL_PAD_KEYBOARD, &ev, 1);
}

static void release_keys(struct ps5wl_lane *lane)
{
	struct ps5wl_pad_event ev[BATCH];
	unsigned n = 0;

	for (uint32_t code = 0; code < PS5WL_LANE_KEYS; ++code) {
		if (!lane->down[code])
			continue;
		ev[n++] = (struct ps5wl_pad_event){ EV_KEY, (uint16_t)code, 0 };
		if (n == BATCH) {
			(void)post(lane, PS5WL_PAD_KEYBOARD, ev, n);
			n = 0;
		}
	}
	if (n)
		(void)post(lane, PS5WL_PAD_KEYBOARD, ev, n);
	memset(lane->down, 0, sizeof(lane->down));
	memset(lane->suppressed, 0, sizeof(lane->suppressed));
	memset(lane->owed, 0, sizeof(lane->owed));
	lane->owed_count = 0;
}

static void forget_key(struct ps5wl_lane *lane, uint32_t code)
{
	lane->down[code] = false;
	if (lane->owed[code]) {
		lane->owed[code] = false;
		lane->owed_count--;
	}
}

void ps5wl_lane_retry(struct ps5wl_lane *lane)
{
	if (!lane->owed_count)
		return;
	for (uint32_t code = 0; code < PS5WL_LANE_KEYS && lane->owed_count; ++code)
		if (lane->owed[code] && post_key(lane, code, false) >= 0)
			forget_key(lane, code);
}

bool ps5wl_lane_key(struct ps5wl_lane *lane, uint32_t code, bool down, uint32_t mods, unsigned *chords)
{
	if (!lane->route.keyboard)
		return false;
	if (code >= PS5WL_LANE_KEYS)
		return true;
	if (!down) {
		if (lane->suppressed[code]) {
			lane->suppressed[code] = false;
			return true;
		}
		if (!lane->down[code] || lane->owed[code])
			return true;
		if (post_key(lane, code, false) >= 0) {
			forget_key(lane, code);
		} else {
			lane->owed[code] = true;
			lane->owed_count++;
		}
		return true;
	}
	if (lane->owed[code]) {
		if (post_key(lane, code, false) < 0)
			return true;            /* the guest still has the old press: the new one is dropped, not stacked */
		forget_key(lane, code);
	}
	const struct ps5wl_key_event route = {
		.mods = mods, .keysym = keysym_of(code), .keycode = code,
		.toplevels = lane->route.toplevels, .core_focused = true,
	};
	switch (ps5wl_key_route(&route)) {
	case PS5WL_KEY_QUIT_PROMPT:
		lane->suppressed[code] = true;
		*chords |= PS5WL_LANE_CHORD_QUIT;
		return true;
	case PS5WL_KEY_CYCLE_FOCUS:
		lane->suppressed[code] = true;
		*chords |= PS5WL_LANE_CHORD_CYCLE;
		return true;
	case PS5WL_KEY_PASS:
		break;
	}
	if (lane->down[code])
		return true;
	if (post_key(lane, code, true) >= 0)
		lane->down[code] = true;
	return true;
}

/* ---- pointer ----------------------------------------------------------------------------------------------------------------------- */

static void post_mouse(struct ps5wl_lane *lane, const struct ps5wl_pad_event *ev, unsigned n)
{
	if (n)
		(void)post(lane, PS5WL_PAD_MOUSE, ev, n);
}

static void release_mouse(struct ps5wl_lane *lane)
{
	struct ps5wl_pad_event ev[PS5WL_GUEST_MOUSE_MAX];
	unsigned n;

	while (lane->mouse.pressed != 0 && (n = ps5wl_guest_mouse_release_one(&lane->mouse, ev)) != 0)
		post_mouse(lane, ev, n);
	memset(&lane->mouse, 0, sizeof(lane->mouse));
}

bool ps5wl_lane_pointer(struct ps5wl_lane *lane, int dx, int dy, int wheel, int tilt)
{
	struct ps5wl_pad_event ev[PS5WL_GUEST_MOUSE_MAX];

	if (!lane->route.pointer)
		return false;
	/* The same numbers input.c fed the compositor's pointer events with (motion, then -wheel * 15 and tilt * 15 in wl_pointer units). */
	post_mouse(lane, ev, ps5wl_guest_mouse_motion(&lane->mouse, dx, dy, ev));
	if (wheel) {
		const double delta = -wheel * 15.0;
		post_mouse(lane, ev, ps5wl_guest_mouse_axis(&lane->mouse, false, delta, (int)(delta / 15) * 120, ev));
	}
	if (tilt) {
		const double delta = tilt * 15.0;
		post_mouse(lane, ev, ps5wl_guest_mouse_axis(&lane->mouse, true, delta, (int)(delta / 15) * 120, ev));
	}
	return true;
}

bool ps5wl_lane_button(struct ps5wl_lane *lane, unsigned bit, bool down)
{
	static const uint32_t codes[] = { 272, 273, 274 };       /* BTN_LEFT, BTN_RIGHT, BTN_MIDDLE */
	struct ps5wl_pad_event ev[PS5WL_GUEST_MOUSE_MAX];

	if (!lane->route.pointer)
		return false;
	if (bit < sizeof(codes) / sizeof(codes[0]))
		post_mouse(lane, ev, ps5wl_guest_mouse_button(&lane->mouse, codes[bit], down, ev));
	return true;
}

/* ---- pads -------------------------------------------------------------------------------------------------------------------------- */

static void pad_error(struct ps5wl_lane *lane, const char *what, unsigned slot, unsigned kind, int rc)
{
	if (lane->sink.pad_error)
		lane->sink.pad_error(lane->sink.data, what, slot, kind, rc);
}

static bool post_pad(struct ps5wl_lane *lane, unsigned slot, const struct ps5wl_pad_sample *sample)
{
	struct ps5wl_lane_pad *p = &lane->pad[slot];
	struct ps5wl_pad_batches batches;
	const struct ps5wl_pad_state saved = p->state;

	ps5wl_pad_events(&p->state, sample, &batches);
	for (unsigned i = 0; i < batches.count; ++i) {
		const struct ps5wl_pad_batch *b = &batches.batch[i];
		const unsigned kind = b->kind == PS5WL_PAD_GAMEPAD ? ps5wl_pad_gamepad_kind(slot) : b->kind;
		const int rc = post(lane, kind, b->event, b->count);

		if (rc < 0) {
			p->state = saved;       /* Retry the complete edge on the next poll. */
			if (rc != p->error)
				pad_error(lane, "post", slot, kind, rc);
			p->error = rc;
			return false;
		}
	}
	p->error = 0;
	return true;
}

static bool release_pad(struct ps5wl_lane *lane, unsigned slot)
{
	struct ps5wl_lane_pad *p = &lane->pad[slot];
	const struct ps5wl_pad_sample released = { .lx = 128, .ly = 128, .rx = 128, .ry = 128 };

	if (!p->streaming)
		return true;
	if (!post_pad(lane, slot, &released))
		return false;
	p->state = (struct ps5wl_pad_state){0};
	p->streaming = false;
	return true;
}

static bool set_present(struct ps5wl_lane *lane, unsigned slot, bool connected, const char *name, struct ps5wl_lane_pad *p)
{
	const int rc = lane->sink.pad_present ? lane->sink.pad_present(lane->sink.data, slot, connected, name) : -1;

	if (rc < 0 && rc != p->error)
		pad_error(lane, "presence", slot, connected, rc);
	p->error = rc;
	return rc == 0;
}

static void apply_gamepad(struct ps5wl_lane *lane, unsigned slot, const struct ps5wl_lane_pad_in *in, bool guest)
{
	struct ps5wl_lane_pad *p = &lane->pad[slot];

	if (p->epoch && p->epoch != in->epoch) {
		if (!release_pad(lane, slot) || !set_present(lane, slot, false, NULL, p))
			return;
		p->epoch = 0;
	}
	if (!(in->epoch & 1))
		return;
	if (!p->epoch) {
		if (!set_present(lane, slot, true, in->name, p))
			return;
		p->epoch = in->epoch;
	}
	if (!guest) {
		release_pad(lane, slot);
		return;
	}
	p->streaming = true;
	post_pad(lane, slot, &in->sample);
}

void ps5wl_lane_pads(struct ps5wl_lane *lane, bool foreground, const struct ps5wl_lane_pad_in in[PS5WL_PAD_COUNT])
{
	lane->pads_foreground = foreground;
	if (!lane->route.running) {
		if (lane->pads_were_running)
			memset(lane->pad, 0, sizeof(lane->pad));        /* the guest went away: forget everything */
		lane->pads_were_running = false;
		return;
	}
	lane->pads_were_running = true;
	for (unsigned slot = 0; slot < PS5WL_PAD_COUNT; ++slot) {
		if (foreground)
			apply_gamepad(lane, slot, &in[slot], lane->route.pad);
		else
			release_pad(lane, slot);
	}
}

bool ps5wl_lane_rumble(struct ps5wl_lane *lane, uint64_t now_ns, struct ps5wl_lane_rumble out[PS5WL_PAD_COUNT])
{
	struct ps5wl_lane_rumble next[PS5WL_PAD_COUNT];
	bool any = false;

	memset(next, 0, sizeof(next));
	if (lane->route.running && lane->route.pad && lane->pads_foreground && lane->sink.pad_rumble)
		for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i)
			any |= lane->pad[i].epoch != 0;
	if (any) {
		struct ps5wl_pad_rumble rumble[PS5WL_PAD_COUNT];

		if (now_ns < lane->rumble_after_ns)
			return false;
		lane->rumble_after_ns = now_ns + (uint64_t)PS5WL_LANE_RUMBLE_MS * 1000000ull;
		if (lane->sink.pad_rumble(lane->sink.data, rumble) == 0)
			for (unsigned i = 0; i < PS5WL_PAD_COUNT; ++i) {
				next[i].epoch = lane->pad[i].epoch;
				next[i].large = (uint8_t)(rumble[i].strong >> 8);
				next[i].small = (uint8_t)(rumble[i].weak >> 8);
			}
	} else {
		if (!lane->rumble_after_ns)
			return false;
		lane->rumble_after_ns = 0;
	}
	memcpy(out, next, sizeof(next));
	return true;
}

/* ---- route ------------------------------------------------------------------------------------------------------------------------- */

void ps5wl_lane_set_route(struct ps5wl_lane *lane, const struct ps5wl_lane_route *route)
{
	struct ps5wl_lane_route next = *route;

	if (!next.running)
		next.pointer = next.keyboard = next.pad = false;
	if (lane->route.keyboard && !next.keyboard) {
		if (next.running)
			release_keys(lane);
		else {
			memset(lane->down, 0, sizeof(lane->down));
			memset(lane->suppressed, 0, sizeof(lane->suppressed));
			memset(lane->owed, 0, sizeof(lane->owed));
			lane->owed_count = 0;
		}
	}
	if (lane->route.pointer && !next.pointer) {
		if (next.running)
			release_mouse(lane);
		else
			memset(&lane->mouse, 0, sizeof(lane->mouse));
	}
	if (lane->route.running && !next.running) {
		memset(lane->pad, 0, sizeof(lane->pad));
		lane->pads_were_running = false;
	} else if (lane->route.pad && !next.pad) {
		for (unsigned slot = 0; slot < PS5WL_PAD_COUNT; ++slot)
			release_pad(lane, slot);
	}
	lane->route = next;
}
