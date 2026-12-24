/*
 * Which guest-session ops this build uses, if any.
 *
 * Host builds: session_cmd.c, configured from the environment (the FreeBSD tier maps each op to an lklctl command).
 * PS5 builds: session_ps5.c (the loader's ml_attach + the core's control ops) when configured with -Dsession=true.
 * Returns NULL when no session is configured: ps5wl then runs as a plain compositor and Quit just ends it.
 */
#ifndef PS5WL_SESSION_OPS_H
#define PS5WL_SESSION_OPS_H

#include <stddef.h>
#include "session.h"

const struct ps5wl_session_ops *ps5wl_session_ops_default(void);
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
#include "deep_trigger.h"
/* The startup worker publishes attach/BIND before the event-loop thread
 * reads the core's printk ring; only spawn journalctl after BOOT returns. */
bool ps5wl_session_log_ready(void);
/* The caller forwards the core's `pf core hb` lines itself; the PF follower skips them. */
void ps5wl_session_core_hb_direct(void);
void ps5wl_session_log_booted(void);
void ps5wl_session_log_poll(void);
/* The Wayland timer only queues one diagnostic tick. Core console reads,
 * guest snapshots and their SPAWN/WAIT calls run on this separate worker;
 * completion is reported through a nonblocking fd event. */
int ps5wl_session_diag_start(struct wl_event_loop *loop);
void ps5wl_session_diag_request(void);
/* After wl_display_run returned, before HALT: one bounded final ring drain on the diagnostics worker. */
void ps5wl_session_final_log_drain(void);
int ps5wl_session_diag_stop(void);
void ps5wl_session_diag_cleanup(void);
/* One-shot independent STATE/census/lease/core-threads capture. Waits at most
 * five seconds even if the regular diagnostics worker is blocked. */
void ps5wl_session_pre_halt_capture(void);
/* Metrics plan section 4: a triggered deep snapshot (STATE, census, leases, core threads, SNAP_EXT_USER/PERF, fd census, the sampler's last minute, the
 * frontend beacons, and one guest process through /dev/kmsg). Any thread, never blocks: rate-limited once per 60 s per class, three per boot per class,
 * one at a time (deep_trigger.h). cls is a DEEP_T* class; reason a short [A-Za-z0-9.-] tag. */
void ps5wl_session_deep_request(unsigned cls, const char *reason);
/* Diagnostic ticks not queued (worker busy, stopped or queue contended): the frontend beacon's diag_skipped, lock-free. */
unsigned ps5wl_session_diag_skipped(void);
/* The independent watchdog asks the attached app's own vector to halt a
 * stalled BOOT; it retries EBUSY before any donation can be returned. */
int ps5wl_session_halt_boot_once(void);
struct ps5wl_pad_event;
/* Main-loop-only DualSense batches, directly into the opt-in virtio-input
 * devices; the core appends the EV_SYN/SYN_REPORT for each <=8-event batch. */
int ps5wl_session_post_input(unsigned kind, const struct ps5wl_pad_event *events, unsigned count);
struct ps5wl_pad_rumble;
int ps5wl_session_pad_present(unsigned slot, bool connected, const char *name);
int ps5wl_session_pad_rumble(struct ps5wl_pad_rumble *rumble);
/* The guest's written data goes to its disks; freeze: and its filesystems stay clean there, writers waiting, until a call without freeze.
 * timeout_ms 0 only starts it. 0, or -EBUSY when it goes on in the core. */
int ps5wl_session_storage(bool freeze, unsigned timeout_ms);
/* Player `slot`'s DualShock 4 on Bluetooth rumbles through the core (LKL_BRIDGE_A_PAD_DS4_RUMBLE): 0 or a negative errno. */
int ps5wl_session_pad_ds4_rumble(unsigned slot, uint64_t addr, uint8_t strong, uint8_t weak);
/* The installer sends a single fully preflighted fixed-path recipe over a
 * private native socket only when PS5WL_SCRIPTED_INPUT=1. */
int ps5wl_session_script_submit(const char *data, size_t len);
#ifdef PS5WL_BOOT_RECIPE_TEST
void ps5wl_session_script_test_tick(void);
void ps5wl_session_script_test_expire(void);
void ps5wl_session_script_test_skip_delay(void);
bool ps5wl_session_script_test_at_delay(void);
void ps5wl_session_script_test_close(void);
#endif
/* Once per long scene gap, profile image only: spawn bounded 10s tracefs
 * capture asynchronously; never block the compositor or touch user root. */
void ps5wl_session_trace_request(void);
#endif

#endif
