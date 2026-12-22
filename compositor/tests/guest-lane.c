/* The guest lane (src/backend/ps5/guest_lane.c, production code) against a recording sink: who gets which key / button / pad event, what is
 * released when ownership moves, what stays with the compositor, and that a refused post is retried.  No wlroots, no SDK. */
#include "../src/backend/ps5/guest_lane.h"
#include "../src/keyroute.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define KEY_A 30
#define KEY_ESC 1
#define KEY_TAB 15
#define KEY_F1 59
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define REL_X 0
#define REL_Y 1
#define REL_WHEEL 8
#define REL_HWHEEL 6

struct post { unsigned kind, n; struct ps5wl_pad_event ev[8]; };
static struct post posts[256];
static unsigned nposts;
static int fail_posts;                    /* >0: that many next posts are refused */
static int post_rc;
static unsigned present_calls[PS5WL_PAD_COUNT], present_state[PS5WL_PAD_COUNT];
static int present_rc;
static unsigned rumble_calls;
static struct ps5wl_pad_rumble rumble_answer[PS5WL_PAD_COUNT];
static unsigned pad_errors;

static int sink_post(void *d, unsigned kind, const struct ps5wl_pad_event *ev, unsigned n) {
	(void)d;
	assert(n >= 1 && n <= 8);
	if (fail_posts > 0) { fail_posts--; return -ENXIO; }
	if (post_rc < 0) return post_rc;
	assert(nposts < sizeof(posts) / sizeof(posts[0]));
	posts[nposts].kind = kind; posts[nposts].n = n;
	memcpy(posts[nposts].ev, ev, n * sizeof(*ev));
	nposts++;
	return 0;
}
static int sink_present(void *d, unsigned slot, bool connected, const char *name) {
	(void)d; (void)name;
	present_calls[slot]++; present_state[slot] = connected;
	return present_rc;
}
static int sink_rumble(void *d, struct ps5wl_pad_rumble r[PS5WL_PAD_COUNT]) {
	(void)d; rumble_calls++;
	memcpy(r, rumble_answer, sizeof(rumble_answer));
	return 0;
}
static void sink_error(void *d, const char *what, unsigned slot, unsigned kind, int rc) { (void)d; (void)what; (void)slot; (void)kind; (void)rc; pad_errors++; }

static struct ps5wl_lane lane;
static void reset(void) {
	const struct ps5wl_lane_sink sink = { .post = sink_post, .pad_present = sink_present, .pad_rumble = sink_rumble, .pad_error = sink_error };
	ps5wl_lane_init(&lane, &sink);
	nposts = 0; fail_posts = 0; post_rc = 0; present_rc = 0; rumble_calls = 0; pad_errors = 0;
	memset(present_calls, 0, sizeof(present_calls)); memset(present_state, 0, sizeof(present_state));
	memset(rumble_answer, 0, sizeof(rumble_answer));
}
static void route(bool running, bool pointer, bool keyboard, bool pad, unsigned toplevels) {
	const struct ps5wl_lane_route r = { running, pointer, keyboard, pad, toplevels };
	ps5wl_lane_set_route(&lane, &r);
}
#define EVENT(p, i, t, c, v) assert(posts[p].ev[i].type == (t) && posts[p].ev[i].code == (c) && posts[p].ev[i].value == (v))

static void test_keyboard_owner(void) {
	unsigned chords = 0;
	reset();
	/* the guest does not own the keyboard: nothing is taken, nothing posted */
	assert(!ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && !ps5wl_lane_key(&lane, KEY_A, false, 0, &chords));
	assert(nposts == 0 && chords == 0);
	route(true, false, true, false, 1);
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords));
	assert(nposts == 1 && posts[0].kind == PS5WL_PAD_KEYBOARD && posts[0].n == 1);
	EVENT(0, 0, EV_KEY, KEY_A, 1);
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 1);       /* a repeated press is not sent twice */
	assert(ps5wl_lane_key(&lane, KEY_A, false, 0, &chords) && nposts == 2);
	EVENT(1, 0, EV_KEY, KEY_A, 0);
	assert(ps5wl_lane_key(&lane, KEY_A, false, 0, &chords) && nposts == 2);      /* a release of a key the guest never had down is not sent */
	assert(chords == 0);
	puts("lane: keyboard edges go to the guest exactly once, in order");
}

static void test_keyboard_chords(void) {
	unsigned chords = 0;
	reset();
	route(true, true, true, true, 3);
	/* Ctrl+Alt+Backspace: the compositor's (quit prompt), never the guest's, with its release */
	assert(ps5wl_lane_key(&lane, KR_KEYCODE_BACKSPACE, true, KR_MOD_CTRL | KR_MOD_ALT, &chords));
	assert(chords == PS5WL_LANE_CHORD_QUIT && nposts == 0);
	assert(ps5wl_lane_key(&lane, KR_KEYCODE_BACKSPACE, false, KR_MOD_CTRL | KR_MOD_ALT, &chords) && nposts == 0);
	/* plain Backspace, Alt+Backspace, Ctrl+Esc are the guest's */
	chords = 0;
	assert(ps5wl_lane_key(&lane, KR_KEYCODE_BACKSPACE, true, 0, &chords) && nposts == 1 && chords == 0);
	assert(ps5wl_lane_key(&lane, KR_KEYCODE_BACKSPACE, false, 0, &chords) && nposts == 2);
	assert(ps5wl_lane_key(&lane, KR_KEYCODE_BACKSPACE, true, KR_MOD_ALT, &chords) && nposts == 3 && chords == 0);
	assert(ps5wl_lane_key(&lane, KR_KEYCODE_BACKSPACE, false, KR_MOD_ALT, &chords) && nposts == 4);
	assert(ps5wl_lane_key(&lane, KEY_ESC, true, KR_MOD_CTRL, &chords) && nposts == 5 && chords == 0);
	assert(ps5wl_lane_key(&lane, KEY_ESC, false, 0, &chords) && nposts == 6);
	/* Alt+Esc and Logo+Esc quit */
	assert(ps5wl_lane_key(&lane, KEY_ESC, true, KR_MOD_ALT, &chords) && chords == PS5WL_LANE_CHORD_QUIT && nposts == 6);
	assert(ps5wl_lane_key(&lane, KEY_ESC, false, 0, &chords) && nposts == 6);
	chords = 0;
	assert(ps5wl_lane_key(&lane, KEY_ESC, true, KR_MOD_LOGO, &chords) && chords == PS5WL_LANE_CHORD_QUIT && nposts == 6);
	assert(ps5wl_lane_key(&lane, KEY_ESC, false, 0, &chords) && nposts == 6);
	/* Logo+Tab / Logo+F1 cycle the compositor's toplevels; Alt+Tab belongs to the guest (it has the focus) */
	chords = 0;
	assert(ps5wl_lane_key(&lane, KEY_TAB, true, KR_MOD_LOGO, &chords) && chords == PS5WL_LANE_CHORD_CYCLE && nposts == 6);
	assert(ps5wl_lane_key(&lane, KEY_TAB, false, 0, &chords) && nposts == 6);
	chords = 0;
	assert(ps5wl_lane_key(&lane, KEY_F1, true, KR_MOD_LOGO, &chords) && chords == PS5WL_LANE_CHORD_CYCLE && nposts == 6);
	assert(ps5wl_lane_key(&lane, KEY_F1, false, 0, &chords) && nposts == 6);
	chords = 0;
	assert(ps5wl_lane_key(&lane, KEY_TAB, true, KR_MOD_ALT, &chords) && nposts == 7 && chords == 0);
	assert(ps5wl_lane_key(&lane, KEY_TAB, false, KR_MOD_ALT, &chords) && nposts == 8);
	/* with one toplevel there is nothing to cycle: the key is the guest's */
	route(true, true, true, true, 1);
	assert(ps5wl_lane_key(&lane, KEY_TAB, true, KR_MOD_LOGO, &chords) && nposts == 9 && chords == 0);
	assert(ps5wl_lane_key(&lane, KEY_TAB, false, 0, &chords) && nposts == 10);
	puts("lane: the compositor's key chords are taken from the guest, with their releases, and only those");
}

static void test_route_release(void) {
	unsigned chords = 0;
	reset();
	route(true, true, true, true, 1);
	assert(ps5wl_lane_key(&lane, 29, true, 0, &chords) && ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 2);
	/* a chord press whose release is still owed to the compositor */
	assert(ps5wl_lane_key(&lane, KEY_ESC, true, KR_MOD_ALT, &chords) && chords);
	/* the focus leaves the guest: both keys are released in the guest, in the same call that publishes the route */
	const unsigned before = nposts;
	route(true, true, false, true, 1);
	assert(nposts == before + 1 && posts[before].kind == PS5WL_PAD_KEYBOARD && posts[before].n == 2);
	assert(posts[before].ev[0].code == 29 && posts[before].ev[1].code == KEY_A);
	assert(posts[before].ev[0].value == 0 && posts[before].ev[1].value == 0);
	/* from now on the keyboard is the compositor's: edges are refused, even the stale release of the chord key */
	assert(!ps5wl_lane_key(&lane, KEY_A, false, 0, &chords) && !ps5wl_lane_key(&lane, KEY_ESC, false, 0, &chords));
	assert(nposts == before + 1);
	/* a route that changes nothing posts nothing */
	route(true, true, false, true, 1);
	assert(nposts == before + 1);
	/* more than 8 keys held are released in batches of at most 8 */
	reset();
	route(true, false, true, false, 1);
	for (uint32_t k = 2; k < 14; k++) assert(ps5wl_lane_key(&lane, k, true, 0, &chords));
	nposts = 0;
	route(true, false, false, false, 1);
	assert(nposts == 2 && posts[0].n == 8 && posts[1].n == 4);
	/* the session going away forgets without posting */
	reset();
	route(true, true, true, false, 1);
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 1);
	route(false, true, true, true, 1);
	assert(nposts == 1);
	route(true, true, true, false, 1);
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 2);   /* a fresh press: the old one was forgotten */
	puts("lane: a device that leaves the guest is released in the guest first; a dead session is forgotten silently");
}

static void test_retry(void) {
	unsigned chords = 0;
	reset();
	route(true, false, true, false, 1);
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 1);
	fail_posts = 1;                          /* the core refuses the release */
	assert(ps5wl_lane_key(&lane, KEY_A, false, 0, &chords) && nposts == 1);
	ps5wl_lane_retry(&lane);                 /* next poll: offered again, delivered */
	assert(nposts == 2);
	EVENT(1, 0, EV_KEY, KEY_A, 0);
	ps5wl_lane_retry(&lane);
	assert(nposts == 2);
	/* a press the core refuses is dropped, not owed */
	fail_posts = 1;
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 2);
	assert(ps5wl_lane_key(&lane, KEY_A, false, 0, &chords) && nposts == 2);
	/* a new press while the old release is still owed first delivers the release */
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 3);
	fail_posts = 1;
	assert(ps5wl_lane_key(&lane, KEY_A, false, 0, &chords) && nposts == 3);
	assert(ps5wl_lane_key(&lane, KEY_A, true, 0, &chords) && nposts == 5);
	EVENT(3, 0, EV_KEY, KEY_A, 0);
	EVENT(4, 0, EV_KEY, KEY_A, 1);
	puts("lane: a refused release is offered again every poll; nothing is stacked");
}

static void test_pointer(void) {
	reset();
	assert(!ps5wl_lane_pointer(&lane, 5, -3, 0, 0) && !ps5wl_lane_button(&lane, 0, true) && nposts == 0);
	route(true, true, false, false, 1);
	assert(ps5wl_lane_pointer(&lane, 7, -3, 0, 0) && nposts == 1 && posts[0].kind == PS5WL_PAD_MOUSE && posts[0].n == 2);
	EVENT(0, 0, EV_REL, REL_X, 7);
	EVENT(0, 1, EV_REL, REL_Y, -3);
	assert(ps5wl_lane_pointer(&lane, 0, 0, 0, 0) && nposts == 1);            /* nothing to send */
	/* one wheel notch (SDK +1) is REL_WHEEL +1 and its hi-res event (the compositor path made the same numbers: -15 wl units, v120 -120, inverted for evdev), a tilt step REL_HWHEEL +1 */
	assert(ps5wl_lane_pointer(&lane, 0, 0, 1, 0) && nposts == 2);
	assert(posts[1].n == 2 && posts[1].ev[0].type == EV_REL && posts[1].ev[0].code == 0x0b && posts[1].ev[0].value == 120 &&
		posts[1].ev[1].code == REL_WHEEL && posts[1].ev[1].value == 1);
	assert(ps5wl_lane_pointer(&lane, 0, 0, 0, 1) && nposts == 3);
	assert(posts[2].ev[1].code == REL_HWHEEL && posts[2].ev[1].value == 1);
	/* buttons: left / right edges, repeats dropped, releases on route off */
	assert(ps5wl_lane_button(&lane, 0, true) && nposts == 4);
	EVENT(3, 0, EV_KEY, BTN_LEFT, 1);
	assert(ps5wl_lane_button(&lane, 0, true) && nposts == 4);
	assert(ps5wl_lane_button(&lane, 1, true) && nposts == 5);
	EVENT(4, 0, EV_KEY, BTN_RIGHT, 1);
	assert(ps5wl_lane_button(&lane, 1, false) && nposts == 6);
	assert(ps5wl_lane_button(&lane, 7, true) && nposts == 6);                /* not a button of this mouse */
	route(true, false, false, false, 1);                                     /* the pointer leaves the guest with BTN_LEFT down */
	assert(nposts == 7 && posts[6].kind == PS5WL_PAD_MOUSE);
	EVENT(6, 0, EV_KEY, BTN_LEFT, 0);
	assert(!ps5wl_lane_pointer(&lane, 1, 1, 0, 0) && !ps5wl_lane_button(&lane, 0, false) && nposts == 7);
	/* sub-count fractions are not the SDK's business: counts pass whole */
	route(true, true, false, false, 1);
	for (int i = 0; i < 100; i++) assert(ps5wl_lane_pointer(&lane, 1, 0, 0, 0));
	assert(nposts == 107);
	puts("lane: mouse counts, wheel and buttons reach the guest; leaving releases the buttons");
}

static struct ps5wl_lane_pad_in pad_in[PS5WL_PAD_COUNT];
static void pads_idle(void) {
	memset(pad_in, 0, sizeof(pad_in));
	for (unsigned i = 0; i < PS5WL_PAD_COUNT; i++)
		pad_in[i].sample.lx = pad_in[i].sample.ly = pad_in[i].sample.rx = pad_in[i].sample.ry = 128;
}

static void test_pads(void) {
	reset();
	pads_idle();
	/* a pad that is connected while the guest runs: presence, then the full report (all axes on the first sample) */
	route(true, false, false, true, 1);
	pad_in[0].epoch = 1;
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(present_calls[0] == 1 && present_state[0] == 1 && nposts >= 1);
	assert(posts[0].kind == PS5WL_PAD_GAMEPAD);
	const unsigned first = nposts;
	pad_in[0].sample.buttons = 0x4000;                                       /* Cross */
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts == first + 1 && posts[first].n == 1);
	EVENT(first, 0, EV_KEY, 0x130, 1);
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts == first + 1);                                             /* unchanged: nothing */
	/* the focus leaves the guest: the stream is released at once (Cross up, sticks centred), the pad stays plugged in */
	route(true, false, false, false, 1);
	assert(nposts > first + 1 && present_calls[0] == 1);
	assert(posts[first + 1].ev[0].type == EV_KEY && posts[first + 1].ev[0].code == 0x130 && posts[first + 1].ev[0].value == 0);
	const unsigned released = nposts;
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts == released);
	/* back: the stream resumes (a complete report after the release) */
	route(true, false, false, true, 1);
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts > released);
	/* the app loses the foreground: released, still plugged in; back: streams again */
	const unsigned b0 = nposts;
	ps5wl_lane_pads(&lane, false, pad_in);
	assert(nposts > b0);
	const unsigned b1 = nposts;
	ps5wl_lane_pads(&lane, false, pad_in);
	assert(nposts == b1);
	/* unplugged (epoch moves on): released, then presence off */
	ps5wl_lane_pads(&lane, true, pad_in);
	pad_in[0].epoch = 2;
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(present_calls[0] == 2 && present_state[0] == 0);
	/* a different pad takes the slot */
	pad_in[0].epoch = 3;
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(present_calls[0] == 3 && present_state[0] == 1);
	/* the second player is a gamepad kind of its own */
	pad_in[1].epoch = 1;
	const unsigned c0 = nposts;
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(present_calls[1] == 1 && nposts > c0 && posts[nposts - 1].kind == ps5wl_pad_gamepad_kind(1));
	puts("lane: pad presence, streaming, release on focus / foreground loss, slots");
}

static void test_pad_refusals(void) {
	reset();
	pads_idle();
	route(true, false, false, true, 1);
	pad_in[0].epoch = 1;
	present_rc = -ENXIO;                                                    /* presence refused: nothing streams, the next poll tries again */
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts == 0 && present_calls[0] == 1 && pad_errors == 1);
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts == 0 && present_calls[0] == 2 && pad_errors == 1);      /* the same errno is reported once */
	present_rc = 0;
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(present_calls[0] == 3 && nposts >= 1);
	/* a refused report is retried whole on the next poll */
	const unsigned n = nposts;
	pad_in[0].sample.buttons = 0x4000;
	fail_posts = 1;
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts == n);
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(nposts == n + 1);
	EVENT(n, 0, EV_KEY, 0x130, 1);
	/* the session ends: everything is forgotten; a new session sees a fresh pad */
	route(false, false, false, false, 1);
	ps5wl_lane_pads(&lane, true, pad_in);
	const unsigned m = nposts, calls = present_calls[0];
	route(true, false, false, true, 1);
	ps5wl_lane_pads(&lane, true, pad_in);
	assert(present_calls[0] == calls + 1 && nposts > m);
	puts("lane: refused presence / reports are retried; a new session starts clean");
}

static void test_rumble(void) {
	struct ps5wl_lane_rumble out[PS5WL_PAD_COUNT];
	reset();
	pads_idle();
	route(true, false, false, true, 1);
	assert(!ps5wl_lane_rumble(&lane, 1000000000ull, out) && rumble_calls == 0);   /* no pad plugged in the guest */
	pad_in[0].epoch = 1;
	ps5wl_lane_pads(&lane, true, pad_in);
	rumble_answer[0] = (struct ps5wl_pad_rumble){ 0xba00, 0x4300 };
	assert(ps5wl_lane_rumble(&lane, 1000000000ull, out) && rumble_calls == 1);
	assert(out[0].epoch == 1 && out[0].large == 0xba && out[0].small == 0x43 && out[1].epoch == 0);
	assert(!ps5wl_lane_rumble(&lane, 1000000000ull + 15000000ull, out) && rumble_calls == 1);   /* asked every 16 ms, not more */
	assert(ps5wl_lane_rumble(&lane, 1000000000ull + 16000000ull, out) && rumble_calls == 2);
	/* the focus leaves: the SDK's motors stop (one fresh all-zero answer), then silence */
	route(true, false, false, false, 1);
	assert(ps5wl_lane_rumble(&lane, 1100000000ull, out) && out[0].large == 0 && out[0].small == 0 && out[0].epoch == 0 && rumble_calls == 2);
	assert(!ps5wl_lane_rumble(&lane, 1200000000ull, out) && rumble_calls == 2);
	/* so does losing the foreground */
	route(true, false, false, true, 1);
	assert(ps5wl_lane_rumble(&lane, 1300000000ull, out) && rumble_calls == 3);
	ps5wl_lane_pads(&lane, false, pad_in);
	assert(ps5wl_lane_rumble(&lane, 1400000000ull, out) && out[0].large == 0 && rumble_calls == 3);
	puts("lane: rumble is fetched at 16 ms only while a pad streams, zero otherwise");
}

int main(void) {
	test_keyboard_owner();
	test_keyboard_chords();
	test_route_release();
	test_retry();
	test_pointer();
	test_pads();
	test_pad_refusals();
	test_rumble();
	puts("GUEST_LANE PASS");
	return 0;
}
