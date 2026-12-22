/* The guest lane: what the native keyboard, mouse and DualSense send to the Linux guest, posted straight into the core's virtio-input
 * devices by the thread that samples the SDK (the input thread), without passing the compositor loop.
 *
 * Why.  The compositor loop (the wayland-dispatch thread) renders, flips, dispatches every client and drains gpud's events.  Input that
 * reached the guest through it waited behind all of that, and the keyboard additionally waited behind the core's single GPU worker (it
 * arrived over the guest's Wayland connection); under a GPU or CPU load both grow without bound.  The lane has no lock shared with
 * rendering and no queue shared with the GPU worker: one ctl call per virtio-input frame (LKL_BRIDGE_A_INPUT), from the input thread.
 *
 * Ownership.  The compositor loop decides WHO owns each device (the guest's toplevel focused, no compositor prompt, session alive) and
 * publishes it with ps5wl_lane_set_route; the lane acts on it per poll.  An input that the guest does not own is not the lane's: the
 * callers keep their compositor path for it (ps5wl_lane_key / _pointer / _button return false).  A route change that takes a device away
 * from the guest releases every key / button / stick the guest still holds of it, in the same critical section that publishes the new
 * route, so no event of the old owner can follow the release.
 *
 * Threading.  A lane is not synchronized: the caller holds ONE lock around every call (input.c: lane_mu).  The lock is never held across
 * a rendering call, and the compositor loop takes it only to publish a route.  The sink functions run under it, on the input thread. They
 * must not touch compositor state.
 *
 * Pure (no wlroots, no SDK, no I/O of its own): compositor/tests/guest-lane.c runs the production code against a recording sink. */
#ifndef PS5WL_GUEST_LANE_H
#define PS5WL_GUEST_LANE_H

#include <stdbool.h>
#include <stdint.h>

#include "pad_events.h"
#include "../../guest_mouse.h"

#define PS5WL_LANE_KEYS 768u            /* Linux KEY_MAX + 1 (keyboard_state.h) */
#define PS5WL_PAD_KEYBOARD 0u           /* LKL_INPUT_KEYBOARD: the scanout keyboard */
#define PS5WL_LANE_CHORD_QUIT 1u        /* a key press the compositor owns: show the Quit prompt (keyroute.h PS5WL_KEY_QUIT_PROMPT) */
#define PS5WL_LANE_CHORD_CYCLE 2u       /* ... focus the next toplevel (PS5WL_KEY_CYCLE_FOCUS) */
#define PS5WL_LANE_RUMBLE_MS 16u        /* how often the guest's FF_RUMBLE levels are fetched while pads stream */

struct ps5wl_lane_route {
	bool running;                   /* a guest session is alive: gamepad hot-plug reaches it, focused or not */
	bool pointer;                   /* the guest owns the pointer */
	bool keyboard;                  /* the guest owns the keyboard */
	bool pad;                       /* gamepads and the touchpad stream to the guest */
	unsigned toplevels;             /* the compositor's mapped toplevels (Logo+Tab cycles between two or more) */
};

struct ps5wl_lane_sink {
	/* One virtio-input batch (kind: PS5WL_PAD_*; the core appends the SYN_REPORT).  Negative errno: not delivered. */
	int (*post)(void *data, unsigned kind, const struct ps5wl_pad_event *events, unsigned count);
	int (*pad_present)(void *data, unsigned slot, bool connected, const char *name);       /* name: see ps5wl_lane_pad_in */
	int (*pad_rumble)(void *data, struct ps5wl_pad_rumble rumble[PS5WL_PAD_COUNT]);
	/* Optional: a pad post / presence failure whose errno changed. */
	void (*pad_error)(void *data, const char *what, unsigned slot, unsigned kind, int rc);
	void *data;
};

struct ps5wl_lane_pad {
	uint32_t epoch;                 /* zero if not published in this guest */
	struct ps5wl_pad_state state;
	bool streaming;
	int error;
};

struct ps5wl_lane_pad_in {
	uint32_t epoch;                 /* odd = connected; changes across swaps even if samples collapse */
	const char *name;               /* the connected model (pad_model.h), NULL = unknown */
	struct ps5wl_pad_sample sample; /* meaningful while connected */
};

struct ps5wl_lane_rumble {
	uint32_t epoch;
	uint8_t large, small;
};

struct ps5wl_lane {
	struct ps5wl_lane_sink sink;
	struct ps5wl_lane_route route;
	struct ps5wl_guest_mouse mouse;
	bool down[PS5WL_LANE_KEYS];     /* evdev keys the guest has down through the lane */
	bool suppressed[PS5WL_LANE_KEYS]; /* a compositor chord took the press: its release is the compositor's too */
	bool owed[PS5WL_LANE_KEYS];     /* released physically, the release was refused by the core: retried every poll */
	unsigned owed_count;
	struct ps5wl_lane_pad pad[PS5WL_PAD_COUNT];
	bool pads_were_running;
	bool pads_foreground;           /* the app is in the foreground (the SDK's view, as of the last ps5wl_lane_pads) */
	uint64_t rumble_after_ns;
};

void ps5wl_lane_init(struct ps5wl_lane *lane, const struct ps5wl_lane_sink *sink);

/* Publishes who owns what.  A device that stops being the guest's is released in the guest first (keys, buttons, sticks). */
void ps5wl_lane_set_route(struct ps5wl_lane *lane, const struct ps5wl_lane_route *route);

/* Start of every poll: releases that the core refused are offered again. */
void ps5wl_lane_retry(struct ps5wl_lane *lane);

/* One keyboard edge of evdev `code` after the HID set was reconciled; `mods` = KR_MOD_* held once this poll's modifier changes applied.
 * true: the lane took it (posted to the guest, or kept for the compositor as a chord: *chords |= PS5WL_LANE_CHORD_*, nothing posted).
 * false: the guest does not own the keyboard, the caller routes the edge to the compositor loop. */
bool ps5wl_lane_key(struct ps5wl_lane *lane, uint32_t code, bool down, uint32_t mods, unsigned *chords);

/* Relative motion in device counts and wheel / tilt notches as the SDK reports them (one poll's sum).  true: the lane took it. */
bool ps5wl_lane_pointer(struct ps5wl_lane *lane, int dx, int dy, int wheel, int tilt);
/* One button edge: bit 0 left, 1 right, 2 middle.  true: the lane took it. */
bool ps5wl_lane_button(struct ps5wl_lane *lane, unsigned bit, bool down);

/* The pads of one poll (hot-plug presence, streaming, release when the guest is not ready or the app lost the foreground). */
void ps5wl_lane_pads(struct ps5wl_lane *lane, bool foreground, const struct ps5wl_lane_pad_in in[PS5WL_PAD_COUNT]);

/* The guest's rumble for the SDK pads.  Asks the guest at most every PS5WL_LANE_RUMBLE_MS while a pad streams.  true: `out` is fresh
 * (zeros when the guest wants none or did not answer); false: keep the previous levels. */
bool ps5wl_lane_rumble(struct ps5wl_lane *lane, uint64_t now_ns, struct ps5wl_lane_rumble out[PS5WL_PAD_COUNT]);

#endif
