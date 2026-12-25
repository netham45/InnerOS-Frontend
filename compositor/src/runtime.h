#ifndef PS5WL_RUNTIME_H
#define PS5WL_RUNTIME_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PS5WL_DATA_ROOT
#define PS5WL_DATA_ROOT "/data/ps5wl"
#endif

struct ps5wl_runtime_config {
	unsigned log_wait_ms;
	char socket_dir[PATH_MAX]; /* empty when using the platform defaults */
	char result_path[PATH_MAX];
};

/* The title has 12,736 MiB: PS5WL_HOST_FLEXIBLE_MIB of it is flexible memory, the rest the direct pool.  Every MiB less here is one more in the pool.  Keep it
 * the kernel.flexibleMemorySize of both param.json writers (launcher/hbldr.c here, manager/platform/ps5/vendor/hbldr.c in the launcher).
 * Flexible memory holds what the system maps (loaded modules, libc's heap, default thread stacks: up to 339 MiB measured, 78 of
 * them stacks of stream threads that are gone since) and the process heap (common/bigheap),
 * which leaves the system PS5WL_HOST_FLEXIBLE_FLOOR_MIB to grow into; a block that finds no room there lies in guest pages. */
#define PS5WL_HOST_FLEXIBLE_MIB 640u
#define PS5WL_HOST_FLEXIBLE_FLOOR_MIB 64u
/* The host's share of what is free in the direct pool at start: the GPU server's thread stacks (160 x 512 KiB, gpu-server/core/gpud_threads.c) and what is
 * still taken from it later: a new 16 MiB GPU ring in one piece when a hung queue is recovered (radv_ps5_queue_recover), three blocks of 2 MiB (the spare block of
 * session_ps5_dumb.c, RADV's dummy and PRT zero blocks), the compositor's cursor and staging images.  Its three screen buffers and its Vulkan device exist by
 * then: they are not free any more.
 * Everything else is donated to the guest; GPU buffers are guest pages the host maps. */
#define PS5WL_HOST_STACKS_MIB 80u
#define PS5WL_HOST_SLACK_MIB 24u
#define PS5WL_HOST_FIXED_MIB (PS5WL_HOST_STACKS_MIB + PS5WL_HOST_SLACK_MIB)
#define PS5WL_GUEST_RAM_MIN_GIB 2u

/* The donation in MiB, a multiple of 2 (the core's DMAP view takes ONE physically contiguous run, 2 MiB aligned, in 2 MiB units): what is free in the pool at start
 * less the host's share (PS5WL_HOST_FIXED_MIB), and no more than the largest 2 MiB-aligned free run holds.  BOOT hands the guest this less what the boot recipe
 * keeps for the core. */
unsigned ps5wl_donation_mib(uint64_t free_bytes, uint64_t contiguous_bytes);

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
void ps5wl_runtime_wait_for_log(void);

/* The guest has booted: say so in the result file, where the manager waits for it (the log stream may drop lines).
 * The session's result replaces it at the end.  0 or a negative errno. */
int ps5wl_runtime_write_ready(void);
struct ps5wl_session_result;
int ps5wl_runtime_write_result(const struct ps5wl_session_result *result,
		unsigned donated_mib, unsigned boot_mib);

#endif
