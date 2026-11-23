/* DualSense touchpad -> guest "LKL virtio touchpad" (two MT slots, native pad
 * coordinates 0..1919 x 0..1079, BTN_TOUCH / TOOL_FINGER / TOOL_DOUBLETAP,
 * ABS_X/Y primary pointer, BTN_LEFT = pad press) as the guest's evdev core
 * reconstructs it: the events of every returned batch (the core appends
 * SYN_REPORT after each) are applied to an MT slot model and, after the batch
 * sequence of one SDK sample, the model must equal that sample exactly:
 * contacts, tracking ids, positions (identity mapping, clamped to the device
 * range), tool keys, primary pointer, click. Invariants that libinput needs:
 * a frame never carries a new tracking id without both coordinates, a tracking
 * id is never reused by a different finger while still active, and the final
 * lift releases every tool/touch key. Random finger paths include SDK record
 * order swaps, lifts, third fingers (ignored), out-of-range coordinates and
 * id reuse. */
#include "../src/backend/ps5/pad_events.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EV_KEY 1
#define EV_ABS 3
#define BTN_LEFT 0x110
#define BTN_TOUCH 0x14a
#define BTN_TOOL_FINGER 0x145
#define BTN_TOOL_DOUBLETAP 0x14d
#define ABS_X 0
#define ABS_Y 1
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39
#define MAXX 1919
#define MAXY 1079

struct slot { int id, x, y; };
struct model {
	int cur_slot;
	struct slot slot[2];
	int abs_x, abs_y;
	int touch, finger, doubletap, left;
};

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void apply(struct model *m, const struct ps5wl_pad_batch *b) {
	/* per-frame invariant: a slot that gets a NEW tracking id in this frame must also get X and Y in it */
	int new_id_slot = -1; int got_x[2] = {0, 0}, got_y[2] = {0, 0};
	for (unsigned i = 0; i < b->count; i++) {
		const struct ps5wl_pad_event *e = &b->event[i];
		if (e->type == EV_ABS) {
			switch (e->code) {
			case ABS_MT_SLOT: assert(e->value >= 0 && e->value < 2); m->cur_slot = e->value; break;
			case ABS_MT_TRACKING_ID:
				if (e->value >= 0) {
					assert(m->slot[m->cur_slot].id < 0);                    /* never a new id over an active contact */
					new_id_slot = m->cur_slot;
				}
				m->slot[m->cur_slot].id = e->value;
				break;
			case ABS_MT_POSITION_X: assert(e->value >= 0 && e->value <= MAXX); m->slot[m->cur_slot].x = e->value; got_x[m->cur_slot] = 1; break;
			case ABS_MT_POSITION_Y: assert(e->value >= 0 && e->value <= MAXY); m->slot[m->cur_slot].y = e->value; got_y[m->cur_slot] = 1; break;
			case ABS_X: assert(e->value >= 0 && e->value <= MAXX); m->abs_x = e->value; break;
			case ABS_Y: assert(e->value >= 0 && e->value <= MAXY); m->abs_y = e->value; break;
			default: assert(0);
			}
		} else if (e->type == EV_KEY) {
			switch (e->code) {
			case BTN_TOUCH: m->touch = e->value; break;
			case BTN_TOOL_FINGER: m->finger = e->value; break;
			case BTN_TOOL_DOUBLETAP: m->doubletap = e->value; break;
			case BTN_LEFT: m->left = e->value; break;
			default: assert(0);
			}
		} else assert(0);
	}
	if (new_id_slot >= 0) assert(got_x[new_id_slot] && got_y[new_id_slot]);     /* libinput's >20 mm jump rejection */
}

static unsigned long long rng = 88172645463325252ull;
static unsigned rnd(unsigned m) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (unsigned)(rng % m); }

int main(void) {
	struct ps5wl_pad_state st = {0};
	struct model m = {0};
	m.slot[0].id = m.slot[1].id = -1;
	struct ps5wl_pad_batches out;
	struct { int id, x, y; } f[3];
	unsigned nfingers = 0, next_id = 1, samples = 0;
	int click = 0;

	for (unsigned step = 0; step < 300000; step++) {
		/* evolve the physical contacts */
		unsigned r = rnd(100);
		if (r < 8 && nfingers < 3) {                            /* a finger lands (a third one is reported by the SDK but ignored) */
			f[nfingers].id = (int)(next_id++ % 250) + 1;
			f[nfingers].x = (int)rnd(1920); f[nfingers].y = (int)rnd(1080);
			if (rnd(10) == 0) { f[nfingers].x = rnd(2) ? 0 : MAXX; f[nfingers].y = rnd(2) ? 0 : MAXY; }
			nfingers++;
		} else if (r < 14 && nfingers) {                        /* a finger lifts */
			unsigned k = rnd(nfingers);
			for (unsigned i = k; i + 1 < nfingers; i++) f[i] = f[i + 1];
			nfingers--;
		} else if (r < 16) click = !click;
		for (unsigned i = 0; i < nfingers; i++) {
			f[i].x = clampi(f[i].x + (int)rnd(81) - 40, 0, MAXX);
			f[i].y = clampi(f[i].y + (int)rnd(81) - 40, 0, MAXY);
			if (rnd(2000) == 0) { f[i].x += 4000; }               /* garbage beyond the device range */
		}
		struct ps5wl_pad_sample smp = {.lx = 128, .ly = 128, .rx = 128, .ry = 128, .buttons = click ? PS5WL_PAD_TOUCH_PRESS : 0};
		smp.fingers = (uint8_t)nfingers;
		unsigned order[2] = {0, 1};
		if (nfingers >= 2 && rnd(4) == 0) { order[0] = 1; order[1] = 0; }       /* the SDK reorders its two records */
		for (unsigned i = 0; i < 2 && i < nfingers; i++) {
			smp.touch[i].x = (uint16_t)f[order[i]].x; smp.touch[i].y = (uint16_t)f[order[i]].y; smp.touch[i].id = (uint8_t)f[order[i]].id;
		}
		ps5wl_pad_events(&st, &smp, &out);
		for (unsigned b = 0; b < out.count; b++) {
			if (out.batch[b].kind == PS5WL_PAD_TOUCHPAD) apply(&m, &out.batch[b]);
		}
		samples++;
		/* the model equals the SDK sample */
		unsigned tracked = nfingers > 2 ? 2 : nfingers;
		int active = (m.slot[0].id >= 0) + (m.slot[1].id >= 0);
		assert((unsigned)active == tracked);
		for (unsigned k = 0; k < tracked; k++) {
			int ok = 0;
			for (unsigned s = 0; s < 2; s++)
				if (m.slot[s].id == smp.touch[k].id) {
					assert(m.slot[s].x == clampi(smp.touch[k].x, 0, MAXX) && m.slot[s].y == clampi(smp.touch[k].y, 0, MAXY));
					ok = 1;
				}
			assert(ok);                                                 /* identity mapping, clamped to the device range */
		}
		assert(m.touch == (tracked > 0));
		assert(m.finger == (tracked == 1));
		assert(m.doubletap == (tracked == 2));
		assert(m.left == click);
		if (tracked) {                                                  /* ABS_X/Y follow the lowest active slot (INPUT_MT_POINTER) */
			int p = m.slot[0].id >= 0 ? 0 : 1;
			assert(m.abs_x == m.slot[p].x && m.abs_y == m.slot[p].y);
		}
	}
	printf("touchpad model: %u random samples (2 MT slots, id reuse, record swaps, 3rd finger, out-of-range): the guest's slot state equals the SDK contacts, identity mapping 0..1919 x 0..1079, tool keys and click exact\n", samples);

	/* corners map to the device extremes exactly, in both axes. */
	struct ps5wl_pad_state s2 = {0};
	struct ps5wl_pad_sample c = {.lx = 128, .ly = 128, .rx = 128, .ry = 128, .fingers = 1};
	static const int cx[4] = {0, MAXX, 0, MAXX}, cy[4] = {0, 0, MAXY, MAXY};
	for (unsigned i = 0; i < 4; i++) {
		memset(&s2, 0, sizeof(s2));
		c.touch[0] = (struct ps5wl_pad_finger){.id = (uint8_t)(i + 1), .x = (uint16_t)cx[i], .y = (uint16_t)cy[i]};
		ps5wl_pad_events(&s2, &c, &out);
		struct model mm = {0}; mm.slot[0].id = mm.slot[1].id = -1;
		for (unsigned b = 0; b < out.count; b++) if (out.batch[b].kind == PS5WL_PAD_TOUCHPAD) apply(&mm, &out.batch[b]);
		assert(mm.slot[0].x == cx[i] && mm.slot[0].y == cy[i] && mm.abs_x == cx[i] && mm.abs_y == cy[i]);
	}
	puts("touchpad model: the four pad corners arrive as (0|1919, 0|1079) exactly");
	puts("PAD_TOUCHPAD_MODEL PASS");
	return 0;
}
