/* Frontend beacon (metrics plan FB1/K7): one `fe: beacon` line per second from the watchdog thread, so the last state before an unclean end does not
 * depend on the diagnostics worker, the Wayland loop or the manager's collector (each of which stops first in a freeze).
 *
 *   fe: beacon seq= up_ms= rss_kb= vsz_kb= thr= flex_avail= diag_skipped= hb_age_ms= win= win_off_ms= ring_head= lost_lines= stderr_lines= stderr_bytes= ctl_inflight=
 *   fe: beacon-map seq= direct_pool= direct_largest_free= direct_largest_start= direct_rc=        (every 5th beacon)
 *   fe: prt / fe: gpuq ...                                   (every beacon, from the RADV export ps5wl_radv_prt_state / ps5wl_radv_queue_state)
 *   fe: sce / fe: obj / fe: flip / fe: ctl / fe: rammap ...  (every 5th beacon: RADV exports ps5wl_radv_sce_state / ps5wl_radv_obj_state, backend and ctl ledgers)
 *
 * Nothing here takes a lock the compositor can hold or makes a ctl call.  Absent producers (a Mesa build without the exports, a host test without the
 * ledgers) are skipped.  Each line is at most FE_BEACON_LINE_MAX bytes. */
#ifndef PS5WL_FE_BEACON_H
#define PS5WL_FE_BEACON_H

#include <stddef.h>
#include <stdint.h>

#define FE_BEACON_LINE_MAX 700
#define FE_BEACON_RECENT 8

struct fe_beacon_sample {
	uint64_t seq, up_ms;
	int64_t rss_kb, vsz_kb;        /* -1: not read */
	int thr;                       /* -1: not read */
	int64_t flex_avail;            /* bytes; -1: not read */
	unsigned diag_skipped;
	int64_t hb_age_ms;
	int win;                       /* inside a pf window now */
	int64_t win_off_ms;            /* ms since the last window closed (0 inside one) */
	uint64_t ring_head, lost_lines, stderr_lines, stderr_bytes;
	char ctl_inflight[48];         /* "0" or op/cmd@tid:age_ms of the oldest ctl call inside the core */
};

/* The `fe: beacon` line, without a newline; returns the length (snprintf-style, never more than cap - 1). */
size_t fe_beacon_format(char *buf, size_t cap, const struct fe_beacon_sample *s);

/* The `fe: rss-split` line (RSS less the sparse zero-block aliases) from a RADV `prt` line, without a newline; 0 when it cannot be made. See fe_beacon.c. */
size_t fe_rss_split_format(char *buf, size_t cap, int64_t rss_kb, const char *prt);

/* Called by the watchdog roughly every 100 ms; emits when a second has passed since the last beacon. now_ms/heartbeat_ms: CLOCK_MONOTONIC ms. */
void ps5wl_fe_beacon_tick(long now_ms, long heartbeat_ms);

/* The last (up to FE_BEACON_RECENT, at most `max`) beacon lines, oldest first, newline-terminated, for a deep capture.  Returns the bytes written. */
size_t ps5wl_fe_beacon_recent(unsigned max, char *buf, size_t cap);

#endif
