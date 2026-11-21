/* Pure keyboard edge bookkeeping, shared by the PS5 poller and host tests. */
#ifndef PS5WL_KEYBOARD_STATE_H
#define PS5WL_KEYBOARD_STATE_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define PS5WL_KEY_LIMIT 768 /* Linux KEY_MAX + 1 */

struct ps5wl_key_state {
	bool forwarded[PS5WL_KEY_LIMIT];
	bool suppressed[PS5WL_KEY_LIMIT];
	unsigned suppressed_count;
};

typedef void (*ps5wl_key_release)(void *data, uint32_t code);

/* A released client key cannot be delivered again until a new physical down. */
static inline void ps5wl_key_state_release_all(struct ps5wl_key_state *state,
		ps5wl_key_release release, void *data) {
	for (uint32_t code = 0; code < PS5WL_KEY_LIMIT; ++code) {
		if (!state->forwarded[code]) continue;
		state->forwarded[code] = false;
		if (!state->suppressed[code]) {
			state->suppressed[code] = true;
			state->suppressed_count++;
		}
		release(data, code);
	}
}

static inline bool ps5wl_key_state_route(struct ps5wl_key_state *state,
		uint32_t code, bool down, bool modal) {
	if (code >= PS5WL_KEY_LIMIT) return false;
	if (down) {
		if (modal) {
			if (!state->suppressed[code]) {
				state->suppressed[code] = true;
				state->suppressed_count++;
			}
			return false;
		}
		if (state->suppressed[code] || state->forwarded[code]) return false;
		state->forwarded[code] = true;
		return true;
	}
	bool forwarded = state->forwarded[code];
	state->forwarded[code] = false;
	if (state->suppressed[code]) {
		state->suppressed[code] = false;
		state->suppressed_count--;
	}
	return forwarded;
}

static inline bool ps5wl_key_state_suppressed(const struct ps5wl_key_state *state) {
	return state->suppressed_count != 0;
}

typedef void (*ps5wl_hid_edge)(void *data, unsigned usage, uint16_t code,
		bool down, bool send);

/* The SDK reports a set, not ordered edges. Coalesce two HID usages that map
 * to the same evdev code, and release ordinary keys before their modifiers. */
static inline void ps5wl_hid_reconcile(bool held[256], const bool next[256],
		const uint16_t map[256], ps5wl_hid_edge edge, void *data) {
	for (unsigned phase = 0; phase < 4; ++phase) {
		bool down = phase >= 2;
		bool modifier = phase == 1 || phase == 2;
		unsigned begin = modifier ? 224 : 4;
		unsigned end = modifier ? 232 : 224;
		for (unsigned usage = begin; usage < end; ++usage) {
			if (held[usage] == next[usage] || next[usage] != down) continue;
			uint16_t code = map[usage];
			bool old_code = false, new_code = false;
			if (code) for (unsigned other = 4; other < 232; ++other) {
				if (map[other] != code) continue;
				old_code |= held[other];
				new_code |= next[other];
			}
			bool first = true;
			if (code) for (unsigned other = begin; other < usage; ++other)
				if (map[other] == code && held[other] != next[other] &&
						next[other] == down) first = false;
			bool send = first && code && old_code != new_code && new_code == down;
			edge(data, usage, code, down, send);
		}
	}
	memcpy(held, next, 256 * sizeof(*held));
}
#endif
