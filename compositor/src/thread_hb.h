/* Per-thread heartbeats: every compositor thread that can be stuck registers a slot and says what it is doing; the watchdog thread scans the
 * slots every 100 ms.  Until now only the wlroots thread was watched (safety.c's 100 ms timer), so a stuck display, session or input thread was
 * invisible, and the watchdog muted itself during HALT and teardown.
 *
 * A thread is STALLED when it is not idle and its last beat is older than its threshold.  It beats by entering/leaving a phase (a named stretch of
 * work: "SubmitFlip", "halt", ...), by calling ps5_hb_beat from its loop, or by being idle (blocked waiting for work on purpose: exempt).
 * Everything is a relaxed atomic: nothing here takes a lock or allocates, any thread may call it, and the scan never blocks the scanned.
 * Host-tested by compositor/tests/thread-hb-host.c. */
#ifndef PS5WL_THREAD_HB_H
#define PS5WL_THREAD_HB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS5_HB_MAX 16

struct ps5_hb;

/* Registers the calling thread's slot (names are string literals; threshold_ms 0: 1000). NULL when the table is full. Safe from any thread. */
struct ps5_hb *ps5_hb_register(const char *name, unsigned threshold_ms);
void ps5_hb_enter(struct ps5_hb *hb, const char *phase);   /* busy in `phase` (a string literal) */
void ps5_hb_leave(struct ps5_hb *hb);                      /* back in the loop: a beat, phase cleared */
void ps5_hb_beat(struct ps5_hb *hb);
void ps5_hb_idle(struct ps5_hb *hb);                       /* blocked waiting for work on purpose: never stalled until ps5_hb_busy */
void ps5_hb_busy(struct ps5_hb *hb);                       /* work arrived: a beat */

enum ps5_hb_event { PS5_HB_STALL_BEGIN = 1, PS5_HB_STALL_ONGOING, PS5_HB_STALL_RECOVERED };
struct ps5_hb_report {
	enum ps5_hb_event event;
	const char *name;
	const char *phase;      /* "" when none */
	uint64_t ms;            /* BEGIN/ONGOING: how long without a beat; RECOVERED: how long the stall lasted */
};
/* The watchdog's scan (one thread): reports each stall once, again every 10 s while it lasts, and its end. Returns the number of reports
 * written (at most `max`). now_ms: CLOCK_MONOTONIC. */
unsigned ps5_hb_scan(uint64_t now_ms, struct ps5_hb_report *out, unsigned max);
/* `fe: threads name=max_gap_ms/stalls ...` for the window since the last call (the gaps between beats, the stalls begun); returns the length,
 * 0 when there is nothing to say (no stall and every gap below 250 ms). */
size_t ps5_hb_format(char *buf, size_t cap, uint64_t now_ms);

#endif
