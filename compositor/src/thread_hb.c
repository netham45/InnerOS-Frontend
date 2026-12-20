#include "thread_hb.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct ps5_hb {
	const char *name;
	unsigned threshold_ms;
	_Atomic uint64_t last_ms;          /* the last beat (0: never) */
	_Atomic uint64_t max_gap_ms;       /* largest gap between two beats since the last ps5_hb_format */
	const char *_Atomic phase;
	atomic_bool idle;
	/* scan thread only */
	bool stalled;
	uint64_t stall_began_ms, next_report_ms;
	unsigned stalls_window;
};

static struct ps5_hb slots[PS5_HB_MAX];
static atomic_uint nslots;

static uint64_t clock_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

struct ps5_hb *ps5_hb_register(const char *name, unsigned threshold_ms) {
	const unsigned i = atomic_fetch_add(&nslots, 1);

	if (i >= PS5_HB_MAX) {
		atomic_store(&nslots, PS5_HB_MAX);
		return NULL;
	}
	struct ps5_hb *hb = &slots[i];
	hb->name = name;
	hb->threshold_ms = threshold_ms ? threshold_ms : 1000;
	atomic_store_explicit(&hb->last_ms, clock_ms(), memory_order_release);   /* a slot is live once its beat is set: the scan skips last_ms == 0 */
	return hb;
}

static void note(struct ps5_hb *hb) {
	const uint64_t now = clock_ms();
	const uint64_t last = atomic_exchange_explicit(&hb->last_ms, now, memory_order_acq_rel);
	if (last && now > last && now - last > atomic_load_explicit(&hb->max_gap_ms, memory_order_relaxed))
		atomic_store_explicit(&hb->max_gap_ms, now - last, memory_order_relaxed);
}

void ps5_hb_enter(struct ps5_hb *hb, const char *phase) {
	if (!hb) return;
	atomic_store_explicit(&hb->phase, phase, memory_order_relaxed);
	note(hb);
}
void ps5_hb_leave(struct ps5_hb *hb) {
	if (!hb) return;
	atomic_store_explicit(&hb->phase, NULL, memory_order_relaxed);
	note(hb);
}
void ps5_hb_beat(struct ps5_hb *hb) {
	if (hb) note(hb);
}
void ps5_hb_idle(struct ps5_hb *hb) {
	if (!hb) return;
	note(hb);
	atomic_store_explicit(&hb->idle, true, memory_order_release);
}
void ps5_hb_busy(struct ps5_hb *hb) {
	if (!hb) return;
	atomic_store_explicit(&hb->idle, false, memory_order_release);
	/* The time spent idle is not a gap: restart the clock without recording one. */
	atomic_store_explicit(&hb->last_ms, clock_ms(), memory_order_release);
}

unsigned ps5_hb_scan(uint64_t now_ms, struct ps5_hb_report *out, unsigned max) {
	unsigned n = 0;
	const unsigned count = atomic_load(&nslots) < PS5_HB_MAX ? atomic_load(&nslots) : PS5_HB_MAX;

	for (unsigned i = 0; i < count && n < max; i++) {
		struct ps5_hb *hb = &slots[i];
		const uint64_t last = atomic_load_explicit(&hb->last_ms, memory_order_acquire);
		if (!last) continue;
		const char *phase = atomic_load_explicit(&hb->phase, memory_order_relaxed);
		const bool idle = atomic_load_explicit(&hb->idle, memory_order_acquire);
		const uint64_t age = now_ms > last ? now_ms - last : 0;
		const bool stalled = !idle && age > hb->threshold_ms;
		if (stalled && !hb->stalled) {
			hb->stalled = true;
			hb->stall_began_ms = last;
			hb->next_report_ms = now_ms + 10000;
			hb->stalls_window++;
			out[n++] = (struct ps5_hb_report){ PS5_HB_STALL_BEGIN, hb->name, phase ? phase : "", age };
		} else if (stalled && now_ms >= hb->next_report_ms) {
			hb->next_report_ms = now_ms + 10000;
			out[n++] = (struct ps5_hb_report){ PS5_HB_STALL_ONGOING, hb->name, phase ? phase : "", age };
		} else if (!stalled && hb->stalled) {
			hb->stalled = false;
			out[n++] = (struct ps5_hb_report){ PS5_HB_STALL_RECOVERED, hb->name, "", last > hb->stall_began_ms ? last - hb->stall_began_ms : 0 };
		}
	}
	return n;
}

size_t ps5_hb_format(char *buf, size_t cap, uint64_t now_ms) {
	size_t at = 0;
	bool any = false;
	const unsigned count = atomic_load(&nslots) < PS5_HB_MAX ? atomic_load(&nslots) : PS5_HB_MAX;

	(void)now_ms;
	if (cap < 32) return 0;
	at += (size_t)snprintf(buf, cap, "fe: threads");
	for (unsigned i = 0; i < count && at + 48 < cap; i++) {
		struct ps5_hb *hb = &slots[i];
		const uint64_t gap = atomic_exchange_explicit(&hb->max_gap_ms, 0, memory_order_relaxed);
		const unsigned stalls = hb->stalls_window;
		hb->stalls_window = 0;
		if (gap >= 250 || stalls) any = true;
		at += (size_t)snprintf(buf + at, cap - at, " %s=%" PRIu64 "/%u", hb->name, gap, stalls);
	}
	return any ? at : 0;
}
