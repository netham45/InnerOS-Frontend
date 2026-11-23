#ifndef PS5WL_GUEST_MOUSE_H
#define PS5WL_GUEST_MOUSE_H

#include <stdbool.h>
#include <stdint.h>

#include "backend/ps5/pad_events.h"   /* struct ps5wl_pad_event: the core's input event (type, code, value) */

/* The native mouse as the guest's own relative pointer (LKL_INPUT_MOUSE), the way the touchpad reaches the guest: raw device counts as
 * EV_REL, buttons as EV_KEY, the wheel as REL_WHEEL + REL_WHEEL_HI_RES.  No wl_pointer motion, no position, nothing the guest could echo
 * back into the visible cursor; the guest's libinput applies its own acceleration and the visible cursor is the guest's MOVE_CURSOR.
 * Pure so compositor/tests/guest_mouse.c runs the production arithmetic.  Every call fills `out` (capacity PS5WL_GUEST_MOUSE_MAX) and
 * returns how many events to post as one LKL_INPUT_MOUSE batch (0 = nothing to send). */
#define PS5WL_GUEST_MOUSE_MAX 4

struct ps5wl_guest_mouse {
	double motion_rem[2];       /* sub-count part of the deltas not yet sent (x, y), sign kept */
	double wheel_rem[2];        /* hi-res units (120 = one notch) not yet sent as a full notch (vertical, horizontal) */
	uint32_t pressed;           /* bit i = button BTN_LEFT + i is down in the guest */
};

/* Relative motion in device counts (wlr_pointer_motion_event.unaccel_*: the guest accelerates). */
unsigned ps5wl_guest_mouse_motion(struct ps5wl_guest_mouse *mouse, double dx, double dy,
		struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]);

/* A wlr button event: `button` is the evdev code (BTN_LEFT .. BTN_EXTRA).  Other codes are not sent (0).  A repeated state is not sent. */
unsigned ps5wl_guest_mouse_button(struct ps5wl_guest_mouse *mouse, uint32_t button, bool pressed,
		struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]);

/* A wlr axis event.  `delta_discrete` is in 1/120 notch (wlroots v120) with wl_pointer's signs (down/right positive); when it is 0 the
 * event is continuous and `delta` is in the 15-per-notch units the backend and wl_pointer use.  Vertical is inverted for evdev
 * (REL_WHEEL positive = away from the user), horizontal keeps its sign. */
unsigned ps5wl_guest_mouse_axis(struct ps5wl_guest_mouse *mouse, bool horizontal, double delta, int32_t delta_discrete,
		struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]);

/* Buttons the guest still thinks are down (the pointer left the guest, the session stopped): releases the lowest one per call (0 = none left). */
unsigned ps5wl_guest_mouse_release_one(struct ps5wl_guest_mouse *mouse, struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]);

#endif
