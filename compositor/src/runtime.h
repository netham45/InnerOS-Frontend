#ifndef PS5WL_RUNTIME_H
#define PS5WL_RUNTIME_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#ifndef PS5WL_DATA_ROOT
#define PS5WL_DATA_ROOT "/data/ps5wl"
#endif

struct ps5wl_runtime_config {
	unsigned donate_mib;
	unsigned boot_slack_mib;
	bool adaptive;
	unsigned vram_mib; /* device-local target, not the RADV override */
	unsigned log_wait_ms;
	char socket_dir[PATH_MAX]; /* empty when using the platform defaults */
	char result_path[PATH_MAX];
};

extern struct ps5wl_runtime_config ps5wl_runtime;
/* Written by native startup, read only after joining the BOOT worker. */
extern unsigned ps5wl_donated_mib, ps5wl_boot_mib;
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
extern int ps5wl_boot_errno;
extern char ps5wl_boot_error[512];
#endif

/* Load PS5WL_SESSION_CONFIG plus the runtime-dir and log-wait env overrides.
 * On error, leave settings unchanged and return negative errno. */
int ps5wl_runtime_load(char *error, size_t error_size);
unsigned ps5wl_radv_vram_mib(void);
void ps5wl_runtime_wait_for_log(void);

struct ps5wl_session_result;
int ps5wl_runtime_write_result(const struct ps5wl_session_result *result,
		unsigned donated_mib, unsigned boot_mib);

#endif
