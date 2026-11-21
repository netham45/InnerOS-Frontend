/* Host-only edge test of the state machines used by PS5 input and seat routing. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../src/backend/ps5/keyboard_state.h"

struct counts { unsigned down[PS5WL_KEY_LIMIT], up[PS5WL_KEY_LIMIT]; };
static void release(void *data, uint32_t code) {
	struct counts *counts = data;
	assert(code < PS5WL_KEY_LIMIT);
	counts->up[code]++;
}
static void physical_edge(void *data, unsigned usage, uint16_t code,
		bool down, bool send) {
	struct counts *counts = data;
	(void)usage;
	if (send) {
		assert(code < PS5WL_KEY_LIMIT);
		if (down) counts->down[code]++;
		else counts->up[code]++;
	}
}
static void route(struct ps5wl_key_state *state, struct counts *counts,
		unsigned code, bool down, bool swallowed) {
	if (ps5wl_key_state_route(state, code, down, swallowed)) {
		if (down) counts->down[code]++;
		else counts->up[code]++;
	}
}
int main(void) {
	/* Error and disconnection both reconcile to an empty SDK set, once. */
	uint16_t map[256] = {[4] = 30, [49] = 43, [50] = 43,
		[70] = 99, [226] = 56};
	bool held[256] = {0}, next[256] = {0};
	struct counts phys = {0};
	next[226] = next[70] = true;
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	assert(phys.down[56] == 1 && phys.down[99] == 1);
	memset(next, 0, sizeof(next)); /* sceKeyboardReadState error */
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	assert(phys.up[56] == 1 && phys.up[99] == 1);
	next[226] = next[70] = true; /* reconnect: still physically held */
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	assert(phys.down[56] == 2 && phys.down[99] == 2);
	memset(next, 0, sizeof(next)); /* reconnect -> unplug */
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	assert(phys.up[56] == 2 && phys.up[99] == 2);
	next[49] = next[50] = true; /* two usages with one evdev code */
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	assert(phys.down[43] == 1);
	next[49] = false;
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	assert(phys.up[43] == 0);
	next[50] = false;
	ps5wl_hid_reconcile(held, next, map, physical_edge, &phys);
	assert(phys.up[43] == 1);

	struct ps5wl_key_state seat = {0};
	struct counts client = {0};
	route(&seat, &client, 56, true, false); /* Alt down to guest */
	route(&seat, &client, 30, true, false);
	ps5wl_key_state_release_all(&seat, release, &client); /* prompt/focus */
	ps5wl_key_state_release_all(&seat, release, &client);
	assert(client.up[56] == 1 && client.up[30] == 1);
	assert(ps5wl_key_state_suppressed(&seat));
	route(&seat, &client, 56, false, true); /* physical Alt up under modal */
	route(&seat, &client, 30, false, false); /* prompt dismissed before 'a' up */
	assert(client.up[56] == 1 && client.up[30] == 1);
	route(&seat, &client, 1, true, true); /* prompt answer down */
	route(&seat, &client, 1, false, false); /* answer up after dismissal */
	assert(client.down[1] == 0 && client.up[1] == 0);
	assert(!ps5wl_key_state_suppressed(&seat));
	route(&seat, &client, 56, true, false);
	route(&seat, &client, 56, true, false); /* no duplicate press */
	route(&seat, &client, 56, false, false);
	route(&seat, &client, 56, false, false); /* no orphan release */
	assert(client.down[56] == 2 && client.up[56] == 2);
	/* Focus loss while held, return to focus before physical release. */
	route(&seat, &client, 30, true, false);
	ps5wl_key_state_release_all(&seat, release, &client);
	route(&seat, &client, 30, true, false); /* physical repeat is not a new down */
	route(&seat, &client, 30, false, false);
	assert(client.down[30] == 2 && client.up[30] == 2);
	/* If a modal becomes visible during a forwarded press, its up is
	 * still paired; the subsequent up must not be delivered twice. */
	route(&seat, &client, 30, true, false);
	route(&seat, &client, 30, false, true);
	route(&seat, &client, 30, false, false);
	assert(client.down[30] == 3 && client.up[30] == 3);
	puts("keyboard-state: all cases passed");
	return 0;
}
