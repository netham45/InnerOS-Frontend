/* SystemService event receiver: sceSystemServiceGetStatus / sceSystemServiceReceiveEvent, as the shipping PS5 title
 * God of War polls them (eboot @0x54d019 GetStatus, @0x54d084 ReceiveEvent: GetStatus gives eventNum, then that many
 * ReceiveEvent calls). Every event is logged with its raw type and leading data bytes so a log shows exactly what the
 * console sends on a SceShellUI restart. No SDK symbol is referenced here: the SDK binding is an ops table, so the
 * receiver and its polling thread run unchanged against a mock in the host tests.
 *
 * Status layout, from the eboot's reads of the buffer GetStatus fills: int32 eventNum at +0, uint8 isSystemUiOverlaid
 * at +4, uint8 isInBackgroundExecution at +5. The buffers here are larger than any SDK revision's struct.
 *
 * What the console does with the app (SceShellCore and SceSysCore 10.60, and 42 background events in the console logs):
 * - Background (the PS button, the home screen): only isInBackgroundExecution changes. The app and the guest go on at
 *   full speed, for minutes.
 * - Close, power off, rest mode: SceShellCore suspends the app first. An app that called
 *   sceSystemServiceEnableSuspendNotification gets PS5_SYSEVENT_PRE_SUSPEND and up to 15 s, until it calls
 *   sceSystemServiceDeclareReadyForSuspend; after 15 s without that call it is crashed. Without the notification it is
 *   suspended at once. The event does not say which of the three it is.
 * - Close and power off then kill the app (SIGKILL), 0.9 to 1.4 s after it went to the background. Rest mode does not:
 *   PS5_SYSEVENT_RESUME follows. */
#ifndef PS5WL_SYSEVENT_H
#define PS5WL_SYSEVENT_H
#include <stdbool.h>
#include <stdint.h>

#define PS5_SYSEVENT_STATUS_BYTES 512
#define PS5_SYSEVENT_EVENT_BYTES 0x2100   /* SceSystemServiceEvent is 0x2008 bytes in the eboot's frame */
#define PS5_SYSEVENT_MAX_PER_POLL 64
#define PS5_SYSEVENT_RAW_LOG_BYTES 32
#define PS5_SYSEVENT_RESUME 0x10000000
#define PS5_SYSEVENT_PRE_SUSPEND 0x20001000
#define PS5_SYSEVENT_UNSUSPENDED_POLLS 100   /* polls after the pre-suspend answer that prove the app was not suspended */

struct ps5_sysevent_api {
 int (*get_status)(void *ctx, void *status);   /* sceSystemServiceGetStatus */
 int (*receive)(void *ctx, void *event);       /* sceSystemServiceReceiveEvent */
 void (*log)(void *ctx, const char *line);
 /* Optional, on the polling thread: */
 void (*background)(void *ctx);                /* the app went to the background and goes on running; not between pre_suspend and resumed */
 void (*pre_suspend)(void *ctx);               /* the app is suspended, and maybe killed, once this answered */
 void (*resumed)(void *ctx);                   /* it runs on after pre_suspend */
 void (*stopped)(void *ctx);                   /* the polling ended */
};

struct ps5_sysevent_state {
 bool have_status;
 uint8_t status_raw[16];                       /* first bytes of the last logged status */
 bool overlaid, background;
 uint64_t polls, events;
 int last_status_rc, last_receive_rc;          /* logged on change only */
 bool suspending;                              /* pre_suspend answered, no resume yet */
 unsigned suspending_polls;
 _Alignas(16) uint8_t status[PS5_SYSEVENT_STATUS_BYTES];
 _Alignas(16) uint8_t event[PS5_SYSEVENT_EVENT_BYTES];
};

struct ps5_sysevent_result {
 unsigned events;        /* events drained by this poll */
 bool ui_changed;        /* isSystemUiOverlaid or isInBackgroundExecution changed */
 bool failed;            /* GetStatus failed (a change from the previous poll's result) */
 bool revalidate;        /* the system state may have moved under us: events, a UI flag change, or a status failure */
};

void ps5_sysevent_init(struct ps5_sysevent_state *);
/* One poll: GetStatus, then drain eventNum events (capped). Logs every event raw. */
void ps5_sysevent_poll(struct ps5_sysevent_state *, const struct ps5_sysevent_api *, void *ctx,
 struct ps5_sysevent_result *out);

/* A thread running ps5_sysevent_poll every period_ms. SDK calls run off the dispatch thread (a stuck system service
 * must not stall it). The consumer reads the generation, which increases by one for every poll that asked for
 * revalidation. The monitor owns itself after stop: the thread frees it when it next wakes, so a blocked SDK call
 * can never make the stopper wait. */
struct ps5_sysevent_monitor;
struct ps5_sysevent_monitor *ps5_sysevent_monitor_start(const struct ps5_sysevent_api *, void *ctx,
 unsigned period_ms, void (*thread_init)(void));
uint64_t ps5_sysevent_monitor_generation(const struct ps5_sysevent_monitor *);
bool ps5_sysevent_monitor_overlaid(const struct ps5_sysevent_monitor *);
bool ps5_sysevent_monitor_background(const struct ps5_sysevent_monitor *);
void ps5_sysevent_monitor_stop(struct ps5_sysevent_monitor *);
#endif
