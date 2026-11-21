/*
 * Which guest-session ops this build uses, if any.
 *
 * Host builds: session_cmd.c, configured from the environment (the FreeBSD tier maps each op to an lklctl command).
 * PS5 builds: session_ps5.c (the loader's ml_attach + the core's control ops) when configured with -Dsession=true.
 * Returns NULL when no session is configured: ps5wl then runs as a plain compositor and Quit just ends it.
 */
#ifndef PS5WL_SESSION_OPS_H
#define PS5WL_SESSION_OPS_H

#include "session.h"

const struct ps5wl_session_ops *ps5wl_session_ops_default(void);
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
/* The startup worker publishes attach/BIND before the event-loop thread
 * reads the core's printk ring; only spawn journalctl after BOOT returns. */
bool ps5wl_session_log_ready(void);
void ps5wl_session_log_booted(void);
void ps5wl_session_log_poll(void);
/* The independent watchdog asks the attached app's own vector to halt a
 * stalled BOOT; it retries EBUSY before any donation can be returned. */
int ps5wl_session_halt_boot_once(void);
struct ps5wl_pad_event;
/* Main-loop-only DualSense batches, directly into the opt-in virtio-input
 * devices; the core appends the EV_SYN/SYN_REPORT for each <=8-event batch. */
int ps5wl_session_post_input(unsigned kind, const struct ps5wl_pad_event *events, unsigned count);
/* Once per long scene gap, profile image only: spawn bounded 10s tracefs
 * capture asynchronously; never block the compositor or touch user root. */
void ps5wl_session_trace_request(void);
#endif

#endif
