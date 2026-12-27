/* Runs a program in Linux for the manager. The manager connects to the socket "guest-run" in the session's private folder and writes
 *   uint32 bytes, uint32 count, then `count` NUL-terminated strings of together `bytes` bytes: the program's path and arguments
 * and gets, once the program has ended,
 *   int32 errno, int32 wait status (Linux's; the errno is 0 then).
 * The program is root, outside of any login, with an empty environment and no files. If the manager hangs up first, nobody waits for it any more. */
#ifndef PS5WL_GUEST_RUN_H
#define PS5WL_GUEST_RUN_H
#include <stddef.h>

struct ps5wl_guest_run_ops {
	int (*spawn)(const char *argv, size_t len, unsigned argc);	/* its Linux pid, or a negative errno */
	int (*wait)(int pid, int *status);				/* 1: ended, 0: still runs, or a negative errno */
};

/* 0, or a negative errno. */
int ps5wl_guest_run_start(const char *dir, const struct ps5wl_guest_run_ops *ops);
/* Nothing new is started from here on. Does not wait: a call into a guest that hangs returns only when the guest is stopped. */
void ps5wl_guest_run_cancel(void);
/* Once the guest has stopped: no call into it is left when this returns. */
void ps5wl_guest_run_stop(void);
#endif
