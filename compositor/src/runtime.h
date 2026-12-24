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

/* The process heap (common/bigheap) is PS5WL_HOST_HEAP_MIB in all, over the title's flexible memory and the direct-memory pool as one bank: flexible memory gives
 * what it can of it, at most PS5WL_HOST_HEAP_FLEXIBLE_MIB (the title's 1 GiB partition keeps the rest for what the system maps there itself: thread stacks
 * outside gpud's pool, the loaded modules' data, shared-memory objects), and direct memory the rest (ps5wl_heap_direct_mib).  The host's share of the direct pool is that direct part, the compositor and the display
 * (112 MiB: three 4K VideoOut scanout buffers of 32 MiB, drawn in one pass through their sRGB view with no blend images, and 16 MiB for the compositor's own
 * Vulkan device: stage buffers, cursor, command streams), the GPU server's thread stacks (224 x 512 KiB) and 64 MiB of slack.  Every other byte the pool has free at start is donated to the guest, in 2 MiB
 * units; GPU buffers are guest pages the host maps.  The heap then holds what is free beyond the compositor and the slack (ps5wl_host_heap_bytes). */
#define PS5WL_HOST_HEAP_MIB 1024u
#define PS5WL_HOST_HEAP_FLEXIBLE_MIB 768u
#define PS5WL_HOST_COMPOSITOR_MIB 112u
#define PS5WL_HOST_STACKS_MIB 112u
#define PS5WL_HOST_SLACK_MIB 64u
#define PS5WL_HOST_FIXED_MIB (PS5WL_HOST_COMPOSITOR_MIB + PS5WL_HOST_STACKS_MIB + PS5WL_HOST_SLACK_MIB)
#define PS5WL_GUEST_RAM_MIN_GIB 2u

/* The heap's direct part in MiB (a multiple of 2) when flexible memory can give it `flexible_bytes`: PS5WL_HOST_HEAP_MIB less that, counting at most
 * PS5WL_HOST_HEAP_FLEXIBLE_MIB of it. */
unsigned ps5wl_heap_direct_mib(uint64_t flexible_bytes);
/* The donation in MiB, a multiple of 2 (the core's DMAP view takes ONE physically contiguous run, 2 MiB aligned, in 2 MiB units): what is free in the pool at start
 * less the host's share (PS5WL_HOST_FIXED_MIB and the heap's direct part), and no more than the largest 2 MiB-aligned free run holds.  BOOT hands the guest this
 * less what the boot recipe keeps for the core. */
unsigned ps5wl_donation_mib(uint64_t free_bytes, uint64_t contiguous_bytes, unsigned heap_direct_mib);
/* The process heap's direct budget when `free_bytes` of the pool are free after the donation and gpud's thread stacks: all of it but the compositor's share and
 * the slack, at least the heap's direct part, in whole 2 MiB units. */
uint64_t ps5wl_host_heap_bytes(uint64_t free_bytes, unsigned heap_direct_mib);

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
