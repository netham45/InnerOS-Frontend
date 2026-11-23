#include "guest_mouse.h"

#include <linux/input-event-codes.h>
#include <math.h>

#define NOTCH_HI_RES 120.0
#define WL_UNITS_PER_NOTCH 15.0
#define BUTTONS 5u                 /* BTN_LEFT .. BTN_EXTRA */

static void emit(struct ps5wl_pad_event *out, unsigned *n, uint16_t type, uint16_t code, int32_t value) {
	out[*n].type = type;
	out[*n].code = code;
	out[*n].value = value;
	++*n;
}

unsigned ps5wl_guest_mouse_motion(struct ps5wl_guest_mouse *mouse, double dx, double dy,
		struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]) {
	unsigned n = 0;
	const double delta[2] = {dx, dy};
	const uint16_t code[2] = {REL_X, REL_Y};

	for (unsigned i = 0; i < 2; ++i) {
		double total = mouse->motion_rem[i] + delta[i];
		double whole = trunc(total);
		mouse->motion_rem[i] = total - whole;
		if (whole != 0)
			emit(out, &n, EV_REL, code[i], (int32_t)whole);
	}
	return n;
}

unsigned ps5wl_guest_mouse_button(struct ps5wl_guest_mouse *mouse, uint32_t button, bool pressed,
		struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]) {
	unsigned n = 0;

	if (button < BTN_LEFT || button >= BTN_LEFT + BUTTONS)
		return 0;
	const uint32_t bit = 1u << (button - BTN_LEFT);
	if (((mouse->pressed & bit) != 0) == pressed)
		return 0;
	mouse->pressed ^= bit;
	emit(out, &n, EV_KEY, (uint16_t)button, pressed ? 1 : 0);
	return n;
}

unsigned ps5wl_guest_mouse_axis(struct ps5wl_guest_mouse *mouse, bool horizontal, double delta, int32_t delta_discrete,
		struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]) {
	unsigned n = 0;
	const unsigned axis = horizontal ? 1 : 0;
	/* wl_pointer: down/right positive; evdev REL_WHEEL: away from the user positive, REL_HWHEEL: right positive */
	const double sign = horizontal ? 1.0 : -1.0;
	double hi_res = delta_discrete != 0 ? delta_discrete : delta * (NOTCH_HI_RES / WL_UNITS_PER_NOTCH);

	hi_res *= sign;
	const double whole_hi = trunc(hi_res);
	if (whole_hi == 0 && hi_res == 0)
		return 0;
	if (whole_hi != 0)
		emit(out, &n, EV_REL, horizontal ? REL_HWHEEL_HI_RES : REL_WHEEL_HI_RES, (int32_t)whole_hi);
	mouse->wheel_rem[axis] += hi_res;
	const double notches = trunc(mouse->wheel_rem[axis] / NOTCH_HI_RES);
	if (notches != 0) {
		mouse->wheel_rem[axis] -= notches * NOTCH_HI_RES;
		emit(out, &n, EV_REL, horizontal ? REL_HWHEEL : REL_WHEEL, (int32_t)notches);
	}
	return n;
}

unsigned ps5wl_guest_mouse_release_one(struct ps5wl_guest_mouse *mouse, struct ps5wl_pad_event out[PS5WL_GUEST_MOUSE_MAX]) {
	for (unsigned i = 0; i < BUTTONS; ++i)
		if (mouse->pressed & (1u << i))
			return ps5wl_guest_mouse_button(mouse, BTN_LEFT + i, false, out);
	return 0;
}
