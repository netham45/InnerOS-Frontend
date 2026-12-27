/*
 * PS5 session ops (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2).  Built with -Dsession=true.
 *
 * The plain-payload loader (system area) installed the module and INIT'd the core; this app only attaches to it, drives it
 * through syscall 210 and detaches.  Sequence proven on the console up to the control ops by ps5/app/ml_app_attach_probe.c
 * (Ps5Loader): ml_attach -> 504 hello with stage CONTROL | ATTACH | BIND -> syscall 210 ops -> 210 DETACH -> ml_detach.
 * BIND makes the core stop the guest itself if this process dies (its process_exit handler), so the guest never outlives the app.
 *
 * ABI: core/include/lkl_core_abi.h (STATE, HALT, DETACH, BRIDGE) and lkl_bridge_abi.h (KEY_POWER through the virtio-input
 * keyboard); loader library: ml_lib.h.  Every control struct starts with its own size (too small = EINVAL).
 *
 * BOOT arguments (root disk, command line, scanout) belong to the core owner's recipe. The build links
 * ps5wl_session_boot_core(donated_mib) supplied with -Dsession_boot_c=<file>; it sizes BOOT from the
 * donation actually accepted and calls ps5wl_core_ctl(LKL_CTL_BOOT, ...).
 */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION

#include "runtime.h"
#include "session_ops.h"
#include "guest_run.h"
#include "backend/ps5/pad_events.h"
#include "backend/ps5/guest_clock.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <ps5/kernel.h>
#include <stdatomic.h>
#include <wlr/util/log.h>
#ifndef PS5WL_BOOT_RECIPE_TEST
#include <malloc_np.h>
#include <signal.h>
/* Sony's sys/proc.h uses stack_t even when this build's SDK signal.h
 * hides its typedef behind __XSI_VISIBLE. Its struct remains defined. */
#if !__XSI_VISIBLE
typedef struct __stack_t stack_t;
#endif
#include <sys/sysctl.h>
#include <sys/user.h>
#include "fd_census.h"
/* This SDK ships the FreeBSD header but its Sony libc import library does
 * not export mallctl. Never require a missing symbol just for diagnostics. */
extern int mallctl(const char *, void *, size_t *, void *, size_t)
		__attribute__((weak));
#include "backend/ps5/alloc_site.h"
/* Sony libc heap totals. The SDK import library exports malloc_stats_fast without a header; the argument follows the SDK's
 * SceLibcMallocManagedSize convention [INFERENCE: layout from that convention]. libc checks size/version and returns nonzero on a mismatch.
 * Also the allocator sample when mallctl is absent (D4: mallctl answered 78 in every sample). */
struct ps5wl_libc_malloc_managed_size {
	uint16_t size;
	uint16_t version;
	uint32_t reserved;
	size_t max_system;
	size_t current_system;
	size_t max_inuse;
	size_t current_inuse;
};
extern int malloc_stats_fast(struct ps5wl_libc_malloc_managed_size *) __attribute__((weak));
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end,
		size_t alignment, int64_t *physical_start, size_t *available);
#endif
#include <wayland-server-core.h>

#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"
#include "ml_lib.h"
#ifndef PS5WL_BOOT_RECIPE_TEST
#include "ps5wl_gpud.h"
#endif
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
#include "ps5wl_donate.h"
#endif

#if PS5WL_PF
#include "ps5log.h"
#endif
#include "gpuhang_pc.h"

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL    /* "LKLCORE1" */
#define STAGE_CONTROL 5u
#define STAGE_FLAG_ATTACH 0x80u                 /* rdx = stage | MiB << 8 | flags << 20 (Ps5Core ps5_abi.h) */
#define STAGE_FLAG_BIND 0x100u                  /* the core stops the guest when this process exits */
#define KEY_POWER_CODE 116
#define EV_KEY_TYPE 1
/* Only the opt-in installer opens this native AF_UNIX channel. */
#define SCRIPT_SOCKET PS5WL_DATA_ROOT "/script-input.sock"
#define SCRIPT_MAX 2048
static void script_open(void);
static void script_tick(void);
static void script_close(void);
static void session_end_snapshot(const char *phase);

/* Supplied by the core owner's boot recipe; returns 0 or a negative errno. */
int ps5wl_session_boot_core(unsigned donated_mib);
/* Same sealed recipe calculates BOOT's actual RAM length after the hosted
 * reserve and an optional native-app override; never validate frame offsets
 * against the larger donor allocation by mistake. */
int ps5wl_session_guest_ram_bytes(unsigned donated_mib, uint64_t *ram_bytes);
int ps5wl_session_virgl_enabled(void);
int ps5wl_session_rammap_begin(uint64_t guest_ram_bytes);
int ps5wl_session_rammap_finish(bool boot_failed);
int ps5wl_session_dumb_begin(const struct ps5wl_donation *d, uint64_t guest_ram_bytes);
/* The process heap (backend/ps5/alloc_site.c) may use guest pages from here on: Venus devices' host memory lies there, and what flexible memory has no room
 * for.  0 or -errno.  on_guest_pages: some of its blocks do now. */
int ps5wl_host_heap_guest_begin(void);
bool ps5wl_host_heap_on_guest_pages(void);
/* gpud's thread stacks, all of them at once (ps5wl_gpud.h, which the boot recipe test build leaves out). */
int ps5wl_gpud_reserve_stacks(void);

/* One control op (syscall 210; session_ps5_sys.c).  Returns 0 or a negative errno.  Separate so the host test can stand in for the core. */
int ps5wl_core_ctl(unsigned op, void *args);
void ps5wl_boot_disk_log(const char *fmt, ...) {
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	wlr_log(WLR_INFO, "host-disk: %s", line);
}

void ps5_safety_guest_printk(void);
void ps5_safety_wait_boot_halt(void);
/* The standalone host fake does not run the compositor watchdog. */
extern void ps5_safety_grace(unsigned timeout_ms) __attribute__((weak));
extern void ps5wl_gpud_log_venus_backing(void) __attribute__((weak));

/* LOG_READ has a per-reader cursor; polling does not consume the loader's
 * copy. Read-only journalctl and tail followers share LKL's CONSOLE ring.
 * Drain at most 16 KiB per channel per callback in 512-byte records: the PS5
 * wlroots log callback formats into only 1024 bytes, so larger reads silently
 * discard the tail (including unrelated snapshot output). */
/* Guest text forwarding: rate limited, repeats collapsed, kernel-ring/journal echoes dropped (guest_log.h). */
#include "guest_log.h"
#include "guest_file_logs.h"
#include "guest_sampler.h"
#include "fe_beacon.h"
#include "deep_trigger.h"
#include <stdlib.h>
/* Deep snapshot (metrics plan section 4): the capture is below, next to the pre-halt capture it generalises. */
void ps5wl_session_deep_request(unsigned cls, const char *reason);
static struct deep_gate deep_gate = DEEP_GATE_INIT;
static struct deep_t1 deep_t1;
/* guest_text_sink runs under the forwarder's lock, one line at a time: the trigger state needs no lock of its own. */
static struct deep_sample deep_sample_state;
static uint32_t deep_core_last_id;
/* What a capture adds to the ctl reads: the last guest-sample lines that matter (about 60 s), and the newest `blk hostwait` / `blkdiag` lines. */
#define DEEP_RECENT_LINES 72
#define DEEP_RECENT_BYTES 200
static struct {
	pthread_mutex_t mutex;
	char sample[DEEP_RECENT_LINES][DEEP_RECENT_BYTES];
	unsigned sample_count;
	char blk[2][512];
} deep_recent = { .mutex = PTHREAD_MUTEX_INITIALIZER };
static void deep_text_line(const char *text) {
	char why[64];
	unsigned cls = deep_core_line(text, &deep_core_last_id, why, sizeof(why));
	if (!cls)
		cls = deep_marker_line(text, why, sizeof(why));
	if (!cls)
		cls = deep_sample_line(&deep_sample_state, text, why, sizeof(why));
	const char *sample = strstr(text, "guest-sample /proc/");
	const bool keep_sample = sample && (!strncmp(sample + 19, "stat ", 5) || !strncmp(sample + 19, "vmstat ", 7) ||
			!strncmp(sample + 19, "meminfo ", 8) || !strncmp(sample + 19, "pressure/", 9));
	const char *blk = strstr(text, "blk hostwait");
	const char *blkdiag = blk ? NULL : strstr(text, "blkdiag");
	if (keep_sample || blk || blkdiag) {
		pthread_mutex_lock(&deep_recent.mutex);
		if (keep_sample) {
			snprintf(deep_recent.sample[deep_recent.sample_count % DEEP_RECENT_LINES], DEEP_RECENT_BYTES, "%s", sample);
			deep_recent.sample_count++;
		} else {
			snprintf(deep_recent.blk[blk ? 0 : 1], sizeof(deep_recent.blk[0]), "%s", blk ? blk : blkdiag);
		}
		pthread_mutex_unlock(&deep_recent.mutex);
	}
	if (cls)
		ps5wl_session_deep_request(cls, why);
}
static struct guest_log guest_text;
static pthread_once_t guest_text_once = PTHREAD_ONCE_INIT;
/* Test seam (weak, like ps5_safety_grace; production defines nothing): the clock of the rate-limited forwarder.  The host session test feeds hundreds of guest lines in microseconds,
 * so on the real clock the forwarder's 80-line burst runs dry and its repeat collapse drops the sampler reports the test counts (session_ps5.sh dmap/dmap12/adaptive failed that way). */
extern uint64_t ps5wl_session_text_clock_ms(void) __attribute__((weak));
static uint64_t guest_text_now_ms(void) {
	if (ps5wl_session_text_clock_ms != NULL)
		return ps5wl_session_text_clock_ms();
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
#if PS5WL_PF
/* The code around the PC of every live wave of a GPU hang capture (src/gpuhang_pc.h): the capture's `ps5: gpuhang wave ... pc=0x...` lines pass through here, the shaders are mapped at their
 * GPU address in this process, and nothing else says which shader a stuck wave runs.  A pipe copies the bytes (an unmapped page is an EFAULT, not a crash).  One window of 0x400 bytes per
 * distinct 256-byte block, at most eight a capture, logged raw: `pf core gc pc=0x<pc> window=0x<base>+0x400 hang=<n> dwords=<n> lines=<n> of 88 dwords each`, then `pf core gc pc +<dword> <hex>...`. */
static pthread_mutex_t gh_pc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gh_pc_plan gh_pc_plan;
static int gh_pc_pipe[2] = {-1, -1};
#define GH_PC_LINE_DWORDS 88u
static void core_gpuhang_pc_code(const char *text) {
	unsigned hang = 0;
	uint64_t pc = 0, base = 0;
	if (strncmp(text, "ps5: gpuhang ", 13) != 0)
		return;
	pthread_mutex_lock(&gh_pc_lock);
	if (gh_pc_hang_line(text, &hang)) {
		gh_pc_reset(&gh_pc_plan, hang);
	} else if (gh_pc_wave_line(text, &pc) && gh_pc_window(&gh_pc_plan, pc, &base)) {
		static uint32_t dwords[GH_PC_WINDOW_BYTES / 4];
		size_t got = 0, len;
		if (gh_pc_pipe[0] < 0 && pipe(gh_pc_pipe) != 0)
			gh_pc_pipe[0] = gh_pc_pipe[1] = -1;
		/* 256-byte blocks never straddle a page: the readable ones are kept, the unreadable ones before the first readable one (the PC is near the start of its arena) are skipped,
		 * and the copy ends at the first unreadable one after it (near the end). */
		const uint64_t window = base;
		for (uint64_t b = window; gh_pc_pipe[0] >= 0 && b < window + GH_PC_WINDOW_BYTES; b += 0x100) {
			const ssize_t w = write(gh_pc_pipe[1], (const void *)(uintptr_t)b, 0x100);
			size_t block = 0;
			while (w > 0 && block < (size_t)w) {
				const ssize_t r = read(gh_pc_pipe[0], (char *)dwords + got + block, (size_t)w - block);
				if (r <= 0)
					break;
				block += (size_t)r;
			}
			if (block != 0x100) {
				if (got == 0)
					continue;
				break;
			}
			if (got == 0)
				base = b;
			got += block;
		}
		len = got;
		const unsigned count = (unsigned)(got / 4);
		if (count == 0) {
			ps5log("pf core gc pc=0x%llx window=0x%llx+0x%x hang=%u: the code could not be read", (unsigned long long)pc, (unsigned long long)base, (unsigned)len, gh_pc_plan.hang);
		} else {
			ps5log("pf core gc pc=0x%llx window=0x%llx+0x%x hang=%u dwords=%u lines=%u of %u dwords each", (unsigned long long)pc, (unsigned long long)base, (unsigned)len, gh_pc_plan.hang,
				count, (count + GH_PC_LINE_DWORDS - 1) / GH_PC_LINE_DWORDS, GH_PC_LINE_DWORDS);
			for (unsigned i = 0; i < count; i += GH_PC_LINE_DWORDS) {
				char out[GH_PC_LINE_DWORDS * 9 + 1];
				size_t n = 0;
				for (unsigned j = i; j < count && j < i + GH_PC_LINE_DWORDS; j++)
					n += (size_t)snprintf(out + n, sizeof(out) - n, "%08x ", dwords[j]);
				ps5log("pf core gc pc +%u %s", i, out);
			}
		}
	}
	pthread_mutex_unlock(&gh_pc_lock);
}
#else
static void core_gpuhang_pc_code(const char *text) {
	(void)text;
}
#endif
static void guest_text_sink(const char *source, const char *text) {
	if (source[6] == 'c')
		wlr_log(WLR_INFO, "guest-console: %s", text);
	else
		wlr_log(WLR_INFO, "guest-process: %s", text);
	if (source[6] == 'c')
		core_gpuhang_pc_code(text);
	deep_text_line(text);
}
static void guest_text_init(void) {
	guest_log_init(&guest_text, guest_text_sink, "guest-console", "guest-process", guest_text_now_ms());
}
#ifdef PS5WL_BOOT_RECIPE_TEST
static uint64_t test_core_text_hash = 1469598103934665603ull;
static size_t test_core_text_bytes;
#endif
static void guest_text_feed(unsigned source, const char *data, size_t n) {
	pthread_once(&guest_text_once, guest_text_init);
#ifdef PS5WL_BOOT_RECIPE_TEST
	for (size_t i = 0; i < n; i++) {
		test_core_text_hash ^= (unsigned char)data[i];
		test_core_text_hash *= 1099511628211ull;
	}
	test_core_text_bytes += n;
#endif
	guest_log_feed(&guest_text, source, data, n, guest_text_now_ms());
}
static void guest_text_idle(void) {
	pthread_once(&guest_text_once, guest_text_init);
	guest_log_idle(&guest_text, guest_text_now_ms());
}
static uint64_t guest_log_cursor;
static unsigned guest_log_polls;
static unsigned gpu_stats_polls;
static int guest_output_active;
static int net_probe_pid;
#if PS5WL_PROFILE
static int trace_pid;
static bool profile_guest;
static uint64_t last_trace_ns;
#endif
static atomic_bool core_log_ready;
static atomic_bool core_log_booted;
static unsigned xorg_exit_match, sigbus_match, login_match;
static bool xorg_exit_seen, quartet_after_xorg, quartet_at_end;
static bool sigbus_seen, quartet_after_sigbus, login_seen, quartet_after_login;
static unsigned login_poll;
static int sampler_pid;
/* Only the diagnostics worker calls log_poll while a native compositor is
 * running. The separate post-BOOT ledger follower drains the same ring on
 * that worker without routing its 50 ms reads through the 1 s tick queue. */
static struct {
	pthread_mutex_t mutex;
	pthread_cond_t ready;
	pthread_cond_t idle; /* broadcast when the worker finishes a tick */
	pthread_t thread;
	struct wl_event_source *completed_source;
	int completed_fds[2];
	bool running, pending, busy, stop, ledger_pending, initial_sample_complete;
	bool ledger_returned, ledger_cancelled;
	unsigned end_snapshot; /* 0 none, 1 power-button */
	struct timespec ledger_started; /* CLOCK_MONOTONIC, captured at BOOT return */
	unsigned dropped;
} guest_diag = {
	.mutex = PTHREAD_MUTEX_INITIALIZER,
	.ready = PTHREAD_COND_INITIALIZER,
	.idle = PTHREAD_COND_INITIALIZER,
	.completed_fds = { -1, -1 },
};
static atomic_bool guest_boot_setup_pending;
static atomic_bool guest_script_stop_pending;
#if PS5WL_PROFILE
/* Running capture counters belong to the diagnostics worker. */
static unsigned profile_polls;
static union {
	struct lkl_snap_census hdr;
	unsigned char bytes[sizeof(struct lkl_snap_census) +
		sizeof(struct lkl_snap_census_task) * LKL_SNAP_CENSUS_MAX];
} census_snapshot;
struct census_group {
	const struct lkl_snap_census_task *first;
	unsigned count;
};
static struct census_group census_groups[LKL_SNAP_CENSUS_MAX];
static unsigned census_group_slots[2048]; /* open-addressed, index + 1 */
#endif
/* Apport emits this only after Xorg dies; match across CONSOLE read boundaries.
 * The SDDM PAM marker is not emitted by the greeter's sddm-greeter:session. */
static const char xorg_exit_marker[] = "executable: /usr/lib/xorg/Xorg";
static const char sigbus_marker[] = "LKL SIGBUS";
static const char login_marker[] = "pam_unix(sddm:session): session opened for user ";
bool ps5wl_session_log_ready(void) {
	return atomic_load_explicit(&core_log_ready, memory_order_acquire);
}
void ps5wl_session_log_booted(void) {
	/* The event-loop thread publishes this without waiting for a guest
	 * syscall already in progress on the diagnostics worker. The worker
	 * opens the optional recipe socket before its next script tick. */
	atomic_store_explicit(&guest_boot_setup_pending, true, memory_order_release);
	atomic_store_explicit(&core_log_booted, true, memory_order_release);
	/* A new boot: the deep snapshot's per-boot budgets and the stall detector start over. */
	deep_gate_boot(&deep_gate);
}
static void guest_process_drain(void) {
	if (!guest_output_active)
		return;
	for (unsigned which = LKL_CONSOLE_READ_OUT; which <= LKL_CONSOLE_READ_ERR; which <<= 1)
		for (unsigned batch = 0; batch < 32; batch++) {
			char buf[512];
			struct lkl_ctl_console_args a = {
				.size = sizeof(a), .flags = which, .buf = buf,
				.buf_len = sizeof(buf), .timeout_ms = 0,
			};
			int rc = ps5wl_core_ctl(LKL_CTL_CONSOLE, &a);
			if (rc < 0 || a.out_len > sizeof(buf)) {
				wlr_log(WLR_ERROR, "guest-process: CONSOLE rc=%d len=%u", rc, a.out_len);
				break;
			}
			if (a.out_len == 0) {
				guest_text_idle();
				break;
			}
			guest_text_feed(1, buf, a.out_len);
			if (!xorg_exit_seen) {
				for (unsigned i = 0; i < a.out_len; i++) {
					if (buf[i] == xorg_exit_marker[xorg_exit_match])
						xorg_exit_match++;
					else
						xorg_exit_match = buf[i] == xorg_exit_marker[0] ? 1 : 0;
					if (xorg_exit_match == sizeof(xorg_exit_marker) - 1) {
						xorg_exit_seen = true;
						break;
					}
				}
			}
			if (!login_seen && atomic_load_explicit(&core_log_booted, memory_order_acquire))
				for (unsigned i = 0; i < a.out_len; i++) {
					if (buf[i] == login_marker[login_match])
						login_match++;
					else
						login_match = buf[i] == login_marker[0] ? 1 : 0;
					if (login_match == sizeof(login_marker) - 1) {
						login_seen = true;
						login_poll = guest_log_polls;
						wlr_log(WLR_INFO, "guest-process: SDDM user login detected; paired proc snapshot in 60 polls");
						break;
					}
				}
		}
}

static int guest_snapshot_spawn(const char *kind, const char *phase, const char *path,
		const char *argv, size_t argv_len, unsigned argc) {
	struct lkl_ctl_spawn_args s = {
		.size = sizeof(s), .flags = LKL_SPAWN_F_CONSOLE,
		.path = path, .argv_buf = argv,
		.argv_len = argv_len, .argc = argc,
	};
	int rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &s);
	if (rc < 0 || s.out_linux_errno || s.out_pid <= 0) {
		wlr_log(WLR_ERROR, "guest-process: %s snapshot %s unavailable ctl=%d linux_errno=%d pid=%d",
			kind, phase, rc, s.out_linux_errno, s.out_pid);
		return 0;
	}
	guest_output_active = 1;
	wlr_log(WLR_INFO, "guest-process: %s snapshot %s pid=%d", kind, phase, s.out_pid);
	return s.out_pid;
}

/* A bounded read-only guest process routed through the shared CONSOLE ring.
 * WAIT reports command failure rather than treating a missing or partial
 * diagnostic as a successful snapshot. */
static void guest_snapshot(const char *kind, const char *phase, const char *path,
		const char *argv, size_t argv_len, unsigned argc) {
	const int pid = guest_snapshot_spawn(kind, phase, path, argv, argv_len, argc);
	if (!pid)
		return;
	int rc;
	/* WAIT is nonblocking; the bounded console drain runs on every attempt. */
	bool complete = false;
	for (unsigned i = 0; i < 100; i++) {
		struct lkl_ctl_wait_args w = {
			.size = sizeof(w), .pid = pid, .options = 1, /* Linux WNOHANG */
		};
		guest_process_drain();
		rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
		if (rc < 0 || w.out_linux_errno || w.out_pid == pid) {
			complete = rc == 0 && w.out_linux_errno == 0 &&
				w.out_pid == pid && w.out_status == 0;
			wlr_log(complete ? WLR_INFO : WLR_ERROR,
				"guest-process: %s snapshot %s wait ctl=%d linux_errno=%d pid=%d status=%d",
				kind, phase, rc, w.out_linux_errno, w.out_pid, w.out_status);
			break;
		}
		const struct timespec pause = { .tv_nsec = 10000000 };
		nanosleep(&pause, NULL);
	}
	if (!complete)
		wlr_log(WLR_ERROR, "guest-process: %s snapshot %s not complete before shutdown", kind, phase);
	guest_process_drain();
}

static void quartet_snapshot(const char *phase) {
	/* Both proc files, read-only and unabridged. Split individual long lines
	 * rather than passing >512-byte records through PS5's bounded CONSOLE
	 * reader/logger, which would silently discard diagnostic suffixes. */
	static const char argv[] = "/bin/sh\0-c\0"
		"/usr/bin/awk 'FNR == 1 { printf \"snapshot-file %s\\n\", FILENAME } "
		"{ if (length($0) == 0) { print \"\"; next } "
		"for (i = 1; i <= length($0); i += 400) print substr($0, i, 400) }' "
		"/proc/lkl_projection /proc/lkl_shmem 2>&1; rc=$?; "
		"printf 'quartet-shmem status=%d\\n' \"$rc\"; exit \"$rc\"\0";
	guest_snapshot("quartet-shmem", phase, "/bin/sh", argv, sizeof(argv) - 1, 3);
}
static void disk_journal_snapshot(const char *phase) {
	/* Read only the guest's kernel ring. Bound both the number of records and
	 * each record's length before they enter the PS5's fixed-size log relay. */
	static const char argv[] = "/bin/sh\0-c\0"
		"/usr/bin/dmesg 2>&1 | "
		"/usr/bin/grep -iE 'EXT4-fs|journal|recovery|I/O error|permission denied' | "
		"/usr/bin/head -80 | "
		"/usr/bin/awk '{ if (length($0) == 0) { print \"\"; next } "
		"for (i = 1; i <= length($0); i += 350) print substr($0, i, 350) }'\0";
	guest_snapshot("disk-journal", phase, "/bin/sh", argv, sizeof(argv) - 1, 3);
}

static void fbdev_snapshot(void) {
	static const char argv[] = "/bin/sh\0-c\0"
		"printf '\\nfbdev: cmdline meminfo buddyinfo quartet shmem\\n'; "
		"/usr/bin/cat /proc/cmdline /proc/meminfo /proc/buddyinfo /proc/lkl_projection /proc/lkl_shmem 2>&1; memrc=$?; "
		"printf '\\nfbdev: vmallocinfo first 50\\n'; "
		"/usr/bin/head -50 /proc/vmallocinfo 2>&1; vmrc=$?; "
		"printf '\\nfbdev: warn/err dmesg first 50\\n'; "
		"/usr/bin/dmesg -l warn,err 2>&1 | /usr/bin/head -50; "
		"printf '\\nfbdev: graphics nodes\\n'; "
		"/usr/bin/ls -la /sys/class/graphics/ /dev/fb* 2>&1; gfxrc=$?; "
		"printf 'fbdev-diagnostics status=%d vmalloc=%d graphics=%d\\n' \"$memrc\" \"$vmrc\" \"$gfxrc\"; "
		"test \"$memrc\" -eq 0 && test \"$vmrc\" -eq 0\0";
	guest_snapshot("fbdev", "after-boot", "/bin/sh", argv, sizeof(argv) - 1, 3);
}

static void guest_sample_reap(void) {
	if (!sampler_pid)
		return;
	struct lkl_ctl_wait_args w = {
		.size = sizeof(w), .pid = sampler_pid, .options = 1, /* Linux WNOHANG */
	};
	int rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
	if (rc != 0 || (!w.out_linux_errno && !w.out_pid))
		return;
	if (w.out_pid != sampler_pid && w.out_linux_errno != ECHILD)
		return; /* Cannot prove that the child was reaped. */
	wlr_log(!w.out_status && !w.out_linux_errno ? WLR_INFO : WLR_ERROR,
		"guest-process: sample snapshot periodic wait ctl=%d linux_errno=%d pid=%d status=%d",
		rc, w.out_linux_errno, sampler_pid, w.out_status);
	sampler_pid = 0;
}

static void guest_sample(void) {
	/* One read-only awk sampler runs every 10 seconds (program and file list: guest_sampler.h). Split projection counters
	 * on key/family boundaries instead of clipping them at 420 bytes. Keep
	 * every emitted line under the 268-byte relay limit, including the
	 * guest-sample label. */
	static const char argv[] = GS_BIN "/awk\0" GS_SAMPLE_AWK "\0" GS_SAMPLE_FILES;
	sampler_pid = guest_snapshot_spawn("sample", "periodic", GS_BIN "/awk",
		argv, sizeof(argv) - 1, 12);
	if (sampler_pid) {
		guest_process_drain();
		guest_sample_reap();
	}
}
static void guest_gpu_stall_snapshot(void) {
	/* Read-only procfs; cap stack lines before the fixed-size CONSOLE relay (guest_sampler.h). */
	static const char argv[] = "/bin/sh\0-c\0" GS_GPU_STALL_SH "\0";
	guest_snapshot("gpu-stall", "no-guest-requests", "/bin/sh",
		argv, sizeof(argv) - 1, 3);
}

static void guest_soft_renderer_sample(void) {
	/* One minute, one read-only process. All matches are per-PID (not per
	 * thread); the summary makes zero offenders distinguishable from a
	 * sampler that never ran, and carries the scan's exit status. Keep each line within the console relay (guest_sampler.h). */
	static const char argv[] = "/bin/sh\0-c\0" GS_SOFT_RENDER_SH "\0";
	guest_snapshot("soft-renderers", "minute", "/bin/sh", argv, sizeof(argv) - 1, 3);
}

static void guest_procmem_sample(void) {
	/* Every 20 s, one read-only process: guest-wide RSS split and swap, the eight processes and the six process names holding the most anonymous
	 * memory plus swap (guest_sampler.h GS_PROCMEM_SH). The periodic sampler's meminfo shows MemAvailable collapsing; this names who holds it. */
	static const char argv[] = "/bin/sh\0-c\0" GS_PROCMEM_SH "\0";
	guest_snapshot("procmem", "20s", "/bin/sh", argv, sizeof(argv) - 1, 3);
}

static int memclass_pid;
static void guest_memclass_reap(void) {
	if (!memclass_pid)
		return;
	struct lkl_ctl_wait_args w = {
		.size = sizeof(w), .pid = memclass_pid, .options = 1, /* Linux WNOHANG */
	};
	int rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
	if (rc != 0 || (!w.out_linux_errno && !w.out_pid))
		return;
	if (w.out_pid != memclass_pid && w.out_linux_errno != ECHILD)
		return; /* Cannot prove that the child was reaped. */
	wlr_log(!w.out_status && !w.out_linux_errno ? WLR_INFO : WLR_ERROR,
		"guest-process: memclass snapshot 3min wait ctl=%d linux_errno=%d pid=%d status=%d",
		rc, w.out_linux_errno, memclass_pid, w.out_status);
	memclass_pid = 0;
}

static void guest_memclass_sample(void) {
	/* Every 3 minutes, one read-only process (guest_sampler.h GS_MEMCLASS_SH): the biggest processes' smaps_rollup, the biggest one's mappings summed by class (heap, anon,
	 * the DRM device, shared memory, assets, libraries, Windows images, caches) and the guest's zswap counters.  A game with tens of thousands of mappings is a long
	 * smaps read on a swapping guest, so it is not waited for here (the script bounds itself with timeout) and is reaped by later polls, like the periodic sampler;
	 * a previous one still running means this one is skipped. */
	if (memclass_pid)
		return;
	static const char argv[] = "/bin/sh\0-c\0" GS_MEMCLASS_SH "\0";
	memclass_pid = guest_snapshot_spawn("memclass", "3min", "/bin/sh", argv, sizeof(argv) - 1, 3);
	if (memclass_pid)
		guest_process_drain();
}

/* The guest's wall clock comes from the core (core/host/host_timer.c host_op_wall_time: Sony's network clock, id 19, nanotime when the kernel does not answer it).
 * The compositor only reads: one line per boot with the PS5 clocks side by side, so the core's choice can be checked against the dashboard time.  Nothing is
 * written to the guest and nothing goes over the network. */
static void ps5_clock_report(void) {
	struct timespec rt, net;
	char line[256];
	int n = 0;

	clock_gettime(CLOCK_REALTIME, &rt);
	n += snprintf(line, sizeof(line), "realtime=%lld.%03ld", (long long)rt.tv_sec, rt.tv_nsec / 1000000);
	for (int id = 16; id <= 19; id += 3) {
		if (clock_gettime(id, &net) == 0)
			n += snprintf(line + n, sizeof(line) - (size_t)n, " id%d=%lld.%03ld (%+.3f s from realtime)", id, (long long)net.tv_sec,
				net.tv_nsec / 1000000, ((net.tv_sec - rt.tv_sec) * 1000000000.0 + (net.tv_nsec - rt.tv_nsec)) / 1e9);
		else
			n += snprintf(line + n, sizeof(line) - (size_t)n, " id%d=errno%d", id, errno);
	}
	wlr_log(WLR_INFO, "ps5-clock: %s", line);
}

static void guest_net_probe_start(void) {
	/* Never block the compositor while DHCP, DNS or the guest system bus
	 * comes up. The guest process has a bounded 180-second readiness phase;
	 * it reports absent services if that expires, then gathers evidence
	 * regardless. Every console line is split below the 400-byte limit. */
	static const char argv[] = "/bin/sh\0-c\0"
		"{ i=0; ready=0; while [ \"$i\" -lt 90 ]; do "
		"if test -S /run/dbus/system_bus_socket && "
		"/usr/bin/systemctl is-active --quiet NetworkManager && "
		"/usr/sbin/ip -4 -o addr show dev eth0 | /usr/bin/grep -q ' inet '; "
		"then ready=1; break; fi; /usr/bin/sleep 2; i=$((i+1)); done; "
		"if [ \"$ready\" -eq 1 ]; then printf 'net-ready after %d s\\n' \"$((i*2))\"; "
		"else printf 'net-ready TIMEOUT after 180 s\\n'; "
		"printf 'guest-net bus='; test -S /run/dbus/system_bus_socket && echo ready || echo missing; "
		"printf 'guest-net NetworkManager='; /usr/bin/systemctl is-active NetworkManager; "
		"printf 'guest-net eth0-ipv4='; /usr/sbin/ip -4 -o addr show dev eth0; "
		"/usr/bin/systemctl is-system-running; "
		"/usr/bin/systemctl --failed --no-legend | /usr/bin/head -15; "
		"/usr/bin/timeout 10 /usr/bin/journalctl -u NetworkManager -u systemd-resolved -n 40 --no-pager; fi; "
		"printf 'guest-net address\\n'; /usr/sbin/ip -br a; "
		"printf 'guest-net routes\\n'; /usr/sbin/ip r; "
		"printf 'guest-net resolver\\n'; /usr/bin/resolvectl status | /usr/bin/head -30; "
		"printf 'guest-net nm-devices\\n'; /usr/bin/nmcli -t device status; "
		"printf 'guest-net nm-state\\n'; /usr/bin/nmcli -t -f STATE,CONNECTIVITY general; "
		"printf 'guest-net lookup\\n'; /usr/bin/timeout 10 /usr/bin/getent hosts archive.ubuntu.com; "
		"rc=$?; printf 'guest-net lookup rc=%d\\n' \"$rc\"; "
		"printf 'guest-net gateway\\n'; /usr/bin/ping -c1 -W2 10.0.2.2; "
		"rc=$?; printf 'guest-net gateway rc=%d\\n' \"$rc\"; "
		"if [ -x /usr/bin/curl ]; then /usr/bin/curl -sS -m10 -o /dev/null "
		"-w 'guest-net HTTP code=%{http_code}\\n' "
		"http://archive.ubuntu.com/ubuntu/dists/noble/Release; "
		"rc=$?; printf 'guest-net HTTP rc=%d\\n' \"$rc\"; "
		"else printf 'guest-net HTTP skipped: curl missing\\n'; fi; "
		"} 2>&1 | /usr/bin/awk '{ for (i=1; i<=length($0); i+=350) print substr($0,i,350) }'\0";
	struct lkl_ctl_spawn_args s = {
		.size = sizeof(s), .flags = LKL_SPAWN_F_CONSOLE,
		.path = "/bin/sh", .argv_buf = argv, .argv_len = sizeof(argv) - 1, .argc = 3,
	};
	int rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &s);
	if (rc == 0 && s.out_linux_errno == 0 && s.out_pid > 0) {
		net_probe_pid = s.out_pid;
		guest_output_active = 1;
		wlr_log(WLR_INFO, "guest-process: network-ready probe running pid=%d", s.out_pid);
	} else {
		wlr_log(WLR_ERROR, "guest-process: network-ready probe unavailable ctl=%d linux_errno=%d pid=%d",
				rc, s.out_linux_errno, s.out_pid);
	}
}
#if PS5WL_PROFILE
void ps5wl_session_trace_request(void) {
	if (!profile_guest || !atomic_load_explicit(&core_log_booted, memory_order_acquire) || trace_pid)
		return;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	uint64_t ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
	if (last_trace_ns && ns - last_trace_ns < 300000000000ull)
		return; /* one bounded trace in a five-minute interval */
	last_trace_ns = ns;
	static const char argv[] = "/usr/local/bin/ps5wl-trace\0";
	struct lkl_ctl_spawn_args a = {
		.size = sizeof(a), .flags = LKL_SPAWN_F_CONSOLE,
		.path = "/usr/local/bin/ps5wl-trace", .argv_buf = argv,
		.argv_len = sizeof(argv) - 1, .argc = 1,
	};
	int rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &a);
	if (rc < 0 || a.out_linux_errno || a.out_pid <= 0) {
		wlr_log(WLR_ERROR, "guest-profile: trace unavailable ctl=%d linux_errno=%d pid=%d",
				rc, a.out_linux_errno, a.out_pid);
		return;
	}
	trace_pid = a.out_pid;
	guest_output_active = 1;
	wlr_log(WLR_INFO, "guest-profile: >100ms committed hardware frame; 10s trace pid=%d", trace_pid);
}
static void fastpath_snapshot_log(const struct lkl_snap_core *core);

static void profile_snapshot(void) {
	struct lkl_ctl_snapshot_args a = {
		.size = sizeof(a), .kind = LKL_SNAP_CENSUS,
		.buf = &census_snapshot, .buf_len = sizeof(census_snapshot),
	};
	int rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);
	if (rc < 0 || a.out_len < sizeof(census_snapshot.hdr) ||
			a.out_len > sizeof(census_snapshot) ||
			census_snapshot.hdr.version != LKL_SNAP_CENSUS_VERSION ||
			census_snapshot.hdr.entry_size != sizeof(struct lkl_snap_census_task) ||
			census_snapshot.hdr.count > LKL_SNAP_CENSUS_MAX ||
			a.out_len < sizeof(census_snapshot.hdr) +
				census_snapshot.hdr.count * sizeof(struct lkl_snap_census_task)) {
		wlr_log(WLR_ERROR, "guest-profile: census rc=%d out=%u (bounded; no retry in this poll)", rc, a.out_len);
		goto other_snapshots; /* PERF and EXT_USER still work if census lease is busy. */
	}
	memset(census_group_slots, 0, sizeof(census_group_slots));
	unsigned groups = 0, blocked = 0, runnable = 0;
	for (unsigned i = 0; i < census_snapshot.hdr.count; ++i) {
		const struct lkl_snap_census_task *t = &census_snapshot.hdr.entries[i];
		if (!t->state) {
			runnable++;
			continue;
		}
		blocked++;
		/* Kernel PCs are relative to sleep_base, and zero means not sampled.
		 * Hash only the three innermost PCs plus exact comm/syscall fields. */
		unsigned h = (unsigned)t->syscall_number * 2654435761u;
		for (unsigned c = 0; c < sizeof(t->comm); ++c)
			h = (h ^ (uint8_t)t->comm[c]) * 16777619u;
		for (unsigned p = 0; p < 3; ++p)
			h = (h ^ (uint32_t)t->sleep_pc[p] ^
				(uint32_t)((uint64_t)t->sleep_pc[p] >> 32)) * 16777619u;
		for (unsigned probe = 0; probe < 2048; ++probe) {
			unsigned slot = (h + probe) & 2047;
			unsigned ref = census_group_slots[slot];
			if (!ref) {
				census_group_slots[slot] = ++groups;
				census_groups[groups - 1] = (struct census_group){ .first = t, .count = 1 };
				break;
			}
			const struct lkl_snap_census_task *k = census_groups[ref - 1].first;
			if (k->syscall_number == t->syscall_number &&
					!memcmp(k->comm, t->comm, sizeof(t->comm)) &&
					!memcmp(k->sleep_pc, t->sleep_pc, 3 * sizeof(t->sleep_pc[0]))) {
				census_groups[ref - 1].count++;
				break;
			}
		}
	}
	wlr_log(WLR_INFO, "guest-profile: census count=%u scanned=%llu overflow=%llu valid=%#x sleep_base=%#llx runnable=%u blocked=%u groups=%u",
			census_snapshot.hdr.count, (unsigned long long)census_snapshot.hdr.scanned,
			(unsigned long long)census_snapshot.hdr.overflow, census_snapshot.hdr.valid,
			(unsigned long long)census_snapshot.hdr.sleep_base, runnable, blocked, groups);
	for (unsigned rank = 0; rank < 15 && rank < groups; ++rank) {
		unsigned top = groups;
		for (unsigned g = 0; g < groups; ++g)
			if (census_groups[g].count &&
					(top == groups || census_groups[g].count > census_groups[top].count))
				top = g;
		const struct census_group *group = &census_groups[top];
		const struct lkl_snap_census_task *t = group->first;
		wlr_log(WLR_INFO, "guest-profile: blocked rank=%u n=%u comm=%.*s syscall=%d state=%#x sleep_pc=%llx,%llx,%llx",
				rank + 1, group->count, 16, t->comm, t->syscall_number, t->state,
				(unsigned long long)t->sleep_pc[0], (unsigned long long)t->sleep_pc[1],
				(unsigned long long)t->sleep_pc[2]);
		census_groups[top].count = 0;
	}
other_snapshots:
	;
	struct lkl_snap_ext_user ext = {0};
	a = (struct lkl_ctl_snapshot_args){
		.size = sizeof(a), .kind = LKL_SNAP_EXT_USER,
		.buf = &ext, .buf_len = sizeof(ext),
	};
	rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);
	if (!rc && a.out_len == sizeof(ext) && ext.version == LKL_SNAP_EXT_USER_VERSION)
		wlr_log(WLR_INFO, "guest-profile: ext valid=%#x fault_calls=%llu major=%llu wait_tsc=%llu native_ready=%llu/%llu",
				ext.valid, (unsigned long long)ext.fault_calls,
				(unsigned long long)ext.fault_major_calls,
				(unsigned long long)ext.fault_wait_cycles,
				(unsigned long long)ext.native_ready_hits,
				(unsigned long long)ext.native_ready_misses);
	else wlr_log(WLR_ERROR, "guest-profile: ext rc=%d out=%u", rc, a.out_len);
	struct lkl_snap_perf perf = {0};
	a = (struct lkl_ctl_snapshot_args){
		.size = sizeof(a), .kind = LKL_SNAP_PERF,
		.buf = &perf, .buf_len = sizeof(perf),
	};
	rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);
	if (!rc && a.out_len == sizeof(perf) && perf.version == LKL_SNAP_PERF_VERSION)
		wlr_log(WLR_INFO, "guest-profile: perf flags=%#x entries=%llu/%llu/%llu phase_ext_tsc=%llu lease_wait_tsc=%llu linux_tsc=%llu",
				perf.flags, (unsigned long long)perf.entries[0],
				(unsigned long long)perf.entries[1], (unsigned long long)perf.entries[2],
				(unsigned long long)perf.phase_sum[LKL_PERF_EXT],
				(unsigned long long)perf.phase_sum[LKL_PERF_LEASE_WAIT],
				(unsigned long long)perf.phase_sum[LKL_PERF_LINUX]);
	else wlr_log(WLR_ERROR, "guest-profile: perf rc=%d out=%u", rc, a.out_len);
	struct lkl_snap_core fast = {0};
	a = (struct lkl_ctl_snapshot_args){
		.size = sizeof(a), .kind = LKL_SNAP_CORE,
		.buf = &fast, .buf_len = sizeof(fast),
	};
	rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);
	if (!rc && a.out_len >= offsetof(struct lkl_snap_core, guest_clock_origin_ns) +
			sizeof(fast.guest_clock_origin_ns) && fast.size >=
			offsetof(struct lkl_snap_core, guest_clock_origin_ns) +
			sizeof(fast.guest_clock_origin_ns))
		fastpath_snapshot_log(&fast);
	else
		wlr_log(WLR_ERROR, "guest-profile: fastpath snapshot rc=%d out=%u size=%u", rc, a.out_len, fast.size);
}
#endif

/* Match the core's complete ledger-end line across LOG_READ boundaries. */
static bool ledger_end_byte(unsigned char byte, unsigned *matched) {
	static const char marker[] = "ps5: ledger end ticks=";
	if (*matched < sizeof(marker) - 1) {
		*matched = byte == (unsigned char)marker[*matched] ?
			*matched + 1 : byte == (unsigned char)marker[0] ? 1 : 0;
	} else if (byte >= '0' && byte <= '9') {
		*matched = sizeof(marker);
	} else if (*matched == sizeof(marker) && byte == '\n') {
		return true;
	} else {
		*matched = byte == (unsigned char)marker[0] ? 1 : 0;
	}
	return false;
}

/* The ring cursor, the guest text splitter and the SIGBUS matcher are shared by the diagnostics worker and the
 * HALT drain (ps5wl_session_halt_drain): one drain at a time. */
static pthread_mutex_t guest_log_ring_lock = PTHREAD_MUTEX_INITIALIZER;
/* Keep complete lines across ring reads so capacity telemetry can bypass the
 * ordinary text limiter without risking partial network records. */
struct core_log_split {
	char line[961]; /* at most 960 wire bytes of text, plus LF or NUL */
	size_t used;
	bool clipped;
	bool passthrough; /* ordinary, non-telemetry text keeps its original bytes */
};
static struct core_log_split core_text_split;
#if PS5WL_PF
/* PF has its own large core ring and cursor; the ordinary text ring never
 * receives PF bulk. Follow both every 50 ms, independently of snapshot work. */
static lkl_u64 core_pf_cursor;
static pthread_t core_pf_thread;
static atomic_bool core_pf_stop;
/* Set when pcomp_hb_poll forwards the core's hb lines itself, so this follower must not. */
static atomic_bool ps5wl_core_hb_direct;
#endif
void ps5wl_session_core_hb_direct(void) {
#if PS5WL_PF
	atomic_store_explicit(&ps5wl_core_hb_direct, true, memory_order_relaxed);
#endif
}
#if PS5WL_PF
extern void *ps5wl_vulkan_symbol(const char *name) __attribute__((weak));

/* True when `ns` has passed since *last (CLOCK_MONOTONIC), and moves *last to now then. Only the follower thread calls it. */
static bool core_line_interval(struct timespec *last, int64_t ns) {
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return true;
	const int64_t delta = (int64_t)(now.tv_sec - last->tv_sec) * 1000000000 + (now.tv_nsec - last->tv_nsec);
	if (last->tv_sec != 0 && delta < ns)
		return false;
	*last = now;
	return true;
}

/* The core's `pf core gc` line (GPU registers, ps5_diag/ps5_gpuhang.c, written from a thread of its own whatever the pf layers) reaches the relay once a
 * second, once per 100 ms while a RADV stall dump is outstanding (ps5wl_radv_stall_active). A `msg=` line (Sony's fault text) and a line with a latched
 * GCVM fault always pass: they are the evidence. */
static bool core_gc_line_due(const char *line) {
	static struct timespec last;
	static int (*stall_active)(void);
	if (strstr(line, " msg=\"") != NULL || strstr(line, " gcvm=0@0:0 ") == NULL)
		return true;
	if (stall_active == NULL && ps5wl_vulkan_symbol != NULL)
		stall_active = (int (*)(void))ps5wl_vulkan_symbol("ps5wl_radv_stall_active");
	return core_line_interval(&last, stall_active != NULL && stall_active() ? 100000000 : 1000000000);
}

/* The command stream the CP is inside when the fault latches.  The core's line carries the CP's IB1 (`ib1=<base hi>:<base lo>+<offset>/<size in dwords>`);
 * the RADV stall dump looks at the first unsatisfied wait of the submission instead, which is a different place (collect-pf95b: the CP sat at dword 160543 of a
 * 347805-dword submission while the dump described dwords 212873..252651).  The IB lies in a live RADV buffer (the submission ring) mapped at its GPU address, so
 * its dwords are copied (through a pipe: an unmapped page is an EFAULT here, not a crash of this thread) and logged raw, 88 dwords a line, for offline decoding:
 * every draw, state packet and shader address the CP can be in is there.  At most GC_IB1_MAX_DWORDS, once per distinct fault page. */
#define GC_IB1_MAX_DWORDS 8192u
#define GC_IB1_LINE_DWORDS 88u
static int core_gc_copy_safely(void *dst, const void *src, size_t bytes) {
	static int fds[2] = {-1, -1};
	if (fds[0] < 0 && pipe(fds) != 0) {
		fds[0] = fds[1] = -1;
		return -1;
	}
	for (size_t done = 0; done < bytes;) {
		const size_t chunk = bytes - done < 4096 ? bytes - done : 4096;
		const ssize_t w = write(fds[1], (const char *)src + done, chunk);
		if (w <= 0)
			return -1;
		size_t got = 0;
		while (got < (size_t)w) {
			const ssize_t r = read(fds[0], (char *)dst + done + got, (size_t)w - got);
			if (r <= 0)
				return -1;
			got += (size_t)r;
		}
		done += (size_t)w;
	}
	return 0;
}

static void core_gc_ib1_dump(const char *line, int (*describe)(uint64_t, char *, size_t)) {
	static uint32_t dwords[GC_IB1_MAX_DWORDS];
	const char *at = strstr(line, " ib1=");
	unsigned hi = 0, lo = 0, off = 0, size = 0;
	if (at == NULL || sscanf(at, " ib1=%x:%x+%x/%x", &hi, &lo, &off, &size) != 4 || size == 0)
		return;
	const uint64_t va = ((uint64_t)hi << 32) | lo;
	const unsigned count = size < GC_IB1_MAX_DWORDS ? size : GC_IB1_MAX_DWORDS;
	char text[512];
	unsigned long long start = 0, bytes = 0;
	if (describe == NULL || describe(va, text, sizeof(text)) < 0 ||
			sscanf(text, "live bo=0x%llx+0x%llx", &start, &bytes) != 2 || va < start || va - start + (uint64_t)count * 4 > bytes) {
		ps5log("pf core gc ib1 va=0x%llx off=0x%x size=0x%x: not inside one live RADV buffer (%.200s)", (unsigned long long)va, off, size, describe ? text : "no ps5wl_radv_describe_va");
		return;
	}
	if (core_gc_copy_safely(dwords, (const void *)(uintptr_t)va, (size_t)count * 4) != 0) {
		ps5log("pf core gc ib1 va=0x%llx off=0x%x size=0x%x: the dwords could not be read", (unsigned long long)va, off, size);
		return;
	}
	ps5log("pf core gc ib1 va=0x%llx off=0x%x size=0x%x dwords=%u bo=0x%llx+0x%llx at_bo_off=0x%llx lines=%u of %u dwords each",
		(unsigned long long)va, off, size, count, start, bytes, (unsigned long long)(va - start), (count + GC_IB1_LINE_DWORDS - 1) / GC_IB1_LINE_DWORDS, GC_IB1_LINE_DWORDS);
	for (unsigned i = 0; i < count; i += GC_IB1_LINE_DWORDS) {
		char out[GC_IB1_LINE_DWORDS * 9 + 1];
		size_t n = 0;
		for (unsigned j = i; j < count && j < i + GC_IB1_LINE_DWORDS; j++)
			n += (size_t)snprintf(out + n, sizeof(out) - n, "%08x ", dwords[j]);
		ps5log("pf core gc ib1 +%u %s", i, out);
	}
}

/* A latched GCVM fault (`gcvm=<status>@<vmid>:<page>`, the page in 4 KiB units) names a GPU address; RADV's buffer tables say what lived there:
 * the live buffer holding it, or its live neighbours and the destroyed buffers around it (ps5wl_radv_describe_va). Once per distinct page. */
static void core_gc_fault_describe(const char *line) {
	static uint64_t last_page;
	static int (*describe)(uint64_t, char *, size_t);
	const char *at = strstr(line, " gcvm=");
	unsigned status = 0, vmid = 0;
	unsigned long long page = 0;
	if (at == NULL || sscanf(at, " gcvm=%x@%x:%llx", &status, &vmid, &page) != 3 || status == 0 || page == 0 || page == last_page)
		return;
	last_page = page;
	if (describe == NULL && ps5wl_vulkan_symbol != NULL)
		describe = (int (*)(uint64_t, char *, size_t))ps5wl_vulkan_symbol("ps5wl_radv_describe_va");
	if (describe == NULL) {
		ps5log("pf core gc fault va=0x%llx status=0x%x vmid=%u: no ps5wl_radv_describe_va", page << 12, status, vmid);
		return;
	}
	char text[2048];
	const int freed = describe((uint64_t)page << 12, text, sizeof(text));
	ps5log("pf core gc fault va=0x%llx status=0x%x vmid=%u freed_near=%d %s", page << 12, status, vmid, freed, text);
	core_gc_ib1_dump(line, describe);
}
#endif
static void core_line_network(const char *line) {
#if PS5WL_PF
	if (!strncmp(line, "pf core gc ", 11)) {
		core_gc_fault_describe(line);
		if (!core_gc_line_due(line))
			return;
	}
	/* With the window-boundary poll installed it already forwarded the hb lines at the window boundaries; between them, and with the pf windows off,
	 * nobody else does, so one a second still passes. */
	if (atomic_load_explicit(&ps5wl_core_hb_direct, memory_order_relaxed) &&
			!strncmp(line, "pf core hb ", 11)) {
		static struct timespec last_hb;
		if (!core_line_interval(&last_hb, 1000000000))
			return;
	}
	ps5log("%s", line);
#else
	wlr_log(WLR_INFO, "%s", line);
#endif
}

static bool core_line_candidate(const char *line, size_t len) {
	static const char *const prefixes[] = {
		"ps5: stats: ptguard ", "ps5: stats: ptres ", "pf core ", "pfb core ",
	};
	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		size_t prefix_len = strlen(prefixes[i]);
		size_t compared = len < prefix_len ? len : prefix_len;
		if (!memcmp(line, prefixes[i], compared))
			return true;
	}
	return false;
}

static void core_log_split_feed(struct core_log_split *split, const char *p,
		size_t n, bool pf_only) {
	while (n) {
		const char *end = memchr(p, '\n', n);
		size_t len = end ? (size_t)(end - p) : n;
		size_t room = sizeof(split->line) - 1 - split->used;
		if (!pf_only && split->passthrough) {
			guest_text_feed(0, p, len + (end != NULL));
			if (end)
				split->passthrough = false;
		} else if (!pf_only && len > room && !split->clipped) {
			/* An oversized PF record was filtered before this change; keep
			 * filtering it even when its prefix crosses a read boundary. */
			char prefix[sizeof("pfb core ") - 1];
			size_t prior = split->used < sizeof(prefix) ? split->used : sizeof(prefix);
			memcpy(prefix, split->line, prior);
			memcpy(prefix + prior, p, sizeof(prefix) - prior);
			bool pf = !memcmp(prefix, "pf core ", sizeof("pf core ") - 1) ||
				!memcmp(prefix, "pfb core ", sizeof("pfb core ") - 1);
			if (pf) {
				memcpy(split->line, prefix, sizeof(prefix));
				split->used = end ? 0 : sizeof(prefix);
				split->clipped = !end;
			} else {
				/* Ordinary text retains every byte, even past the
				 * telemetry buffer's single-line capacity. */
				guest_text_feed(0, split->line, split->used);
				guest_text_feed(0, p, len + (end != NULL));
				split->used = 0;
				split->passthrough = !end;
			}
		} else {
			size_t keep = len < room ? len : room;
			memcpy(split->line + split->used, p, keep);
			split->used += keep;
			split->clipped |= keep < len;
			if (!pf_only && !core_line_candidate(split->line, split->used)) {
				guest_text_feed(0, split->line, split->used);
				if (end)
					guest_text_feed(0, "\n", 1);
				split->used = 0;
				split->passthrough = !end;
			} else if (end) {
				bool pf = (split->used >= sizeof("pf core ") - 1 &&
					!memcmp(split->line, "pf core ", sizeof("pf core ") - 1)) ||
					(split->used >= sizeof("pfb core ") - 1 &&
					!memcmp(split->line, "pfb core ", sizeof("pfb core ") - 1));
				if (pf_only && pf) {
					if (split->clipped) {
						core_line_network("pf transport: oversized core line");
					} else {
						split->line[split->used] = '\0';
						core_line_network(split->line);
					}
				} else if (!pf_only && !pf) {
					split->line[split->used] = '\0';
					/* Capacity telemetry bypasses the guest-text limiter;
					 * ordinary text uses its original byte stream. */
					if (!split->clipped &&
						(!strncmp(split->line, "ps5: stats: ptguard ", 20) ||
						 !strncmp(split->line, "ps5: stats: ptres ", 18)))
						core_line_network(split->line);
					else {
						split->line[split->used] = '\n';
						guest_text_feed(0, split->line, split->used + 1);
					}
				}
				split->used = 0;
				split->clipped = false;
			}
		}
		if (!end)
			break;
		p += len + 1;
		n -= len + 1;
	}
}

#ifdef PS5WL_BOOT_RECIPE_TEST
void ps5wl_session_test_core_text(const char *data, size_t len, bool reset) {
	static struct core_log_split split;
	if (reset) {
		memset(&split, 0, sizeof(split));
		test_core_text_hash = 1469598103934665603ull;
		test_core_text_bytes = 0;
	}
	core_log_split_feed(&split, data, len, false);
}
uint64_t ps5wl_session_test_core_text_hash(size_t *bytes) {
	*bytes = test_core_text_bytes;
	return test_core_text_hash;
}
#endif

#if PS5WL_PF
/* PF bytes read from the core ring but not yet forwarded because the relay had
 * no room. Only the follower thread touches them. The core's own 256 KiB ring
 * holds everything unread; it evicts (and counts per kind in `pf core drop`)
 * after PF_HOLD_MS, so a slow relay costs counted core drops, never headers. */
static char core_pf_pending[16384];
static size_t core_pf_pending_len, core_pf_pending_off;

/* Feed whole lines while *room lasts; a trailing partial line is always taken. */
static size_t core_pf_feed_room(struct core_log_split *split, const char *p, size_t n,
		unsigned *room) {
	size_t used = 0;
	while (used < n) {
		const char *end = memchr(p + used, '\n', n - used);
		size_t len = end ? (size_t)(end - (p + used)) + 1 : n - used;
		if (end) {
			if (!*room)
				break;
			(*room)--;
		}
		core_log_split_feed(split, p + used, len, true);
		used += len;
	}
	return used;
}

/* Returns true when it stopped for lack of relay room (data is waiting).
 * `force` ignores room (the relay has been stalled past CORE_PF_ROOM_HOLD_MS). */
static bool core_pf_drain(struct core_log_split *split, bool force) {
	unsigned room = force ? UINT_MAX : ps5log_room();
	bool short_read = false;
	for (unsigned batch = 0; batch < 16 && !short_read; batch++) {
		if (core_pf_pending_off == core_pf_pending_len) {
			if (!room)
				return true;
			struct lkl_ctl_log_read_args a = {
				.size = sizeof(a), .buf = core_pf_pending,
				.buf_len = sizeof(core_pf_pending),
				.cursor = core_pf_cursor, .flags = LKL_LOG_READ_PF,
			};
			pthread_mutex_lock(&guest_log_ring_lock);
			int rc = ps5wl_core_ctl(LKL_CTL_LOG_READ, &a);
			pthread_mutex_unlock(&guest_log_ring_lock);
			if (rc || a.out_len > sizeof(core_pf_pending))
				break;
			core_pf_cursor = a.cursor;
			if (a.out_lost_bytes) {
				ps5log("pf transport: core ring lost %u bytes", a.out_lost_bytes);
				split->used = 0;
				split->clipped = false;
			}
			core_pf_pending_len = a.out_len;
			core_pf_pending_off = 0;
			short_read = a.out_len < sizeof(core_pf_pending) - 511;
		}
		core_pf_pending_off += core_pf_feed_room(split, core_pf_pending + core_pf_pending_off,
			core_pf_pending_len - core_pf_pending_off, &room);
		if (core_pf_pending_off < core_pf_pending_len)
			return true;
	}
	return false;
}

static bool guest_log_ring_drain(unsigned *ledger_match);

/* A relay client that is connected but never reads would hold room at zero
 * forever and starve every other subscriber. Wait this long (the core's own
 * PF_HOLD_MS) for room, then forward regardless: the stuck client is lapped
 * (counted in its lap notice and ps5log_relay_lost_lines) and the rest go on. */
#define CORE_PF_ROOM_HOLD_MS 3000

static void *core_pf_follow(void *unused) {
	(void)unused;
	struct core_log_split split = {0};
	const struct timespec interval = { .tv_nsec = 50000000 };
	struct timespec held_since = {0};
	bool forcing = false;
	while (!atomic_load_explicit(&core_pf_stop, memory_order_acquire)) {
		bool held = false;
		if (ps5wl_session_log_ready()) {
			(void)guest_log_ring_drain(NULL);
			held = core_pf_drain(&split, forcing);
		}
		if (!held) {
			held_since.tv_sec = held_since.tv_nsec = 0;
			/* Stay forcing while a stuck client still leaves no room. */
			if (ps5log_room() >= 64)
				forcing = false;
		} else if (!forcing) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (!held_since.tv_sec && !held_since.tv_nsec) {
				held_since = now;
			} else if ((now.tv_sec - held_since.tv_sec) * 1000 +
					(now.tv_nsec - held_since.tv_nsec) / 1000000 >= CORE_PF_ROOM_HOLD_MS) {
				forcing = true;
				ps5log("pf transport: relay stalled %d ms, forwarding without room",
					CORE_PF_ROOM_HOLD_MS);
			}
		}
		/* Holding lines back: wake as soon as the relay has sent some. */
		if (held && !forcing)
			(void)ps5log_wait_room(64, 50);
		else
			nanosleep(&interval, NULL);
	}
	if (ps5wl_session_log_ready()) {
		(void)guest_log_ring_drain(NULL);
		(void)core_pf_drain(&split, true);
	}
	return NULL;
}
#endif
char ps5wl_boot_error[512];

static bool boot_log_begin(lkl_u64 *cursor) {
	if (!ps5wl_runtime.result_path[0])
		return false;
	/* The ring can outlive BOOT. An out-of-range cursor is clamped to
	 * its current head, excluding failure text from earlier attempts. */
	char buf[512];
	struct lkl_ctl_log_read_args a = {
		.size = sizeof(a), .buf = buf, .buf_len = sizeof(buf), .cursor = UINT64_MAX,
	};
	pthread_mutex_lock(&guest_log_ring_lock);
	int rc = ps5wl_core_ctl(LKL_CTL_LOG_READ, &a);
	pthread_mutex_unlock(&guest_log_ring_lock);
	*cursor = a.cursor;
	return rc == 0;
}

static void capture_boot_error(lkl_u64 cursor) {
	char generic[48], line[sizeof(ps5wl_boot_error)];
	snprintf(generic, sizeof(generic), "core: BOOT err=%d ", ps5wl_boot_errno);
#ifdef LKL_BOOT_ERR_SWAP
	const bool want_swap = ps5wl_boot_errno == LKL_BOOT_ERR_SWAP;
#else
	const bool want_swap = false;
#endif
	const char *specific = want_swap ? "core: swap " : "core: rootfs ";
	size_t specific_len = strlen(specific);
	size_t generic_len = strlen(generic);
	size_t len = 0;
	bool found = false;
	/* Use the same ring but a separate cursor so forwarding still sees every
	 * message. Serialize with the diagnostics worker's LOG_READ. */
	pthread_mutex_lock(&guest_log_ring_lock);
	for (unsigned batch = 0; batch < 1024 && !found; batch++) {
		char buf[512];
		struct lkl_ctl_log_read_args a = {
			.size = sizeof(a), .buf = buf, .buf_len = sizeof(buf), .cursor = cursor,
		};
		if (ps5wl_core_ctl(LKL_CTL_LOG_READ, &a) || !a.out_len ||
				a.out_len > sizeof(buf) || a.cursor <= cursor)
			break;
		cursor = a.cursor;
		if (a.out_lost_bytes)
			len = 0;
		for (unsigned i = 0; i < a.out_len; i++) {
			if (buf[i] != '\n') {
				if (len < sizeof(line))
					line[len++] = buf[i];
				continue;
			}
			if (len < sizeof(line)) {
				line[len] = '\0';
				bool detail = !strncmp(line, specific, specific_len) &&
					strstr(line, want_swap ? " failed step=" : " failed errno=") &&
					(!want_swap || strstr(line, " errno="));
				if (detail || !strncmp(line, generic, generic_len))
					memcpy(ps5wl_boot_error, line, len + 1);
				if (detail) {
					found = true;
					break;
				}
			}
			len = 0;
		}
	}
	pthread_mutex_unlock(&guest_log_ring_lock);
}

static bool guest_log_ring_drain(unsigned *ledger_match) {
	bool ended = false;
	pthread_mutex_lock(&guest_log_ring_lock);
	for (unsigned batch = 0; batch < 32; batch++) {
		char buf[512];
		struct lkl_ctl_log_read_args a = {
			.size = sizeof(a), .buf = buf, .buf_len = sizeof(buf),
			.cursor = guest_log_cursor,
		};
		int rc = ps5wl_core_ctl(LKL_CTL_LOG_READ, &a);
		if (rc < 0 || a.out_len > sizeof(buf)) {
			wlr_log(WLR_ERROR, "guest-console: LOG_READ rc=%d len=%u", rc, a.out_len);
			break;
		}
		guest_log_cursor = a.cursor;
		if (a.out_lost_bytes)
			wlr_log(WLR_ERROR, "guest-console: %u ring bytes overwritten", a.out_lost_bytes);
		if (a.out_lost_bytes) {
			core_text_split.used = 0;
			core_text_split.clipped = false;
			core_text_split.passthrough = false;
		}
		if (a.out_len == 0) {
			guest_text_idle();
			break;
		}
		ps5_safety_guest_printk();
		/* wlroots forwards this directly to ps5log; do not queue ledger
		 * records behind ordinary, potentially blocking guest snapshots. */
		core_log_split_feed(&core_text_split, buf, a.out_len, false);
		if (ledger_match)
			for (unsigned i = 0; i < a.out_len; i++)
				if (ledger_end_byte((unsigned char)buf[i], ledger_match))
					ended = true;
		/* Kernel SIGBUS printk may straddle LOG_READ batches. Do not rely on
		 * journalctl, whose stdout can lag or be crowded by Xorg replay. */
		if (!sigbus_seen)
			for (unsigned i = 0; i < a.out_len; i++) {
				if (buf[i] == sigbus_marker[sigbus_match])
					sigbus_match++;
				else
					sigbus_match = buf[i] == sigbus_marker[0] ? 1 : 0;
				if (sigbus_match == sizeof(sigbus_marker) - 1) {
					sigbus_seen = true;
					break;
				}
			}
	}
	pthread_mutex_unlock(&guest_log_ring_lock);

	return ended;
}
/* HALT capture does not use the ordinary diagnostics worker: it can be inside
 * a guest SPAWN/WAIT or LOG_READ when the watchdog needs to HALT. The capture
 * owns separate buffers and a separate log cursor; its caller waits at most
 * five seconds even if a core control op itself never returns. */
static struct {
	pthread_mutex_t mutex;
	pthread_cond_t done;
	struct timespec until; /* shared deadline for watchdog and FINI callers */
	uint64_t deadline_ms;
	unsigned state; /* 0 not started, 1 capturing, 2 finished */
} pre_halt = { .mutex = PTHREAD_MUTEX_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

static uint64_t pre_halt_ms(void) {
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now))
		return UINT64_MAX;
	return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

/* One capture, either the HALT one-shot ("pre-halt: ...") or a triggered deep snapshot ("deep id=N reason=...: ..."). */
struct capture {
	unsigned id;           /* 0: the pre-halt capture */
	const char *why;
	uint64_t deadline;
};

static void cap_log(const struct capture *c, enum wlr_log_importance level, const char *fmt, ...)
		__attribute__((format(printf, 3, 4)));
static void cap_log(const struct capture *c, enum wlr_log_importance level, const char *fmt, ...) {
	char text[900];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	if (c->id)
		wlr_log(level, "deep id=%u reason=%s: %s", c->id, c->why, text);
	else
		wlr_log(level, "pre-halt: %s", text);
}

/* The ctl-based part, shared by both: STATE, the census (blocked tasks first), the lease of every CPU and the core's thread table. A deep capture
 * raises the task budget (the pre-halt one keeps its 128 lines) and paces its output so the relay's ring is not lapped by its own burst. */
static void capture_ctl_locked(const struct capture *c) {
	const uint64_t deadline = c->deadline;
	struct lkl_ctl_state_args state = { .size = sizeof(state) };
	int rc = ps5wl_core_ctl(LKL_CTL_STATE, &state);
	cap_log(c, rc ? WLR_ERROR : WLR_INFO,
		"state rc=%d state=%u dead_reason=%u generation=%llu flags=%#x",
		rc, state.state, state.dead_reason, (unsigned long long)state.boot_generation, state.flags);

	/* 1024 records fit in a fixed, one-shot buffer. Log blocked tasks first,
	 * then runnable tasks up to the bounded forwarding budget. */
	static union {
		struct lkl_snap_census hdr;
		unsigned char bytes[sizeof(struct lkl_snap_census) +
			LKL_SNAP_CENSUS_MAX * sizeof(struct lkl_snap_census_task)];
	} census;
	struct lkl_ctl_snapshot_args a = {
		.size = sizeof(a), .kind = LKL_SNAP_CENSUS,
		.buf = &census, .buf_len = sizeof(census),
	};
	unsigned attempts = 0;
	do {
		a.out_len = 0;
		rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);
		attempts++;
		if (rc != -EBUSY || attempts == 5 || pre_halt_ms() >= deadline)
			break;
		const struct timespec pause = { .tv_nsec = 50000000 };
		nanosleep(&pause, NULL);
	} while (pre_halt_ms() < deadline);
	if (!rc && a.out_len >= sizeof(census.hdr) && a.out_len <= sizeof(census) &&
			census.hdr.version == LKL_SNAP_CENSUS_VERSION &&
			census.hdr.entry_size == sizeof(struct lkl_snap_census_task) &&
			census.hdr.count <= LKL_SNAP_CENSUS_MAX &&
			a.out_len >= sizeof(census.hdr) +
				census.hdr.count * sizeof(struct lkl_snap_census_task)) {
		const unsigned budget = c->id ? 400 : 128;
		unsigned emitted = 0, blocked = 0;
		for (unsigned i = 0; i < census.hdr.count; i++)
			blocked += census.hdr.entries[i].state != 0;
		cap_log(c, WLR_INFO, "census count=%u scanned=%llu overflow=%llu valid=%#x sleep_base=%#llx blocked=%u attempts=%u",
			census.hdr.count, (unsigned long long)census.hdr.scanned,
			(unsigned long long)census.hdr.overflow, census.hdr.valid,
			(unsigned long long)census.hdr.sleep_base, blocked, attempts);
		for (unsigned pass = 0; pass < 2 && pre_halt_ms() < deadline; pass++)
			for (unsigned i = 0; i < census.hdr.count && emitted < budget; i++) {
				const struct lkl_snap_census_task *t = &census.hdr.entries[i];
				if ((t->state == 0) != (pass == 1))
					continue;
				cap_log(c, WLR_INFO, "task pid=%d tgid=%d ppid=%d comm=%.*s state=%#x exit=%#x syscall=%d blocked_ms=%u mm=%#llx owner=%d owner_state=%#x waiters=%u pending=%#llx shared=%#llx notify=%u/%u pc=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx",
					t->pid, t->tgid, t->ppid, 16, t->comm,
					t->state, t->exit_state, t->syscall_number, t->blocked_since_ms,
					(unsigned long long)t->mm_id, t->lock_owner_pid,
					t->lock_owner_state, t->lock_waiters,
					(unsigned long long)t->pending_signals, (unsigned long long)t->shared_signals,
					t->notify_count, t->notify_missing,
					(unsigned long long)t->sleep_pc[0], (unsigned long long)t->sleep_pc[1],
					(unsigned long long)t->sleep_pc[2], (unsigned long long)t->sleep_pc[3],
					(unsigned long long)t->sleep_pc[4], (unsigned long long)t->sleep_pc[5],
					(unsigned long long)t->sleep_pc[6], (unsigned long long)t->sleep_pc[7],
					(unsigned long long)t->sleep_pc[8], (unsigned long long)t->sleep_pc[9],
					(unsigned long long)t->sleep_pc[10], (unsigned long long)t->sleep_pc[11]);
				emitted++;
				if (c->id && emitted % 16 == 0) {
					const struct timespec pace = { .tv_nsec = 4000000 };
					nanosleep(&pace, NULL);
				}
			}
		cap_log(c, WLR_INFO, "census emitted=%u omitted=%u", emitted,
			census.hdr.count - emitted);
	} else
		cap_log(c, WLR_ERROR, "census rc=%d out=%u attempts=%u", rc, a.out_len, attempts);

	if (pre_halt_ms() < deadline) {
		static struct lkl_snap_lease_with_bind lease;
		a = (struct lkl_ctl_snapshot_args) {
			.size = sizeof(a), .kind = LKL_SNAP_LEASE, .buf = &lease,
			.buf_len = sizeof(lease),
			.reserved = { LKL_SNAPF_LEASE_CPUS | LKL_SNAPF_LEASE_EXT_CPUS },
		};
		rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);
		if (!rc && a.out_len >= offsetof(struct lkl_snap_lease, cpus) &&
				lease.lease.version == LKL_SNAP_LEASE_VERSION) {
			const struct lkl_snap_lease *l = &lease.lease;
			cap_log(c, WLR_INFO, "lease state=%u flags=%#x ncpus=%u threshold=%u trips=%llu host_irq=%#llx out=%u",
				l->state, l->flags, l->ncpus, l->threshold_ms,
				(unsigned long long)l->trips, (unsigned long long)l->host_irq_pending, a.out_len);
			for (unsigned i = 0; i < l->ncpus && i < LKL_SNAP_LEASE_MAX_CPUS &&
					pre_halt_ms() < deadline; i++) {
				const struct lkl_snap_lease_cpu *cpu = i < LKL_SNAP_LEASE_BASE_CPUS ?
					&l->cpus[i] : &lease.cpus_ext[i - LKL_SNAP_LEASE_BASE_CPUS];
				size_t end = i < LKL_SNAP_LEASE_BASE_CPUS ?
					offsetof(struct lkl_snap_lease, cpus) + (i + 1) * sizeof(*cpu) :
					offsetof(struct lkl_snap_lease_with_bind, cpus_ext) +
						(i - LKL_SNAP_LEASE_BASE_CPUS + 1) * sizeof(*cpu);
				if (a.out_len < end) break;
				cap_log(c, WLR_INFO, "lease cpu=%u owner=%#llx count=%llu sleepers=%llu handoffs=%llu held_ms=%llu cpu_ms=%llu run=%u pid=%d comm=%.*s state=%#x key=%u pc=%#llx caller=%#llx hostop=%#llx,%#llx,%#llx,%#llx,%llu irq=%#llx",
					i, (unsigned long long)cpu->owner, (unsigned long long)cpu->count,
					(unsigned long long)cpu->sleepers, (unsigned long long)cpu->handoffs,
					(unsigned long long)cpu->held_ms, (unsigned long long)cpu->held_cpu_ms,
					cpu->holder_run_state, cpu->cur_pid, 16, cpu->cur_comm, cpu->cur_state, cpu->cur_key,
					(unsigned long long)cpu->pc, (unsigned long long)cpu->caller_pc,
					(unsigned long long)cpu->hostop_ph, (unsigned long long)cpu->hostop_ip,
					(unsigned long long)cpu->hostop_a, (unsigned long long)cpu->hostop_b,
					(unsigned long long)cpu->hostop_ms, (unsigned long long)cpu->irq_flags);
			}
		} else
			cap_log(c, WLR_ERROR, "lease --cpus rc=%d out=%u version=%u",
				rc, a.out_len, lease.lease.version);
	}

	if (pre_halt_ms() < deadline) {
		/* A private cursor begins at the ring head, so old guest output cannot
		 * consume the bounded thread-table forwarding budget. */
		char text[512];
		struct lkl_ctl_log_read_args log = {
			.size = sizeof(log), .buf = text, .buf_len = sizeof(text),
			.cursor = UINT64_MAX,
		};
		int cursor_rc = ps5wl_core_ctl(LKL_CTL_LOG_READ, &log);
		uint64_t cursor = log.cursor;
		struct lkl_snap_core core = {0};
		a = (struct lkl_ctl_snapshot_args) {
			.size = sizeof(a), .kind = LKL_SNAP_CORE, .buf = &core,
			.buf_len = sizeof(core), .reserved = { LKL_SNAPF_THREADS },
		};
		rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a);
		cap_log(c, rc ? WLR_ERROR : WLR_INFO,
			"core --threads rc=%d out=%u state=%u live=%u linux_tasks=%u host_threads=%llu parked=%llu waiters=%llu entries=%llu",
			rc, a.out_len, core.state, core.proc_live, core.linux_user_tasks,
			(unsigned long long)core.host_nkthread, (unsigned long long)core.host_nparked,
			(unsigned long long)core.host_nwaiters, (unsigned long long)core.host_entries_open);
		if (!rc && !cursor_rc)
			for (unsigned i = 0; i < 128 && pre_halt_ms() < deadline; i++) {
				log.cursor = cursor;
				log.out_len = 0;
				if (ps5wl_core_ctl(LKL_CTL_LOG_READ, &log) ||
						!log.out_len || log.out_len > sizeof(text) || log.cursor <= cursor)
					break;
				cursor = log.cursor;
				cap_log(c, WLR_INFO, "threads %.*s", (int)log.out_len, text);
			}
	}
}

/* The census and lease buffers are static: a HALT capture that arrives while a deep one runs waits for it only until its own deadline. */
static void capture_ctl(const struct capture *c) {
	static pthread_mutex_t buffers = PTHREAD_MUTEX_INITIALIZER;
	while (pthread_mutex_trylock(&buffers)) {
		if (pre_halt_ms() >= c->deadline) {
			cap_log(c, WLR_ERROR, "ctl capture skipped: another capture holds the buffers");
			return;
		}
		const struct timespec pause = { .tv_nsec = 5000000 };
		nanosleep(&pause, NULL);
	}
	capture_ctl_locked(c);
	pthread_mutex_unlock(&buffers);
}

static void *pre_halt_capture(void *unused) {
	(void)unused;
	const uint64_t started = pre_halt_ms();
	const struct capture c = { .id = 0, .why = "halt", .deadline = pre_halt.deadline_ms };
	capture_ctl(&c);
	cap_log(&c, WLR_INFO, "capture complete elapsed_ms=%llu",
		(unsigned long long)(pre_halt_ms() - started));
	pthread_mutex_lock(&pre_halt.mutex);
	pre_halt.state = 2;
	pthread_cond_broadcast(&pre_halt.done);
	pthread_mutex_unlock(&pre_halt.mutex);
	return NULL;
}

/* ---- the triggered deep snapshot (metrics plan section 4, stages H1 and G) ---- */
extern size_t ps5wl_fe_beacon_recent(unsigned max, char *buf, size_t cap) __attribute__((weak));
#ifndef PS5WL_BOOT_RECIPE_TEST
static void host_fd_census_sample(void);
static void host_memory_basic(void);
#endif

/* H1 extras: SNAP_EXT_USER and SNAP_PERF counters, the process's fd census and allocator, the sampler's last minute and the last block-layer
 * lines, and the frontend's last eight beacons. Reads only; a capture thread makes the ctl calls, the beacon only publishes. */
static void deep_extras(const struct capture *c) {
	static struct lkl_snap_ext_user ext;
	struct lkl_ctl_snapshot_args a = {
		.size = sizeof(a), .kind = LKL_SNAP_EXT_USER, .buf = &ext, .buf_len = sizeof(ext),
	};
	int rc = pre_halt_ms() < c->deadline ? ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a) : -ETIMEDOUT;
	if (!rc && a.out_len >= offsetof(struct lkl_snap_ext_user, uaccess_bytes)) {
		cap_log(c, WLR_INFO, "ext_user valid=%#x fault_calls=%llu wait_cyc=%llu lease_cyc=%llu mm_fault_cyc=%llu major=%llu retries=%llu queue_cyc=%llu contended=%llu handoff=%llu "
			"entry_diag=%llu/%llu/%llu/%llu dead_unwinds=%llu notifiers=%llu lockless_viol=%llu",
			ext.valid, (unsigned long long)ext.fault_calls, (unsigned long long)ext.fault_wait_cycles,
			(unsigned long long)ext.fault_lease_cycles, (unsigned long long)ext.fault_mm_fault_cycles,
			(unsigned long long)ext.fault_major_calls, (unsigned long long)ext.fault_retries,
			(unsigned long long)ext.fault_queue_cycles, (unsigned long long)ext.fault_contended_calls,
			(unsigned long long)ext.fault_handoff_calls,
			(unsigned long long)ext.entry_diag_count[0], (unsigned long long)ext.entry_diag_count[1],
			(unsigned long long)ext.entry_diag_count[2], (unsigned long long)ext.entry_diag_count[3],
			(unsigned long long)ext.dead_unwinds, (unsigned long long)ext.mm_notifiers_live,
			(unsigned long long)ext.lockless_switch_violations);
	} else
		cap_log(c, WLR_ERROR, "ext_user rc=%d out=%u", rc, a.out_len);

	static struct lkl_snap_perf perf;
	a = (struct lkl_ctl_snapshot_args) {
		.size = sizeof(a), .kind = LKL_SNAP_PERF, .buf = &perf, .buf_len = sizeof(perf),
	};
	rc = pre_halt_ms() < c->deadline ? ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &a) : -ETIMEDOUT;
	if (!rc && a.out_len >= offsetof(struct lkl_snap_perf, entries) + sizeof(perf.entries)) {
		cap_log(c, WLR_INFO, "perf flags=%#x entries=%llu/%llu/%llu sum=%llu/%llu/%llu/%llu/%llu max=%llu/%llu/%llu/%llu/%llu",
			perf.flags, (unsigned long long)perf.entries[0], (unsigned long long)perf.entries[1],
			(unsigned long long)perf.entries[2],
			(unsigned long long)perf.phase_sum[0], (unsigned long long)perf.phase_sum[1], (unsigned long long)perf.phase_sum[2],
			(unsigned long long)perf.phase_sum[3], (unsigned long long)perf.phase_sum[4],
			(unsigned long long)perf.phase_max[0], (unsigned long long)perf.phase_max[1], (unsigned long long)perf.phase_max[2],
			(unsigned long long)perf.phase_max[3], (unsigned long long)perf.phase_max[4]);
	} else
		cap_log(c, WLR_ERROR, "perf rc=%d out=%u", rc, a.out_len);

#ifndef PS5WL_BOOT_RECIPE_TEST
	host_fd_census_sample();
	host_memory_basic();
#endif

	pthread_mutex_lock(&deep_recent.mutex);
	char blk[2][sizeof(deep_recent.blk[0])];
	memcpy(blk, deep_recent.blk, sizeof(blk));
	const unsigned count = deep_recent.sample_count;
	static char samples[DEEP_RECENT_LINES][DEEP_RECENT_BYTES];
	const unsigned first = count > DEEP_RECENT_LINES ? count - DEEP_RECENT_LINES : 0;
	for (unsigned i = first; i < count; i++)
		memcpy(samples[i - first], deep_recent.sample[i % DEEP_RECENT_LINES], DEEP_RECENT_BYTES);
	pthread_mutex_unlock(&deep_recent.mutex);
	for (unsigned i = 0; i < 2; i++)
		if (blk[i][0])
			cap_log(c, WLR_INFO, "last-%s %.*s", i ? "blkdiag" : "blk-hostwait", 480, blk[i]);
	for (unsigned i = 0; i < count - first; i++) {
		cap_log(c, WLR_INFO, "recent-%.*s", 190, samples[i]);
		if (i % 16 == 15) {
			const struct timespec pace = { .tv_nsec = 4000000 };
			nanosleep(&pace, NULL);
		}
	}
	if (ps5wl_fe_beacon_recent) {
		static char beacons[FE_BEACON_RECENT * (FE_BEACON_LINE_MAX + 2) + 1];
		ps5wl_fe_beacon_recent(FE_BEACON_RECENT, beacons, sizeof(beacons));
		for (char *line = beacons; *line;) {
			char *end = strchr(line, '\n');
			if (end)
				*end = '\0';
			cap_log(c, WLR_INFO, "%.*s", 700, line);
			if (!end)
				break;
			line = end + 1;
		}
	}
}

/* Stage G: one guest process (guest_sampler.h GS_DEEP_SH), spawned and reaped here. Its output goes to /dev/kmsg and returns through the core ring that
 * the diagnostics worker drains; this thread never reads the console, so a wedged worker cannot stall the capture, only the delivery of its lines. */
static void deep_guest_stage(const struct capture *c) {
	static char argv[sizeof(GS_DEEP_SH) + 192];
	size_t n = 11;
	memcpy(argv, "/bin/sh\0-c\0", 11);
	char why[64];
	snprintf(why, sizeof(why), "%s", c->why);
	for (char *p = why; *p; p++)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '.'))
			*p = '_';
	const int w = snprintf(argv + n, sizeof(argv) - n, "id=%u; why='%s';\n", c->id, why);
	if (w < 0 || n + (size_t)w + sizeof(GS_DEEP_SH) > sizeof(argv)) {
		cap_log(c, WLR_ERROR, "stage-g script does not fit");
		return;
	}
	n += (size_t)w;
	memcpy(argv + n, GS_DEEP_SH, sizeof(GS_DEEP_SH));
	n += sizeof(GS_DEEP_SH);
	const int pid = guest_snapshot_spawn("deep", "stage-g", "/bin/sh", argv, n, 3);
	if (!pid)
		return;
	for (unsigned i = 0; i < 250; i++) {
		struct lkl_ctl_wait_args wait = { .size = sizeof(wait), .pid = pid, .options = 1 };
		const int rc = ps5wl_core_ctl(LKL_CTL_WAIT, &wait);
		if (rc < 0 || wait.out_linux_errno || wait.out_pid == pid) {
			cap_log(c, rc == 0 && !wait.out_linux_errno && !wait.out_status ? WLR_INFO : WLR_ERROR,
				"stage-g wait ctl=%d linux_errno=%d pid=%d status=%d", rc, wait.out_linux_errno, wait.out_pid, wait.out_status);
			return;
		}
		const struct timespec pause = { .tv_nsec = 100000000 };
		nanosleep(&pause, NULL);
	}
	cap_log(c, WLR_ERROR, "stage-g pid=%d not finished in 25 s", pid);
}

struct deep_job {
	unsigned cls, id;
	char why[64];
};

static void *deep_capture_thread(void *arg) {
	struct deep_job *job = arg;
	const uint64_t started = pre_halt_ms();
	const struct capture c = { .id = job->id, .why = job->why, .deadline = started + 8000 };
	cap_log(&c, WLR_ERROR, "begin class=T%u", job->cls);
	capture_ctl(&c);
	deep_extras(&c);
	deep_guest_stage(&c);
	cap_log(&c, WLR_INFO, "capture complete elapsed_ms=%llu", (unsigned long long)(pre_halt_ms() - started));
	deep_gate_done(&deep_gate);
	free(job);
	return NULL;
}

/* Any thread, never blocking: the rate limits and the single capture in flight are the gate's (deep_trigger.h); the capture runs on its own detached
 * thread, so a core that does not answer costs that thread, not the caller (the watchdog, the sampler's text sink, the poll worker). */
void ps5wl_session_deep_request(unsigned cls, const char *reason) {
	if (!ps5wl_session_log_ready())
		return;
	pthread_mutex_lock(&pre_halt.mutex);
	const unsigned halting = pre_halt.state;
	pthread_mutex_unlock(&pre_halt.mutex);
	if (halting)
		return;
	const uint64_t now = pre_halt_ms();
	const unsigned id = deep_gate_admit(&deep_gate, cls, now ? now : 1);
	if (!id)
		return;
	struct deep_job *job = calloc(1, sizeof(*job));
	if (!job) {
		deep_gate_done(&deep_gate);
		return;
	}
	job->cls = cls;
	job->id = id;
	snprintf(job->why, sizeof(job->why), "%s", reason ? reason : "unspecified");
#ifdef PS5WL_BOOT_RECIPE_TEST
	/* The host fake core is single threaded: the capture runs inline there. */
	deep_capture_thread(job);
#else
	pthread_attr_t attr;
	pthread_t thread;
	int rc = pthread_attr_init(&attr);
	if (!rc) {
		rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		if (!rc)
			rc = pthread_create(&thread, &attr, deep_capture_thread, job);
		pthread_attr_destroy(&attr);
	}
	if (rc) {
		wlr_log(WLR_ERROR, "deep id=%u reason=%s: capture thread create rc=%d", id, job->why, rc);
		deep_gate_done(&deep_gate);
		free(job);
	}
#endif
}

void ps5wl_session_pre_halt_capture(void) {
	struct timespec until;
	if (clock_gettime(CLOCK_REALTIME, &until))
		return;
	until.tv_sec += 5;
	pthread_mutex_lock(&pre_halt.mutex);
	if (!pre_halt.state) {
		pthread_t thread;
		pre_halt.state = 1;
		pre_halt.until = until;
		uint64_t now = pre_halt_ms();
		pre_halt.deadline_ms = now > UINT64_MAX - 5000 ? UINT64_MAX : now + 5000;
		int rc = pthread_create(&thread, NULL, pre_halt_capture, NULL);
		if (rc) {
			pre_halt.state = 2;
			wlr_log(WLR_ERROR, "pre-halt: capture thread create rc=%d", rc);
		} else
			pthread_detach(thread); /* a stuck core syscall cannot block HALT */
	}
	int rc = 0;
	while (pre_halt.state == 1 && rc == 0)
		rc = pthread_cond_timedwait(&pre_halt.done, &pre_halt.mutex, &pre_halt.until);
	pthread_mutex_unlock(&pre_halt.mutex);
	if (rc)
		wlr_log(WLR_ERROR, "pre-halt: capture deadline reached rc=%d; proceeding to HALT", rc);
}

void ps5wl_session_log_poll(void) {
	if (atomic_exchange_explicit(&guest_boot_setup_pending, false, memory_order_acq_rel)) {
		deep_t1_reset(&deep_t1);
		script_open();
	}
	(void)guest_log_ring_drain(NULL);
	if (sigbus_seen && !quartet_after_sigbus &&
			atomic_load_explicit(&core_log_booted, memory_order_acquire)) {
		quartet_after_sigbus = true;
		quartet_snapshot("after-first-sigbus");
	}
	++gpu_stats_polls;
	{
		struct lkl_ctl_bridge_args a = {
			.size = sizeof(a), .action = LKL_BRIDGE_A_STATS,
		};
		int rc = ps5wl_core_ctl(LKL_CTL_BRIDGE, &a);
		const struct lkl_gpu_stats *g = &a.stats.gpu;
		const struct lkl_snd_stats *snd = &a.stats.snd;
		if (gpu_stats_polls <= 12 || gpu_stats_polls % 5 == 0) {
		wlr_log(WLR_INFO, "guest-gpu: poll=%u rc=%d req=%llu ok=%llu err=%llu malformed=%llu "
				"conn=%llu conn_err=%llu io_err=%llu io_to=%llu socket_eof=%llu "
				"ctx_lost=%llu ctx_lost_live=%u stale_events=%llu fences_failed=%llu ctx_destroyed=%llu "
				"fences_submitted=%llu fences_completed=%llu waits_armed=%llu "
				"doorbells_fired=%llu doorbell_eof=%llu "
				"capset=%u threads=%u fds=%u frames=%u pending=%u snd_ctl=%llu snd_err=%llu snd_tx=%llu "
				"snd_done=%llu snd_io_err=%llu snd_bad=%llu snd_pa_req=%llu snd_pa_bytes=%llu "
				"snd_underflow=%llu snd_timeout=%llu",
				gpu_stats_polls, rc,
				(unsigned long long)g->requests, (unsigned long long)g->resp_ok,
				(unsigned long long)g->resp_err, (unsigned long long)g->malformed,
				(unsigned long long)g->connects, (unsigned long long)g->connect_failures,
				(unsigned long long)g->io_errors, (unsigned long long)g->io_timeouts,
				(unsigned long long)g->socket_eof, (unsigned long long)g->ctx_lost,
				g->ctx_lost_live, (unsigned long long)g->stale_events,
				(unsigned long long)g->fences_failed, (unsigned long long)g->ctx_destroyed,
				(unsigned long long)g->fences_submitted,
				(unsigned long long)g->fences_completed,
				(unsigned long long)g->waits_armed,
				(unsigned long long)g->doorbells_fired,
				(unsigned long long)g->doorbell_eof,
				g->capset_size, g->nthreads, g->native_fds, g->sc_frames,
				g->fences_pending,
				(unsigned long long)snd->ctl_requests,
				(unsigned long long)snd->ctl_errors,
				(unsigned long long)snd->tx_buffers,
				(unsigned long long)snd->tx_ok,
				(unsigned long long)snd->tx_io_err,
				(unsigned long long)snd->malformed,
				(unsigned long long)snd->pa_requests,
				(unsigned long long)snd->pa_bytes_out,
				(unsigned long long)snd->pa_underflows,
				(unsigned long long)snd->io_timeouts);
#if !defined(PS5WL_BOOT_RECIPE_TEST)
		/* The sealed bridge ABI and running core both carry this counter. */
		wlr_log(WLR_INFO, "guest-gpu: gpu_handshake_refused=%llu",
			(unsigned long long)a.gpu_handshake_refused);
#endif
		}
		/* T1 (replaces the old "GPU requests flat" rule, which fired 809 times on an idle desktop): after user login, with frames already presented,
		 * scanout frames flat for 5 polls while GPU requests keep rising means the guest asks for work and nothing reaches the screen. A stall repeats
		 * once a minute until a frame arrives (deep_trigger.h); the deep capture has its own gate. */
		if (rc == 0 && login_seen && g->requests && g->sc_frames) {
			if (deep_t1_step(&deep_t1, g->sc_frames, g->requests)) {
				wlr_log(WLR_ERROR, "guest-gpu: scanout frames flat for %u polls while requests rise req=%llu frames=%u; read-only task snapshot and deep capture",
					deep_t1.flat_polls, (unsigned long long)g->requests, g->sc_frames);
				guest_gpu_stall_snapshot();
				ps5wl_session_deep_request(DEEP_T1_GPU_STALL, "gpu-frames-flat-requests-rising");
			}
		} else {
			deep_t1_reset(&deep_t1);
		}
	}
	if (atomic_load_explicit(&core_log_booted, memory_order_acquire)) {
		++guest_log_polls;
		if (guest_log_polls == 1) {
			disk_journal_snapshot("session-start");
#if PS5WL_PROFILE
			/* Bench service stdout can stop relaying the X11 user's private log
			 * while graphics keeps running. Follow it directly, before Plasma
			 * autostart, so current-boot Vulkan probes cannot be mistaken for
			 * stale copies from an earlier boot. */
			if (profile_guest) {
				static const char graphics_argv[] = "/usr/bin/tail\0--follow=name\0--retry\0"
					"--lines=0\0/home/ps5bench/ps5wl-graphics.log\0";
				struct lkl_ctl_spawn_args graphics = {
					.size = sizeof(graphics), .flags = LKL_SPAWN_F_CONSOLE,
					.path = "/usr/bin/tail", .argv_buf = graphics_argv,
					.argv_len = sizeof(graphics_argv) - 1, .argc = 5,
				};
				int rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &graphics);
				if (!rc && !graphics.out_linux_errno && graphics.out_pid > 0) {
					guest_output_active = 1;
					wlr_log(WLR_INFO, "guest-profile: read-only current-boot graphics log follower pid=%d",
						graphics.out_pid);
				} else
					wlr_log(WLR_ERROR, "guest-profile: graphics log follower ctl=%d linux_errno=%d",
						rc, graphics.out_linux_errno);
			}
#endif
		}
		guest_sample_reap();
		if (guest_log_polls % 10 == 0 && !sampler_pid)
			guest_sample();
		if (guest_log_polls % 60 == 0)
			guest_soft_renderer_sample();
		if (guest_log_polls % 20 == 7)
			guest_procmem_sample();
		guest_memclass_reap();
		if (guest_log_polls % 180 == 41)
			guest_memclass_sample();
#if PS5WL_PROFILE
		if (++profile_polls % 60 == 0)
			profile_snapshot();
#endif
		if (login_seen && !quartet_after_login && guest_log_polls - login_poll >= 60) {
			quartet_after_login = true;
			quartet_snapshot("login-plus-60s");
		}
	}
	if (guest_log_polls == 30) {
		/* Capture small proc reports before the followers start replaying
		 * logs into the same destructive stdout console ring. */
		fbdev_snapshot();
		/* An installed getty@tty1 link is not proof the VT keyboard works:
		 * record the live unit, active VT and stock SysRq mask read-only. */
		static const char input_argv[] = "/bin/sh\0-c\0"
			"printf 'guest-input sysrq='; cat /proc/sys/kernel/sysrq; "
			"printf 'guest-input tty0='; test -e /dev/tty0 && echo present || echo missing; "
			"printf 'guest-input active-vt='; /usr/bin/fgconsole 2>&1; "
			"printf 'guest-input getty='; /usr/bin/systemctl show getty@tty1.service "
			"-p LoadState -p UnitFileState -p ActiveState -p SubState -p Result --no-pager; "
			"/usr/bin/journalctl -b -u getty@tty1.service -n 8 --no-pager\0";
		guest_snapshot("input", "boot", "/bin/sh", input_argv, sizeof(input_argv) - 1, 3);
		/* /dev/console is the screen VT. Replay the current journal so early
		 * userspace messages do not fall into the gap before this follower. */
		static const char argv[] = "/usr/bin/journalctl\0--boot\0--follow\0--no-pager\0"
			"--no-tail\0--output=short-monotonic\0";
		struct lkl_ctl_spawn_args s = {
			.size = sizeof(s), .flags = LKL_SPAWN_F_CONSOLE,
			.path = "/usr/bin/journalctl", .argv_buf = argv,
			.argv_len = sizeof(argv) - 1, .argc = 6,
		};
		int rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &s);
		if (rc == 0 && s.out_linux_errno == 0 && s.out_pid > 0) {
			guest_output_active = 1;
			wlr_log(WLR_INFO, "guest-process: read-only journalctl follower pid=%d", s.out_pid);
		} else {
			wlr_log(WLR_ERROR, "guest-process: journalctl unavailable ctl=%d linux_errno=%d pid=%d",
					rc, s.out_linux_errno, s.out_pid);
		}
		/* `tail -F` retries paths not created yet and reopens Xorg.0.log
		 * after each SDDM restart; no shell, guest config, or write. */
		static const char xorg_argv[] = "/usr/bin/tail\0--follow=name\0--retry\0"
			"--lines=+1\0/var/log/Xorg.0.log\0/var/log/Xorg.0.log.old\0"
			"/var/log/sddm.log\0";
		struct lkl_ctl_spawn_args xorg = {
			.size = sizeof(xorg), .flags = LKL_SPAWN_F_CONSOLE,
			.path = "/usr/bin/tail", .argv_buf = xorg_argv,
			.argv_len = sizeof(xorg_argv) - 1, .argc = 7,
		};
		rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &xorg);
		if (rc == 0 && xorg.out_linux_errno == 0 && xorg.out_pid > 0) {
			guest_output_active = 1;
			wlr_log(WLR_INFO, "guest-process: read-only Xorg/SDDM tail pid=%d", xorg.out_pid);
		} else {
			wlr_log(WLR_ERROR, "guest-process: Xorg/SDDM tail unavailable ctl=%d linux_errno=%d pid=%d",
					rc, xorg.out_linux_errno, xorg.out_pid);
		}
		/* Discover per-user Steam, Proton and UE logs as they appear. The
		 * watcher only reads files and bounds both its followers and output. */
		struct lkl_ctl_spawn_args game_logs = {
			.size = sizeof(game_logs), .flags = LKL_SPAWN_F_CONSOLE,
			.path = "/bin/sh", .argv_buf = guest_file_logs_argv,
			.argv_len = sizeof(guest_file_logs_argv) - 1, .argc = 3,
		};
		rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &game_logs);
		if (rc == 0 && game_logs.out_linux_errno == 0 && game_logs.out_pid > 0) {
			guest_output_active = 1;
			wlr_log(WLR_INFO, "guest-process: read-only Steam/game log follower pid=%d",
					game_logs.out_pid);
		} else {
			wlr_log(WLR_ERROR, "guest-process: Steam/game log follower unavailable ctl=%d linux_errno=%d pid=%d",
					rc, game_logs.out_linux_errno, game_logs.out_pid);
		}
#if PS5WL_PROFILE
		if (profile_guest) {
			static const char argv[] = "/usr/bin/tail\0--follow=name\0--retry\0"
				"--lines=+1\0/var/log/ps5wl-bench.log\0/var/log/ps5wl-trace.log\0";
			struct lkl_ctl_spawn_args bench = {
				.size = sizeof(bench), .flags = LKL_SPAWN_F_CONSOLE,
				.path = "/usr/bin/tail", .argv_buf = argv,
				.argv_len = sizeof(argv) - 1, .argc = 6,
			};
			rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &bench);
			if (!rc && !bench.out_linux_errno && bench.out_pid > 0) {
				guest_output_active = 1;
				wlr_log(WLR_INFO, "guest-profile: read-only benchmark/trace log follower pid=%d", bench.out_pid);
			} else wlr_log(WLR_ERROR, "guest-profile: benchmark log follower ctl=%d linux_errno=%d", rc, bench.out_linux_errno);
		}
#endif
		guest_net_probe_start();
	}
	guest_process_drain();
	if (net_probe_pid > 0) {
		struct lkl_ctl_wait_args w = {
			.size = sizeof(w), .pid = net_probe_pid, .options = 1,
		};
		int rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
		if (rc < 0 || w.out_linux_errno != 0 || w.out_pid == net_probe_pid) {
			wlr_log(rc == 0 && w.out_linux_errno == 0 && w.out_status == 0 ? WLR_INFO : WLR_ERROR,
					"guest-process: network-ready probe done ctl=%d linux_errno=%d pid=%d status=%d",
					rc, w.out_linux_errno, w.out_pid, w.out_status);
			net_probe_pid = 0;
		}
	}
#if PS5WL_PROFILE
	if (trace_pid > 0) {
		struct lkl_ctl_wait_args w = {
			.size = sizeof(w), .pid = trace_pid, .options = 1,
		};
		int rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
		if (rc < 0 || w.out_linux_errno || w.out_pid == trace_pid) {
			wlr_log(rc == 0 && !w.out_linux_errno && !w.out_status ? WLR_INFO : WLR_ERROR,
				"guest-profile: 10s trace complete ctl=%d linux_errno=%d pid=%d status=%d",
				rc, w.out_linux_errno, w.out_pid, w.out_status);
			trace_pid = 0;
		}
	}
#endif
	if (xorg_exit_seen && !quartet_after_xorg) {
		quartet_after_xorg = true;
		quartet_snapshot("after-xorg-exit");
	}
	if (atomic_exchange_explicit(&guest_script_stop_pending, false, memory_order_acq_rel))
		script_close();
	script_tick();
}

/* The only Wayland-loop work here is a nonblocking completion notification.
 * The worker owns every LOG_READ, CONSOLE, SPAWN, WAIT and scripted guest
 * action in log_poll; none may hold the compositor's heartbeat hostage. */
static int guest_diag_completed(int fd, uint32_t mask, void *data) {
	(void)mask;
	(void)data;
	char completions[32];
	while (recv(fd, completions, sizeof(completions), 0) > 0) {}
	return 0;
}

#ifndef PS5WL_BOOT_RECIPE_TEST
/* The PS5 libc is FreeBSD/jemalloc (not glibc: mallinfo2 does not exist).
 * Sample the equivalent allocator totals and only our own VM map on the
 * diagnostics worker, never from the Wayland loop or a GPU worker. VM map
 * spans are virtual; resident pages and RSS are distinct measurements. */
#define HOST_MEMORY_MAP_MAX (32u * 1024u * 1024u)
#define HOST_MEMORY_REGIONS_MAX 12288u
struct host_memory_region {
	uint64_t start, span, resident;
	int type;
};
static struct host_memory_region host_memory_previous[HOST_MEMORY_REGIONS_MAX];
static struct host_memory_region host_memory_current[HOST_MEMORY_REGIONS_MAX];
static size_t host_memory_previous_count;
static uint64_t host_memory_last_ns, host_rss_last_ns, host_rss_error_last_ns;

static int host_memory_compare_region(const void *left, const void *right) {
	const struct host_memory_region *a = left, *b = right;
	return (a->start > b->start) - (a->start < b->start);
}

static unsigned host_memory_kind(const struct kinfo_vmentry *entry, size_t size) {
	if (entry->kve_type == KVME_TYPE_PHYS || entry->kve_type == KVME_TYPE_DEVICE ||
			entry->kve_type == KVME_TYPE_MGTDEVICE)
		return 2; /* direct/device */
	if (entry->kve_type == KVME_TYPE_VNODE)
		return 3; /* file */
	if (entry->kve_type == KVME_TYPE_DEFAULT || entry->kve_type == KVME_TYPE_SWAP) {
		const size_t path_at = offsetof(struct kinfo_vmentry, kve_path);
		const size_t path_size = size > path_at ?
				(size - path_at < sizeof(entry->kve_path) ?
				 size - path_at : sizeof(entry->kve_path)) : 0;
		if (path_size &&
				memchr(entry->kve_path, '\0', path_size) != NULL &&
				(strstr(entry->kve_path, "shm") != NULL ||
				 strstr(entry->kve_path, "SHM") != NULL))
			return 1; /* path-identified SHM */
		return 0; /* default/swap: anonymous OR unlabelled SHM */
	}
	return 4; /* other */
}

/* The process's own kinfo_proc, read into a buffer sized by the KERNEL's record (the console's struct kinfo_proc is 1096 bytes, the SDK's header
 * says 1088: a buffer of sizeof(struct kinfo_proc) made this sysctl fail with ENOMEM and hid ki_numthreads).  Copies the SDK-sized prefix into
 * *out; *size is the length the kernel returned. 0 or an errno. */
static int host_kinfo_proc(pid_t pid, struct kinfo_proc *out, size_t *size) {
	static char buffer[4096];
	int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
	size_t length = sizeof(buffer);
	errno = 0;
	if (sysctl(mib, 4, buffer, &length, NULL, 0)) {
		*size = length;
		return errno ? errno : EIO;
	}
	*size = length;
	memcpy(out, buffer, length < sizeof(*out) ? length : sizeof(*out));
	return 0;
}

/* The process's own open descriptors by type (kern.proc.filedesc = an array of struct kinfo_file) on the diagnostics worker: a descriptor leak shows as a
 * growing total, or as a growing count under one vnode path.  Line formats: fd_census.h.  The core and gpud threads live in this process, so one table covers all. */
#define HOST_FDS_MAP_MAX (64u * 1024u * 1024u)
_Static_assert(KF_TYPE_VNODE == FD_KF_VNODE && KF_TYPE_SOCKET == FD_KF_SOCKET && KF_TYPE_PIPE == FD_KF_PIPE &&
		KF_TYPE_FIFO == FD_KF_FIFO && KF_TYPE_KQUEUE == FD_KF_KQUEUE && KF_TYPE_SHM == FD_KF_SHM,
		"fd_census.h KF_TYPE values differ from the SDK's sys/user.h");
_Static_assert(offsetof(struct kinfo_file, kf_structsize) == 0, "kf_structsize must lead the kinfo_file record");
/* Verified against Sony's 10.60 kernel (kernel_1060.bin): the kern.proc.filedesc handler (raw 0x74b940 -> 0x74aa50 with flags 1) fills a 0x570-byte record: kf_type at +4,
 * kf_fd at +8, kf_path at +0x170, and kf_structsize = ((strlen(path) & ~7) + 0x178) per record (0x570 when no path).  The parser steps by kf_structsize. */
_Static_assert(offsetof(struct kinfo_file, kf_type) == 4 && offsetof(struct kinfo_file, kf_fd) == 8 && offsetof(struct kinfo_file, kf_path) == 0x170 &&
		sizeof(struct kinfo_file) == 0x570, "the SDK's kinfo_file differs from the layout verified in Sony's kernel");

/* D1: kern.proc.filedesc is not readable on the console (own-fds status=ENOENT in 164 of 164 samples). The fallback sweeps the descriptor table with
 * fstat (fd_census.c): the same summary and top lines, bucketed by device/inode instead of path, plus the sockets by listener path. The sweep covers
 * 0 .. min(RLIMIT_NOFILE, 2 x the highest descriptor seen last time + 256). */
static _Atomic unsigned host_fd_sweep_highest;
static void host_fd_census_sweep(void) {
	char line[512];
	struct rlimit nofile;
	const long long soft = getrlimit(RLIMIT_NOFILE, &nofile) != 0 ? -2 :
			nofile.rlim_cur == RLIM_INFINITY ? -1 : (long long)nofile.rlim_cur;
	const unsigned limit = fd_census_sweep_limit(soft, atomic_load_explicit(&host_fd_sweep_highest, memory_order_relaxed));
	struct fd_census census;
	unsigned highest = 0;
	const int rc = fd_census_sweep(&census, limit, &highest);
	if (rc != 0) {
		fd_census_format_failure(line, sizeof(line), "host-memory: sweep", rc, limit);
		wlr_log(WLR_INFO, "%s", line);
		return;
	}
	atomic_store_explicit(&host_fd_sweep_highest, highest, memory_order_relaxed);
	fd_census_format_summary(line, sizeof(line), "host-memory:", &census, soft);
	wlr_log(WLR_INFO, "%s", line);
	fd_census_format_sweep(line, sizeof(line), "host-memory:", limit, highest, &census);
	wlr_log(WLR_INFO, "%s", line);
	for (unsigned rank = 0; rank < census.top_n; rank++) {
		fd_census_format_top(line, sizeof(line), "host-memory:", &census, rank);
		wlr_log(WLR_INFO, "%s", line);
	}
	for (unsigned rank = 0; rank < census.sock_top_n; rank++) {
		fd_census_format_sock_top(line, sizeof(line), "host-memory:", &census, rank);
		wlr_log(WLR_INFO, "%s", line);
	}
}

static void host_fd_census_sample(void) {
	static const struct fd_census_layout layout = {
		.type_off = offsetof(struct kinfo_file, kf_type),
		.fd_off = offsetof(struct kinfo_file, kf_fd),
		.path_off = offsetof(struct kinfo_file, kf_path),
		.path_max = sizeof(((struct kinfo_file *)0)->kf_path),
	};
	char line[512];
	int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_FILEDESC, getpid()};
	size_t size = 0;
	int rc = sysctl(mib, 4, NULL, &size, NULL, 0);
	if (rc != 0 || size == 0 || size > HOST_FDS_MAP_MAX / 2) {
		fd_census_format_failure(line, sizeof(line), "host-memory:", rc ? errno : E2BIG, size);
		wlr_log(WLR_INFO, "%s", line);
		host_fd_census_sweep();
		return;
	}
	size += size / 2;   /* descriptors opened between the two calls */
	char *records = malloc(size);
	if (!records) {
		fd_census_format_failure(line, sizeof(line), "host-memory:", ENOMEM, size);
		wlr_log(WLR_INFO, "%s", line);
		host_fd_census_sweep();
		return;
	}
	size_t required = size;
	struct fd_census census;
	rc = sysctl(mib, 4, records, &size, NULL, 0) != 0 ? errno : fd_census_parse(records, size, &layout, &census);
	free(records);
	if (rc != 0) {
		fd_census_format_failure(line, sizeof(line), "host-memory:", rc, required);
		wlr_log(WLR_INFO, "%s", line);
		host_fd_census_sweep();
		return;
	}
	struct rlimit nofile;
	const long long soft = getrlimit(RLIMIT_NOFILE, &nofile) != 0 ? -2 :
			nofile.rlim_cur == RLIM_INFINITY ? -1 : (long long)nofile.rlim_cur;
	fd_census_format_summary(line, sizeof(line), "host-memory:", &census, soft);
	wlr_log(WLR_INFO, "%s", line);
	for (unsigned rank = 0; rank < census.top_n; rank++) {
		fd_census_format_top(line, sizeof(line), "host-memory:", &census, rank);
		wlr_log(WLR_INFO, "%s", line);
	}
}

/* The allocator line and the direct-memory pool line: cheap, so a deep capture takes them too. D4: mallctl answered ENOSYS (78) in every sample, so
 * the allocator totals now come from Sony libc's malloc_stats_fast when mallctl is absent. */
static void host_memory_basic(void) {
	uint64_t epoch = 1, allocated = 0, active = 0, resident = 0, mapped = 0;
	size_t length = sizeof(epoch);
	int malloc_rc = mallctl ? mallctl("epoch", &epoch, &length, &epoch, sizeof(epoch)) : ENOSYS;
	if (!malloc_rc) {
		length = sizeof(allocated);
		malloc_rc = mallctl("stats.allocated", &allocated, &length, NULL, 0);
	}
	if (!malloc_rc) {
		length = sizeof(active);
		malloc_rc = mallctl("stats.active", &active, &length, NULL, 0);
	}
	if (!malloc_rc) {
		length = sizeof(resident);
		malloc_rc = mallctl("stats.resident", &resident, &length, NULL, 0);
	}
	if (!malloc_rc) {
		length = sizeof(mapped);
		malloc_rc = mallctl("stats.mapped", &mapped, &length, NULL, 0);
	}
	wlr_log(WLR_INFO, "host-memory: allocator=mallctl_optional mallctl_rc=%d allocated=%llu active=%llu resident=%llu mapped=%llu",
			malloc_rc, (unsigned long long)allocated, (unsigned long long)active,
			(unsigned long long)resident, (unsigned long long)mapped);
	if (malloc_rc != 0) {
		struct ps5wl_libc_malloc_managed_size heap = { .size = sizeof(heap), .version = 1 };
		const int heap_rc = malloc_stats_fast ? malloc_stats_fast(&heap) : ENOSYS;
		wlr_log(WLR_INFO, "host-memory: allocator=malloc_stats_fast rc=%d inuse=%zu inuse_max=%zu system=%zu system_max=%zu",
				heap_rc, heap.current_inuse, heap.max_inuse, heap.current_system, heap.max_system);
	}
	const int64_t pool = sceKernelGetDirectMemorySize();
	int64_t physical = -1;
	size_t largest = 0;
	int direct_rc = pool > 0 ?
			sceKernelAvailableDirectMemorySize(0, pool, 16384, &physical, &largest) : EINVAL;
	wlr_log(WLR_INFO, "host-memory: direct_pool_bytes=%lld direct_largest_free=%zu direct_largest_start=0x%llx direct_query_rc=0x%x",
			(long long)pool, largest,
			(unsigned long long)physical, direct_rc);
}

static void host_memory_sample(void) {
	host_memory_basic();
	if (ps5wl_gpud_log_venus_backing)
		ps5wl_gpud_log_venus_backing();
	{
		static uint64_t (*total_free)(int *);
		static bool resolved;
		if (!resolved) {
			total_free = (uint64_t (*)(int *))dlsym(RTLD_DEFAULT, "ps5wl_radv_direct_free_total");
			resolved = true;
		}
		if (total_free) {
			/* The scan walks Sony's direct map inside Mesa (complete=0: it stopped early, so bytes is a partial size); its duration is logged so a slow walk shows. */
			struct timespec t0, t1;
			clock_gettime(CLOCK_MONOTONIC, &t0);
			int complete = 0;
			const uint64_t bytes = total_free(&complete);
			clock_gettime(CLOCK_MONOTONIC, &t1);
			wlr_log(WLR_INFO, "host-memory: direct_free_sample_bytes=%llu direct_free_sample_complete=%d direct_free_sample_partial=%d direct_free_sample_us=%lld",
					(unsigned long long)bytes, complete, !complete,
					(long long)((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000));
		}
	}
	{
		/* Which RADV device (compositor, gpud Zink for guest GL, Venus) holds the direct memory: Mesa 0030, found by dlsym. */
		static int (*by_device)(char *, size_t);
		static bool resolved;
		if (!resolved) {
			by_device = (int (*)(char *, size_t))dlsym(RTLD_DEFAULT, "ps5wl_radv_memory_by_device");
			resolved = true;
		}
		if (by_device) {
			char line[4096];
			const int devices = by_device(line, sizeof(line));
			wlr_log(WLR_INFO, "host-memory: radv devices=%d %s", devices, line);
		} else {
			wlr_log(WLR_INFO, "host-memory: radv devices=unavailable (no ps5wl_radv_memory_by_device)");
		}
	}
	/* A low-rate own-PID sample on the diagnostics worker distinguishes
	 * failed Venus ring-thread creation from a stalled, existing worker. */
	const pid_t pid = getpid();
	struct kinfo_proc proc = {0};
	size_t proc_size = 0;
	int proc_rc = host_kinfo_proc(pid, &proc, &proc_size);
	const size_t thread_min_size = offsetof(struct kinfo_proc, ki_numthreads) +
			sizeof(proc.ki_numthreads);
	bool thread_valid = proc_rc == 0 && proc_size >= thread_min_size &&
			proc.ki_structsize >= (int)thread_min_size &&
			proc.ki_pid == pid && proc.ki_numthreads >= 0;
	wlr_log(WLR_INFO, "host-memory: own-threads status=%d pid=%d live=%d returned=%zu",
			thread_valid ? 0 : proc_rc ? proc_rc : EPROTO, pid,
			thread_valid ? proc.ki_numthreads : -1, proc_size);
	host_fd_census_sample();

	int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, getpid()};
	size_t size = 0;
	int map_rc = sysctl(mib, 4, NULL, &size, NULL, 0);
	if (map_rc != 0 || size == 0 || size > HOST_MEMORY_MAP_MAX / 2) {
		int error = map_rc ? errno : E2BIG;
		wlr_log(WLR_INFO, "host-memory: own-vmmap status=%d required=%zu cap=%u",
				error, size, HOST_MEMORY_MAP_MAX);
		return;
	}
	size += size / 2;
	char *entries = malloc(size);
	if (!entries) {
		wlr_log(WLR_INFO, "host-memory: own-vmmap status=%d required=%zu", ENOMEM, size);
		return;
	}
	if (sysctl(mib, 4, entries, &size, NULL, 0) != 0) {
		int error = errno;
		free(entries);
		wlr_log(WLR_INFO, "host-memory: own-vmmap status=%d required=%zu", error, size);
		return;
	}
	static const char *const kinds[] = {"default_anon_or_shm", "identified_shm",
			"direct", "file", "other"};
	uint64_t virtual_bytes[5] = {0}, resident_bytes[5] = {0};
	/* default anonymous regions by size and protection: names what the region-count growth is (a thread stack is one
	 * stack-sized region plus a guard; an allocator chunk is a fixed size; a Vulkan/GL arena is large) */
	enum { SPAN_BUCKETS = 8 };
	static const char *const span_names[SPAN_BUCKETS] = {"<=16K", "<=64K", "<=256K", "<=1M", "<2M", "=2M", "<=8M", ">8M"};
	uint64_t span_count[SPAN_BUCKETS] = {0}, span_resident[SPAN_BUCKETS] = {0}, no_access_regions = 0, no_access_bytes = 0;
	struct {
		uint64_t start, span, delta;
		unsigned kind;
	} top[3] = {{0}};
	const size_t page_size = (size_t)getpagesize();
	size_t offset = 0, count = 0;
	while (offset < size) {
		const size_t minimum = offsetof(struct kinfo_vmentry, kve_path);
		if (size - offset < minimum) break;
		const struct kinfo_vmentry *entry = (const void *)(entries + offset);
		if (entry->kve_structsize < (int)minimum ||
				(size_t)entry->kve_structsize > size - offset ||
				entry->kve_end < entry->kve_start ||
				count >= HOST_MEMORY_REGIONS_MAX)
			break;
		unsigned kind = host_memory_kind(entry, (size_t)entry->kve_structsize);
		uint64_t span = entry->kve_end - entry->kve_start;
		uint64_t pages = entry->kve_resident > 0 ? (uint64_t)entry->kve_resident : 0;
		if (virtual_bytes[kind] > UINT64_MAX - span ||
				pages > UINT64_MAX / page_size ||
				resident_bytes[kind] > UINT64_MAX - pages * page_size)
			break;
		uint64_t bytes = pages * page_size;
		virtual_bytes[kind] += span;
		resident_bytes[kind] += bytes;
		if (kind == 0) {
			unsigned b = span <= (16u << 10) ? 0 : span <= (64u << 10) ? 1 : span <= (256u << 10) ? 2 :
				span <= (1u << 20) ? 3 : span < (2u << 20) ? 4 : span == (2u << 20) ? 5 :
				span <= (8u << 20) ? 6 : 7;
			span_count[b]++;
			span_resident[b] += bytes;
			if (entry->kve_protection == 0) {
				no_access_regions++;
				no_access_bytes += span;
			}
		}
		struct host_memory_region next = {entry->kve_start, span, bytes, entry->kve_type};
		const struct host_memory_region *old = bsearch(&next, host_memory_previous,
				host_memory_previous_count, sizeof(host_memory_previous[0]),
				host_memory_compare_region);
		uint64_t delta = bytes;
		if (old && old->type == entry->kve_type && bytes >= old->resident)
			delta -= old->resident;
		else if (old && old->type == entry->kve_type)
			delta = 0;
		if (host_memory_previous_count && delta > top[2].delta) {
			unsigned rank = delta > top[0].delta ? 0 : delta > top[1].delta ? 1 : 2;
			for (unsigned i = 2; i > rank; --i) top[i] = top[i - 1];
			top[rank].start = next.start;
			top[rank].span = span;
			top[rank].delta = delta;
			top[rank].kind = kind;
		}
		host_memory_current[count++] = next;
		offset += entry->kve_structsize;
	}
	free(entries);
	if (offset != size) {
		host_memory_previous_count = 0;
		wlr_log(WLR_INFO, "host-memory: own-vmmap status=%d regions=%zu offset=%zu size=%zu",
				count == HOST_MEMORY_REGIONS_MAX ? E2BIG : EPROTO, count, offset, size);
		return;
	}
	memcpy(host_memory_previous, host_memory_current, count * sizeof(host_memory_previous[0]));
	host_memory_previous_count = count;
	qsort(host_memory_previous, count, sizeof(host_memory_previous[0]),
			host_memory_compare_region);
	{
		char line[400];
		size_t at = 0;
		for (unsigned i = 0; i < SPAN_BUCKETS && at < sizeof(line); i++)
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %s:%llu/%lluMiB", span_names[i],
				(unsigned long long)span_count[i], (unsigned long long)(span_resident[i] >> 20));
		wlr_log(WLR_INFO, "host-memory: own-vmmap anon-spans (regions/resident)%s no_access=%llu/%lluKiB",
			line, (unsigned long long)no_access_regions, (unsigned long long)(no_access_bytes >> 10));
	}
#if PS5WL_ALLOC_CENSUS
	{   /* Sony libc heap totals: inuse close to system = live blocks (someone holds them); system >> inuse = freed memory the allocator keeps. */
		struct ps5wl_libc_malloc_managed_size heap = { .size = sizeof(heap), .version = 1 };
		const int heap_rc = malloc_stats_fast ? malloc_stats_fast(&heap) : ENOSYS;
		wlr_log(WLR_INFO, "census: libc-heap rc=%d system=%zu system_max=%zu inuse=%zu inuse_max=%zu", heap_rc, heap.current_system,
				heap.max_system, heap.current_inuse, heap.max_inuse);
	}
#endif
	ps5wl_alloc_site_report();   /* the loaded modules, the process heap and, with the census, its allocations by call site */
	wlr_log(WLR_INFO, "host-memory: own-vmmap status=0 regions=%zu page_size=%zu default_virtual=%llu default_resident=%llu shm_virtual=%llu shm_resident=%llu direct_virtual=%llu direct_resident=%llu file_virtual=%llu file_resident=%llu other_virtual=%llu other_resident=%llu",
			count, page_size,
			(unsigned long long)virtual_bytes[0], (unsigned long long)resident_bytes[0],
			(unsigned long long)virtual_bytes[1], (unsigned long long)resident_bytes[1],
			(unsigned long long)virtual_bytes[2], (unsigned long long)resident_bytes[2],
			(unsigned long long)virtual_bytes[3], (unsigned long long)resident_bytes[3],
			(unsigned long long)virtual_bytes[4], (unsigned long long)resident_bytes[4]);
	for (unsigned i = 0; i < 3 && top[i].delta; ++i)
		wlr_log(WLR_INFO, "host-memory: own-vmmap growth rank=%u start=0x%llx end=0x%llx kind=%s resident_delta=%llu virtual_span=%llu",
				i + 1, (unsigned long long)top[i].start,
				(unsigned long long)(top[i].start + top[i].span), kinds[top[i].kind],
				(unsigned long long)top[i].delta, (unsigned long long)top[i].span);
}
#endif

static void host_memory_tick(void) {
#ifndef PS5WL_BOOT_RECIPE_TEST
	struct timespec now = {0};
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;
	const uint64_t ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
	/* The compositor's ru_maxrss is a high-water mark. Only after it reaches
	 * the pressure threshold do we query current RSS for this PID; both the
	 * syscall and logging run on this worker, never the Wayland event loop. */
	if (!host_rss_last_ns || ns - host_rss_last_ns >= 1000000000ull) {
		host_rss_last_ns = ns;
		struct rusage peak = {0};
		if (getrusage(RUSAGE_SELF, &peak) == 0 &&
				peak.ru_maxrss >= 1536L * 1024L) {
			const pid_t pid = getpid();
			struct kinfo_proc proc = {0};
			size_t size = 0;
			const int rc = host_kinfo_proc(pid, &proc, &size);
			const size_t min_size = offsetof(struct kinfo_proc, ki_rssize) +
					sizeof(proc.ki_rssize);
			if (rc == 0 && size >= min_size && proc.ki_structsize >= (int)min_size &&
					proc.ki_pid == pid && proc.ki_rssize >= 0) {
				const uint64_t current_kb = (uint64_t)proc.ki_rssize *
						(uint64_t)getpagesize() / 1024u;
				if (current_kb >= 1536u * 1024u)
					wlr_log(WLR_INFO, "host-memory: own-rss pid=%d current_kb=%llu peak_kb=%lld pages=%lld source=kern.proc.pid",
							pid, (unsigned long long)current_kb,
							(long long)peak.ru_maxrss, (long long)proc.ki_rssize);
			} else if (!host_rss_error_last_ns ||
					ns - host_rss_error_last_ns >= 15000000000ull) {
				host_rss_error_last_ns = ns;
				wlr_log(WLR_INFO, "host-memory: own-rss status=%d pid=%d returned=%zu structsize=%d observed_pid=%d",
						rc ? errno : EPROTO, pid, size,
						proc.ki_structsize, proc.ki_pid);
			}
		}
	}
	if (host_memory_last_ns && ns - host_memory_last_ns < 15000000000ull)
		return;
	host_memory_last_ns = ns;
	host_memory_sample();
#endif
}

static bool ledger_window_expired(struct timespec now, struct timespec started) {
	return now.tv_sec - started.tv_sec > 4 ||
		(now.tv_sec - started.tv_sec == 4 && now.tv_nsec >= started.tv_nsec);
}

/* BOOT arms this before entering the recipe, so a ledger printed inside
 * LKL_CTL_BOOT is followed even if the recipe's BRIDGE ADD or clock-origin
 * snapshot delays the session completion callback. */
static void guest_ledger_follow(void) {
	unsigned ledger_match = 0;
	for (;;) {
		if (guest_log_ring_drain(&ledger_match))
			return;
		pthread_mutex_lock(&guest_diag.mutex);
		if (guest_diag.stop || guest_diag.ledger_cancelled) {
			pthread_mutex_unlock(&guest_diag.mutex);
			return;
		}
		struct timespec now, wake;
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
				clock_gettime(CLOCK_REALTIME, &wake) != 0) {
			int saved = errno;
			pthread_mutex_unlock(&guest_diag.mutex);
			wlr_log(WLR_ERROR, "guest-console: ledger clock unavailable errno=%d", saved);
			return;
		}
		if (guest_diag.ledger_returned &&
				ledger_window_expired(now, guest_diag.ledger_started)) {
			pthread_mutex_unlock(&guest_diag.mutex);
			return;
		}
		wake.tv_nsec += 50000000;
		if (wake.tv_nsec >= 1000000000) {
			wake.tv_sec++;
			wake.tv_nsec -= 1000000000;
		}
		/* BOOT completion signals this condition: read at its return
		 * rather than waiting for the next 50 ms interval. */
		pthread_cond_timedwait(&guest_diag.ready, &guest_diag.mutex, &wake);
		pthread_mutex_unlock(&guest_diag.mutex);
	}
}

void ps5wl_session_poll_core_state(void);
static void *guest_diag_run(void *data) {
	(void)data;
#ifndef PS5WL_BOOT_RECIPE_TEST
	/* Establish own-PID VMMAP baseline on this worker before guest BOOT.
	 * If this first map fails, pre-baseline tracked allocations remain
	 * bounded and the next diagnostics tick may establish the baseline. */
	host_memory_tick();
#endif
	pthread_mutex_lock(&guest_diag.mutex);
	guest_diag.initial_sample_complete = true;
	pthread_cond_broadcast(&guest_diag.ready);
	pthread_mutex_unlock(&guest_diag.mutex);
	for (;;) {
		pthread_mutex_lock(&guest_diag.mutex);
		while (!guest_diag.pending && !guest_diag.ledger_pending && !guest_diag.stop)
			pthread_cond_wait(&guest_diag.ready, &guest_diag.mutex);
		if (guest_diag.stop) {
			pthread_mutex_unlock(&guest_diag.mutex);
			break;
		}
		bool ledger = guest_diag.ledger_pending;
		guest_diag.ledger_pending = false;
		if (!ledger)
			guest_diag.pending = false;
		guest_diag.busy = true;
		unsigned end_snapshot = ledger ? 0 : guest_diag.end_snapshot;
		if (!ledger)
			guest_diag.end_snapshot = 0;
		pthread_mutex_unlock(&guest_diag.mutex);

		if (ledger)
			guest_ledger_follow();
		else {
			if (atomic_exchange_explicit(&guest_script_stop_pending, false, memory_order_acq_rel))
				script_close();
			if (end_snapshot)
				session_end_snapshot("session-end-before-power");
			else
				ps5wl_session_log_poll();
			ps5wl_session_poll_core_state();
			host_memory_tick();
		}
		pthread_mutex_lock(&guest_diag.mutex);
		guest_diag.busy = false;
		pthread_cond_broadcast(&guest_diag.idle);
		pthread_mutex_unlock(&guest_diag.mutex);
		const char completed = 1;
		/* The main-loop socket is nonblocking; a slow reader cannot delay
		 * this worker or pile up more than one outstanding guest poll. */
		(void)send(guest_diag.completed_fds[1], &completed, 1, 0);
	}
	/* HALT has returned and the core is still attached. Preserve its final
	 * printk without starting guest processes after HALT. */
	if (ps5wl_session_log_ready())
		(void)guest_log_ring_drain(NULL);
	return NULL;
}

int ps5wl_session_diag_start(struct wl_event_loop *loop) {
	if (guest_diag.running || guest_diag.completed_source)
		return -EALREADY;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, guest_diag.completed_fds))
		return -errno;
	for (unsigned i = 0; i < 2; ++i) {
		int flags = fcntl(guest_diag.completed_fds[i], F_GETFL, 0);
		if (flags < 0 || fcntl(guest_diag.completed_fds[i], F_SETFL, flags | O_NONBLOCK) < 0)
			goto fail;
	}
	guest_diag.completed_source = wl_event_loop_add_fd(loop, guest_diag.completed_fds[0],
			WL_EVENT_READABLE, guest_diag_completed, NULL);
	if (!guest_diag.completed_source)
		goto fail;
	guest_diag.pending = guest_diag.busy = guest_diag.stop = false;
	guest_diag.ledger_pending = false;
	guest_diag.ledger_returned = guest_diag.ledger_cancelled = false;
	guest_diag.end_snapshot = 0;
	guest_diag.dropped = 0;
	guest_diag.initial_sample_complete = false;
	int rc = pthread_create(&guest_diag.thread, NULL, guest_diag_run, NULL);
	if (rc) {
		errno = rc;
		goto fail;
	}
#if PS5WL_PF
	atomic_store_explicit(&core_pf_stop, false, memory_order_release);
	rc = pthread_create(&core_pf_thread, NULL, core_pf_follow, NULL);
	if (rc) {
		pthread_mutex_lock(&guest_diag.mutex);
		guest_diag.stop = true;
		pthread_cond_signal(&guest_diag.ready);
		pthread_mutex_unlock(&guest_diag.mutex);
		pthread_join(guest_diag.thread, NULL);
		errno = rc;
		goto fail;
	}
#endif
	guest_diag.running = true;
	pthread_mutex_lock(&guest_diag.mutex);
	while (!guest_diag.initial_sample_complete)
		pthread_cond_wait(&guest_diag.ready, &guest_diag.mutex);
	pthread_mutex_unlock(&guest_diag.mutex);
	wlr_log(WLR_INFO, "guest-console: asynchronous diagnostics worker ready queue_depth=1");
	return 0;
fail:;
	int saved = errno;
	if (guest_diag.completed_source) {
		wl_event_source_remove(guest_diag.completed_source);
		guest_diag.completed_source = NULL;
	}
	for (unsigned i = 0; i < 2; ++i) {
		if (guest_diag.completed_fds[i] >= 0) close(guest_diag.completed_fds[i]);
		guest_diag.completed_fds[i] = -1;
	}
	return -saved;
}

/* One last ring drain on the diagnostics worker after the event loop ended and before HALT, so the core's own final
 * lines (core: dead ...) reach the log even when HALT then fails.  Bounded by one timed condition wait: the worker owns
 * the ring cursor, so this thread only asks and waits for the worker's completion broadcast. */
void ps5wl_session_final_log_drain(void) {
	if (!ps5wl_session_log_ready())
		return;
	pthread_mutex_lock(&guest_diag.mutex);
	if (!guest_diag.running || guest_diag.stop) {
		pthread_mutex_unlock(&guest_diag.mutex);
		wlr_log(WLR_INFO, "final-drain: diagnostics worker not running; no final ring drain");
		return;
	}
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 3;
	guest_diag.pending = true;
	pthread_cond_signal(&guest_diag.ready);
	/* wait for the tick we requested (and any one already running) to finish */
	int rc = 0;
	while ((guest_diag.pending || guest_diag.busy) && rc == 0)
		rc = pthread_cond_timedwait(&guest_diag.idle, &guest_diag.mutex, &deadline);
	pthread_mutex_unlock(&guest_diag.mutex);
	wlr_log(WLR_INFO, "final-drain: guest ring drained before HALT rc=%d", rc);
}

/* LKL_CTL_STATE once per second (the guest_log tick): every change of state, dead_reason, boot generation or flags is
 * logged with the previous values, so the first moment the core leaves RUNNING is named by itself. */
void ps5wl_session_poll_core_state(void) {
	static pthread_mutex_t core_state_lock = PTHREAD_MUTEX_INITIALIZER; /* the diagnostics worker and a HALT drain both poll */
	static bool have_last;
	static struct lkl_ctl_state_args last;
	static int last_rc = 1;
	struct lkl_ctl_state_args args;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	pthread_mutex_lock(&core_state_lock);
#ifdef LKL_STATE_GUEST_CLOCK
	/* The guest clock's origin on our CLOCK_MONOTONIC, measured again every tick: it drifts (guest_clock.h). */
	struct timespec before, after;
	clock_gettime(CLOCK_MONOTONIC, &before);
	int rc = ps5wl_core_ctl(LKL_CTL_STATE, &args);
	clock_gettime(CLOCK_MONOTONIC, &after);
	if (rc >= 0)
		ps5_guest_clock_sync((uint64_t)before.tv_sec * 1000000000ull + (uint64_t)before.tv_nsec, args.guest_monotonic_ns,
				(uint64_t)after.tv_sec * 1000000000ull + (uint64_t)after.tv_nsec);
#else
	int rc = ps5wl_core_ctl(LKL_CTL_STATE, &args);
#endif
	if (rc < 0) {
		if (rc != last_rc)
			wlr_log(WLR_ERROR, "core-state: LKL_CTL_STATE rc=%d", rc);
		last_rc = rc;
		pthread_mutex_unlock(&core_state_lock);
		return;
	}
	last_rc = rc;
	if (!have_last || args.state != last.state || args.dead_reason != last.dead_reason ||
			args.boot_generation != last.boot_generation || args.flags != last.flags) {
		wlr_log(WLR_INFO, "core-state: state=%u dead_reason=%u boot_generation=%llu flags=0x%x (was state=%u dead_reason=%u boot_generation=%llu flags=0x%x)",
			args.state, args.dead_reason, (unsigned long long)args.boot_generation, args.flags,
			have_last ? last.state : 0, have_last ? last.dead_reason : 0,
			have_last ? (unsigned long long)last.boot_generation : 0ull, have_last ? last.flags : 0);
		last = args;
		have_last = true;
	}
	pthread_mutex_unlock(&core_state_lock);
}

/* HALT is being refused: nothing else reads the core's log ring (the diagnostics worker only runs on main-loop timer
 * requests, which are gone during teardown). Drain it and poll the core state, without any guest snapshot, so the
 * core's own teardown-refusal lines reach the log. Safe from any thread: the ring drain and the state poll serialize. */
void ps5wl_session_halt_drain(void) {
	if (!ps5wl_session_log_ready())
		return;
	(void)guest_log_ring_drain(NULL);
	ps5wl_session_poll_core_state();
}

/* Diagnostic ticks that were not queued: the worker was busy or stopped (guest_diag.dropped) or the queue lock was contended (this counter). The
 * frontend beacon reads their sum without a lock: a worker that stops consuming ticks shows as diag_skipped climbing. */
static _Atomic unsigned diag_contended;
unsigned ps5wl_session_diag_skipped(void) {
	return __atomic_load_n(&guest_diag.dropped, __ATOMIC_RELAXED) + atomic_load_explicit(&diag_contended, memory_order_relaxed);
}

void ps5wl_session_diag_request(void) {
	/* A contended producer drops this tick rather than waiting on a
	 * diagnostics mutex in the compositor's event loop. */
	if (pthread_mutex_trylock(&guest_diag.mutex) != 0) {
		atomic_fetch_add_explicit(&diag_contended, 1, memory_order_relaxed);
		return;
	}
	if (guest_diag.running && !guest_diag.stop && !guest_diag.busy &&
			!guest_diag.pending && ps5wl_session_log_ready()) {
		guest_diag.pending = true;
		pthread_cond_signal(&guest_diag.ready);
	} else {
		guest_diag.dropped++;
	}
	pthread_mutex_unlock(&guest_diag.mutex);
}

static void guest_diag_end_snapshot(void) {
	if (pthread_mutex_trylock(&guest_diag.mutex) != 0) {
		wlr_log(WLR_INFO, "guest-process: end snapshot skipped (diagnostics queue contended)");
		return;
	}
	if (!guest_diag.running) {
		pthread_mutex_unlock(&guest_diag.mutex);
		/* Host fake: direct session tests intentionally have no worker. */
		session_end_snapshot("session-end-before-power");
		return;
	}
	if (!guest_diag.stop && !guest_diag.busy && !guest_diag.pending && !guest_diag.end_snapshot) {
		guest_diag.end_snapshot = 1;
		guest_diag.pending = true;
		pthread_cond_signal(&guest_diag.ready);
	} else {
		wlr_log(WLR_INFO, "guest-process: end snapshot skipped (diagnostics worker busy)");
	}
	pthread_mutex_unlock(&guest_diag.mutex);
}

int ps5wl_session_diag_stop(void) {
	pthread_mutex_lock(&guest_diag.mutex);
	if (!guest_diag.running) {
		pthread_mutex_unlock(&guest_diag.mutex);
		return 0;
	}
	guest_diag.stop = true;
	guest_diag.pending = false;
	guest_diag.ledger_pending = false;
	pthread_cond_signal(&guest_diag.ready);
	pthread_mutex_unlock(&guest_diag.mutex);
	int rc = pthread_join(guest_diag.thread, NULL);
	if (rc) return -rc; /* do not DETACH while guest diagnostics still run */
#if PS5WL_PF
	atomic_store_explicit(&core_pf_stop, true, memory_order_release);
	rc = pthread_join(core_pf_thread, NULL);
	if (rc) return -rc;
#endif
	pthread_mutex_lock(&guest_diag.mutex);
	guest_diag.running = false;
	wlr_log(WLR_INFO, "guest-console: diagnostics worker stopped skipped_ticks=%u",
			guest_diag.dropped);
	pthread_mutex_unlock(&guest_diag.mutex);
	return 0;
}

void ps5wl_session_diag_cleanup(void) {
	/* Session-thread-only (the loop its fd source is on): remove it after the session worker has
	 * stopped the diagnostic thread, or on a pre-attach failure. */
	if (ps5wl_session_diag_stop())
		return;
	if (guest_diag.completed_source) {
		wl_event_source_remove(guest_diag.completed_source);
		guest_diag.completed_source = NULL;
	}
	for (unsigned i = 0; i < 2; ++i) {
		if (guest_diag.completed_fds[i] >= 0) close(guest_diag.completed_fds[i]);
		guest_diag.completed_fds[i] = -1;
	}
}
static int ps5_attach(void *ctx) {
	uint64_t rdx = 0;
	unsigned char carry = 0;
	uint64_t rax;
	int rc;

	ps5wl_donated_mib = ps5wl_boot_mib = 0;
	ps5wl_boot_errno = 0;
	ps5wl_boot_error[0] = '\0';
	(void)ctx;
	guest_log_cursor = 0;
	guest_log_polls = 0;
	ps5_clock_report();
	gpu_stats_polls = 0;
	net_probe_pid = 0;
	sampler_pid = 0;
#if PS5WL_PROFILE
	profile_polls = 0;
	trace_pid = 0;
	last_trace_ns = 0;
	profile_guest = getenv("PS5WL_PROFILE_GUEST") != NULL;
#endif
	xorg_exit_match = sigbus_match = login_match = 0;
	xorg_exit_seen = quartet_after_xorg = quartet_at_end = false;
	sigbus_seen = quartet_after_sigbus = login_seen = quartet_after_login = false;
	login_poll = 0;
	guest_output_active = 0;
	atomic_store_explicit(&core_log_ready, false, memory_order_release);
	atomic_store_explicit(&core_log_booted, false, memory_order_release);
	atomic_store_explicit(&guest_boot_setup_pending, false, memory_order_release);
	atomic_store_explicit(&guest_script_stop_pending, false, memory_order_release);
	wlr_log(WLR_INFO, "session: ml_attach begin pid=%d uid=%u", getpid(), (unsigned)getuid());
	rc = ml_attach();
	if (rc != 0) {
		wlr_log(WLR_ERROR, "session: ml_attach failed, step %d (nothing changed)", rc);
		return -EIO;
	}
	uint64_t fw_table = ml_fw_table_kernel();
	if (!fw_table) {
		wlr_log(WLR_ERROR, "session: the loader left no firmware table in the kernel");
		(void)ml_detach();
		return -EIO;
	}
	wlr_log(WLR_INFO, "session: ml_attach complete; binding core to pid=%d", getpid());
	rax = ml_dispatch(2 /* hello */, (uint64_t)KERNEL_ADDRESS_TEXT_BASE,
			STAGE_CONTROL | ((uint64_t)(STAGE_FLAG_ATTACH | STAGE_FLAG_BIND) << 20), fw_table,
			(uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
	if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) {
		wlr_log(WLR_ERROR, "session: core attach refused: rax=0x%llx rdx=0x%llx carry=%u",
				(unsigned long long)rax, (unsigned long long)rdx, carry);
		(void)ml_detach();      /* the core did not take the vector: the library's own attachment goes */
		return -EIO;
	}
#if PS5WL_PF
	/* Start at this attach, not at any previous run still in the ring.
	 * The cursor becomes visible to the PF worker with core_log_ready. */
	char tail[512];
	struct lkl_ctl_log_read_args log = {
		.size = sizeof(log), .buf = tail, .buf_len = sizeof(tail),
		.cursor = UINT64_MAX,
	};
	pthread_mutex_lock(&guest_log_ring_lock);
	int log_rc = ps5wl_core_ctl(LKL_CTL_LOG_READ, &log);
	core_pf_cursor = log_rc ? 0 : log.cursor;
	core_text_split = (struct core_log_split){0};
	pthread_mutex_unlock(&guest_log_ring_lock);
	if (log_rc)
		ps5log("pf transport: could not position core cursor rc=%d", log_rc);
#endif
	atomic_store_explicit(&core_log_ready, true, memory_order_release);
	wlr_log(WLR_INFO, "session: core attached; RAM donation is next");
	return 0;
}

#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
/*
 * RAM donation: small sessions use KLEAVES in the kernel's write-back 2 MiB
 * arena. A whole 1 GiB-aligned GiB extent uses DMAP: the core changes those
 * direct-map leaves from uncached to write-back only while the guest owns them,
 * restoring the original memory type before RAM_RETURN/release. BOOT RAM must
 * not exceed the donation; HALT precedes RAM_RETURN.
 * Console process-exit safety milestone F5 gates enabling donation in a shipping session.
 */
#ifndef PS5WL_DONATE_EXTENT_MIB
#define PS5WL_DONATE_EXTENT_MIB 16
#endif
#if PS5WL_DONATE_MIB >= 1024 && PS5WL_DONATE_EXTENT_MIB == 1024
#define PS5WL_DONATION_DMAP 1
#elif PS5WL_DONATE_MIB > 256
#define PS5WL_DONATION_WINDOWED 1
#endif

int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment, int64_t *physical_start, size_t *available);
int32_t sceKernelMunmap(void *address, size_t length);
/* Prefer the region proven usable after the Dec 8 low-range corruption.
 * Keep the old full-pool search as a capacity fallback, not as a second
 * allocation mixed into the preferred contiguous donor. */
#define PS5WL_DONOR_HIGH_START (4ll << 30)
static int64_t donation_search_start = PS5WL_DONOR_HIGH_START;
#if defined(PS5WL_DONATION_WINDOWED)
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
#define PS5WL_MAP_FIXED 0x10
#endif

static int sce_alloc(size_t len, size_t align, int64_t *phys) {
	return sceKernelAllocateDirectMemory(donation_search_start, sceKernelGetDirectMemorySize(),
			len, align, PS5WL_DMEM_TYPE_CPU, phys);
}
static int sce_map(void **va, size_t len, int64_t phys, size_t align) {
	return sceKernelMapDirectMemory(va, len, PS5WL_PROT_CPU_RW, 0, phys, align);
}
#if defined(PS5WL_DONATION_WINDOWED)
/* Only replace the exact VA just reserved by our own previous mapping.
 * RADV's PS5 backend uses this reserve/map pair for its replay windows. */
static int sce_reserve_window(void **va, size_t len, size_t align) {
	return sceKernelReserveVirtualRange(va, len, PS5WL_MAP_FIXED, align);
}
static int sce_map_fixed(void **va, size_t len, int64_t phys, size_t align) {
	return sceKernelMapDirectMemory(va, len, PS5WL_PROT_CPU_RW, PS5WL_MAP_FIXED, phys, align);
}
#endif
static int sce_unmap(void *va, size_t len) { return sceKernelMunmap(va, len); }
static int sce_release(int64_t phys, size_t len) { return sceKernelReleaseDirectMemory(phys, len); }
static void donate_log(const char *fmt, ...) {
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	wlr_log(WLR_INFO, "donate: %s", line);
}

static const struct ps5wl_dmem_ops donate_ops = {
	.alloc = sce_alloc, .map = sce_map, .unmap = sce_unmap, .release = sce_release,
	.ctl = ps5wl_core_ctl, .log = donate_log,
#if defined(PS5WL_DONATION_WINDOWED)
	.reserve = sce_reserve_window, .map_fixed = sce_map_fixed,
#endif
};
static struct ps5wl_donation donation;

/* A refusal before BOOT: the reason goes to the session result (boot_errno, boot_error), where the launcher shows it, and to the log.  Returns -err. */
static int refuse_boot(int err, const char *fmt, ...) {
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(ps5wl_boot_error, sizeof(ps5wl_boot_error), fmt, ap);
	va_end(ap);
	ps5wl_boot_errno = err;
	wlr_log(WLR_ERROR, "session: %s", ps5wl_boot_error);
	return -err;
}

/* Bytes free in [start, end): the free run the SDK reports there, plus what is free on either side of it. */
static uint64_t direct_free_bytes(int64_t start, int64_t end, unsigned depth) {
	int64_t at = -1;
	size_t bytes = 0;
	if (start >= end || depth > 8 || sceKernelAvailableDirectMemorySize(start, end, 16384, &at, &bytes) != 0 ||
			at < start || at >= end || !bytes)
		return 0;
	if ((uint64_t)bytes > (uint64_t)(end - at))
		bytes = (size_t)(end - at);
	return bytes + direct_free_bytes(start, at, depth + 1) + direct_free_bytes(at + (int64_t)bytes, end, depth + 1);
}

#if defined(PS5WL_DONATION_DMAP)
/* The largest free run of [start, end) that starts on a 2 MiB boundary: its start and its bytes. */
static void direct_largest_run(int64_t start, int64_t end, unsigned depth, int64_t *best_at, uint64_t *best_bytes) {
	int64_t at = -1;
	size_t bytes = 0;
	if (start >= end || depth > 8 || sceKernelAvailableDirectMemorySize(start, end, PS5WL_DMEM_ALIGN, &at, &bytes) != 0 ||
			at < start || at >= end || (at & (int64_t)(PS5WL_DMEM_ALIGN - 1)) || !bytes)
		return;
	if ((uint64_t)bytes > (uint64_t)(end - at))
		bytes = (size_t)(end - at);
	if (bytes > *best_bytes) {
		*best_at = at;
		*best_bytes = bytes;
	}
	direct_largest_run(start, at, depth + 1, best_at, best_bytes);
	direct_largest_run(at + (int64_t)bytes, end, depth + 1, best_at, best_bytes);
}

/* The guest gets everything that is free in the pool at start except the host's share (runtime.h: PS5WL_HOST_FIXED_MIB), in 2 MiB units of one free run (what the DMAP
 * view takes).  Below the guest's minimum the session does not start, and the reason reaches the launcher. */
static int ps5_donate_dmap(void) {
	const int64_t pool = sceKernelGetDirectMemorySize();
	const uint64_t free_bytes = pool > 0 ? direct_free_bytes(0, pool, 0) : 0;
	int64_t run_at = -1;
	uint64_t run_bytes = 0;
	if (pool > 0)
		direct_largest_run(0, pool, 0, &run_at, &run_bytes);
	const unsigned mib = ps5wl_donation_mib(free_bytes, run_bytes);
	int rc;

	if (mib < PS5WL_GUEST_RAM_MIN_GIB * 1024)
		return refuse_boot(ENOMEM, "Not enough free console memory for Linux: %llu MiB free (largest free run %llu MiB), Linux needs %u GiB beside the %u MiB the host keeps. "
				"Close other apps and try again.", (unsigned long long)(free_bytes >> 20), (unsigned long long)(run_bytes >> 20),
				PS5WL_GUEST_RAM_MIN_GIB, PS5WL_HOST_FIXED_MIB);
	donation_search_start = run_at;
	rc = ps5wl_donation_alloc(&donate_ops, &donation, mib, 1024); /* one contiguous run of GiB extents and the rest; nothing donated yet */
	if (rc)
		return refuse_boot(-rc, "Could not reserve %u MiB of console memory for Linux (%llu MiB free, rc=%d). Close other apps and try again.",
				mib, (unsigned long long)(free_bytes >> 20), rc);
	/* The boot recipe says how much of the donation BOOT hands the guest (the rest holds the core's page tables, task stacks and disk buffers), and refuses one too small for them. */
	uint64_t guest_bytes = 0;
	rc = ps5wl_session_guest_ram_bytes((unsigned)(donation.total >> 20), &guest_bytes);
	if (rc) {
		(void)ps5wl_donation_release(&donate_ops, &donation);
		return refuse_boot(-rc, "The boot recipe refuses a %llu MiB donation for Linux (rc=%d).", (unsigned long long)(donation.total >> 20), rc);
	}
	wlr_log(WLR_INFO, "session: donor retained %u contiguous extents; BOOT %llu MiB, %llu MiB kept for the core",
			donation.n, (unsigned long long)(guest_bytes >> 20), (unsigned long long)((donation.total - guest_bytes) >> 20));
	return 0;
}
#endif

static int ps5_donate_ram(void *ctx) {
	(void)ctx;
	int rc;
#if defined(PS5WL_DONATION_DMAP)
	rc = ps5_donate_dmap();
#else
	const unsigned target = PS5WL_DONATE_MIB;
	wlr_log(WLR_INFO, "session: allocating %u MiB donation in %u MiB extents (%s VA)",
			target, (unsigned)PS5WL_DONATE_EXTENT_MIB,
#if defined(PS5WL_DONATION_WINDOWED)
			"reused window");
	donation_search_start = PS5WL_DONOR_HIGH_START;
	rc = donation_search_start < sceKernelGetDirectMemorySize() ?
		ps5wl_donation_alloc_window(&donate_ops, &donation, target, PS5WL_DONATE_EXTENT_MIB) : -ENOMEM;
	if (rc == -ENOMEM) {
		wlr_log(WLR_INFO, "session: preferred >=4GiB range cannot satisfy %u MiB; retrying original full-pool search", target);
		donation_search_start = 0;
		rc = ps5wl_donation_alloc_window(&donate_ops, &donation, target, PS5WL_DONATE_EXTENT_MIB);
	}
#else
			"mapped extents");
	donation_search_start = PS5WL_DONOR_HIGH_START;
	rc = donation_search_start < sceKernelGetDirectMemorySize() ?
		ps5wl_donation_alloc(&donate_ops, &donation, target, PS5WL_DONATE_EXTENT_MIB) : -ENOMEM;
	if (rc == -ENOMEM) {
		wlr_log(WLR_INFO, "session: preferred >=4GiB range cannot satisfy %u MiB; retrying original full-pool search", target);
		donation_search_start = 0;
		rc = ps5wl_donation_alloc(&donate_ops, &donation, target, PS5WL_DONATE_EXTENT_MIB);
	}
#endif
#endif
	if (rc < 0)
		return rc;
	wlr_log(WLR_INFO, "session: donor range selected=%s search_start=0x%llx first_offset=0x%llx donor_mib=%llu",
			donation_search_start ? "preferred >=4GiB" : "full-pool fallback",
			(unsigned long long)(uint64_t)donation_search_start,
			(unsigned long long)(uint64_t)donation.ext[0].phys,
			(unsigned long long)(donation.total >> 20));
#if defined(PS5WL_DONATION_DMAP)
	rc = ps5wl_donation_donate_ex(&donate_ops, &donation, LKL_RAM_F_DMAP);
#else
	rc = ps5wl_donation_donate_ex(&donate_ops, &donation, LKL_RAM_F_KLEAVES);
#endif
	if (!rc) {
		ps5wl_donated_mib = (unsigned)(donation.total >> 20);
		int64_t free_start = -1;
		size_t largest_free = 0;
		int64_t pool = sceKernelGetDirectMemorySize();
		int free_rc = sceKernelAvailableDirectMemorySize(0, pool, 16384,
				&free_start, &largest_free);
		uint64_t guest_bytes = 0; /* 0: the boot recipe refuses this donation, and BOOT will say so */
		(void)ps5wl_session_guest_ram_bytes(ps5wl_donated_mib, &guest_bytes);
		wlr_log(WLR_INFO, "session: post-donation direct largest-free rc=0x%x start=0x%llx bytes=%zu MiB=%zu donor_mib=%llu boot_mib=%llu",
				free_rc, (unsigned long long)free_start, largest_free,
				largest_free >> 20, (unsigned long long)(donation.total >> 20),
				(unsigned long long)(guest_bytes >> 20));
	}
	return rc;
}

static int ps5_ram_return(void *ctx) {
	(void)ctx;
	wlr_log(WLR_INFO, "session: core RAM_RETURN begin");
	int rc = ps5wl_donation_return(&donate_ops, &donation); /* after HALT; -EBUSY retains still-owned RAM */
	wlr_log(rc < 0 ? WLR_ERROR : WLR_INFO, "session: core RAM_RETURN end rc=%d", rc);
	if (rc < 0)
		return rc;
	/* Blocks of the process heap that lie in guest pages stay there (gpud_guest_heap_keep): the memory is this process's again, and goes when it ends, which is next. */
	if (ps5wl_host_heap_on_guest_pages())
		return 0;
	wlr_log(WLR_INFO, "session: donated native mappings release begin");
	rc = ps5wl_donation_release(&donate_ops, &donation);
	wlr_log(rc < 0 ? WLR_ERROR : WLR_INFO, "session: donated native mappings release end rc=%d", rc);
	return rc;
}
#endif

static void fastpath_snapshot_log(const struct lkl_snap_core *core) {
	wlr_log(WLR_INFO, "session-fastpath: flags=%#llx raw_enabled=%llu hits=%llu refused=%llu fault=%llu policy=%llu raw_calls=%llu,%llu,%llu,%llu,%llu",
			(unsigned long long)core->boot_flags,
			(unsigned long long)core->fast_enabled,
			(unsigned long long)core->fast_hits,
			(unsigned long long)core->fast_refused,
			(unsigned long long)core->fast_refused_fault,
			(unsigned long long)core->fast_refused_policy,
			(unsigned long long)core->fast_per_call[0],
			(unsigned long long)core->fast_per_call[1],
			(unsigned long long)core->fast_per_call[2],
			(unsigned long long)core->fast_per_call[3],
			(unsigned long long)core->fast_per_call[4]);
	wlr_log(WLR_INFO, "session-fastpath: ident_enabled=%llu ident_calls=%llu,%llu,%llu,%llu,%llu,%llu,%llu refused=%llu policy=%llu busy=%llu stale=%llu acct=%llu",
			(unsigned long long)core->fast_ident_enabled,
			(unsigned long long)core->fast_ident_per_call[0],
			(unsigned long long)core->fast_ident_per_call[1],
			(unsigned long long)core->fast_ident_per_call[2],
			(unsigned long long)core->fast_ident_per_call[3],
			(unsigned long long)core->fast_ident_per_call[4],
			(unsigned long long)core->fast_ident_per_call[5],
			(unsigned long long)core->fast_ident_per_call[6],
			(unsigned long long)core->fast_ident_refused,
			(unsigned long long)core->fast_ident_policy,
			(unsigned long long)core->fast_ident_busy,
			(unsigned long long)core->fast_ident_stale,
			(unsigned long long)core->fast_ident_acct);
}

/* What the manager asks for (guest_run.h): its helper starts the programs that are pinned to the dashboard. */
static int guest_run_spawn(const char *argv, size_t len, unsigned argc) {
	struct lkl_ctl_spawn_args s = {
		.size = sizeof(s), .path = argv, .argv_buf = argv, .argv_len = (uint32_t)len, .argc = argc,
	};
	int rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &s);
	return rc < 0 ? rc : s.out_linux_errno ? -s.out_linux_errno : s.out_pid;
}
static int guest_run_wait(int pid, int *status) {
	struct lkl_ctl_wait_args w = { .size = sizeof(w), .pid = pid, .options = 1 /* Linux WNOHANG */ };
	int rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
	if (rc < 0)
		return rc;
	if (w.out_linux_errno)
		return -w.out_linux_errno;
	*status = w.out_status;
	return w.out_pid == pid;
}
static void guest_run_start(void) {
	static const struct ps5wl_guest_run_ops ops = { .spawn = guest_run_spawn, .wait = guest_run_wait };
	if (!*ps5wl_runtime.socket_dir)
		return;
	int rc = ps5wl_guest_run_start(ps5wl_runtime.socket_dir, &ops);
	if (rc)
		wlr_log(WLR_ERROR, "session: the manager cannot start programs in Linux rc=%d", rc);
}

static int ps5_boot(void *ctx) {
	(void)ctx;
	/* A new core BOOT gets a fresh capture. Never reuse the static snapshot
	 * buffers while an earlier, timed-out core control is still running. */
	pthread_mutex_lock(&pre_halt.mutex);
	if (pre_halt.state == 2)
		pre_halt.state = 0;
	pthread_mutex_unlock(&pre_halt.mutex);
	ps5wl_runtime_wait_for_log();
	uint64_t guest_ram_bytes;
	int rc = ps5wl_session_guest_ram_bytes(ps5wl_donated_mib, &guest_ram_bytes);
	if (rc)
		return rc;
	bool rammap_started = false;
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
	/* BOOT reserves the guest frame table INSIDE the blocking syscall, so
	 * pre-BOOT MAP always returns ENXIO. Run QUERY -> one-frame selftest ->
	 * QUIESCE_ARM on another thread concurrently with BOOT. The core waits
	 * for gpud GET_PARAM(0x10A1) BEFORE exposing virgl to the guest; there
	 * is never a software-GL fallback or a preflight on the main loop. */
	/* gpud's thread stacks are taken right after the donation, before anything else can.  The guest does not start without them. */
	rc = ps5wl_gpud_reserve_stacks();
	if (rc)
		return refuse_boot(rc < 0 ? -rc : ENOMEM, "Could not reserve %u MiB of console memory for the GPU server's threads (rc=%d). Close other apps and try again.",
				PS5WL_HOST_STACKS_MIB, rc);
	/* gpud's guest-page mapping backend (session_ps5_dumb.c): every GPU buffer, the arena and 2D scanouts are SDK views of the donated pages,
	 * so the guest does not start without it.  A later session only refreshes the extents. */
	rc = ps5wl_session_dumb_begin(&donation, guest_ram_bytes);
	if (!rc)
		rc = ps5wl_host_heap_guest_begin();
	if (rc)
		return refuse_boot(rc < 0 ? -rc : EIO, "The GPU could not be given access to Linux's memory (rc=%d).", rc);
	if (ps5wl_session_virgl_enabled()) {
		int preflight_rc = ps5wl_session_rammap_begin(guest_ram_bytes);
		if (preflight_rc) {
			wlr_log(WLR_ERROR, "session: RAMMAP BOOT preflight could not start rc=%d; refusing guest BOOT",
				preflight_rc);
			return preflight_rc;
		}
		rammap_started = true;
	}
#else
	/* No donated guest pages means no in-place virgl backing. */
	if (ps5wl_session_virgl_enabled()) return -EOPNOTSUPP;
#endif
	ps5_guest_clock_set_origin(0);
	lkl_u64 boot_log_cursor;
	bool have_boot_log_cursor = boot_log_begin(&boot_log_cursor);
	/* Arm on the diagnostics worker before the BOOT syscall can emit its
	 * first ledger line. This worker already owns the LOG_READ cursor. */
	pthread_mutex_lock(&guest_diag.mutex);
	if (guest_diag.running) {
		guest_diag.ledger_pending = true;
		guest_diag.ledger_returned = guest_diag.ledger_cancelled = false;
		pthread_cond_signal(&guest_diag.ready);
	}
	pthread_mutex_unlock(&guest_diag.mutex);
	wlr_log(WLR_INFO, "session: BOOT begin%s", ps5wl_donated_mib ? " with donated RAM" : " without donation");
	rc = ps5wl_session_boot_core(ps5wl_donated_mib);
	if (ps5wl_boot_errno && have_boot_log_cursor)
		capture_boot_error(boot_log_cursor);
	bool boot_accepted = rc == 0;
	if (!boot_accepted) {
		/* BRIDGE ADD can fail after the recipe successfully BOOTed. */
		struct lkl_ctl_state_args state = { .size = sizeof(state) };
		boot_accepted = ps5wl_core_ctl(LKL_CTL_STATE, &state) == 0 &&
			state.state == LKL_STATE_RUNNING;
	}
	if (boot_accepted)
		ps5wl_boot_mib = (unsigned)(guest_ram_bytes >> 20);
	if (rammap_started) {
		int preflight_rc = ps5wl_session_rammap_finish(rc != 0);
		if (preflight_rc && !rc) rc = preflight_rc;
		if (preflight_rc)
			wlr_log(WLR_ERROR, "session: RAMMAP BOOT preflight failed rc=%d BOOT_rc=%d",
				preflight_rc, rc);
	}
	/* The recipe also performs BRIDGE ADD after BOOT. The follower was
	 * already active throughout that gap; wake it for an immediate read. */
	pthread_mutex_lock(&guest_diag.mutex);
	if (guest_diag.running) {
		guest_diag.ledger_cancelled = rc != 0;
		if (!rc) {
			if (clock_gettime(CLOCK_MONOTONIC, &guest_diag.ledger_started) == 0)
				guest_diag.ledger_returned = true;
			else
				guest_diag.ledger_cancelled = true;
		}
		pthread_cond_signal(&guest_diag.ready);
	}
	pthread_mutex_unlock(&guest_diag.mutex);
	if (rc)
		return rc;
	struct lkl_snap_core core = {0};
	const size_t origin_end = offsetof(struct lkl_snap_core, guest_clock_origin_ns) +
		sizeof(core.guest_clock_origin_ns);
	int snapshot_rc = 0;
	for (unsigned attempt = 0; attempt < 300; attempt++) {
		memset(&core, 0, sizeof(core));
		struct lkl_ctl_snapshot_args snapshot = {
			.size = sizeof(snapshot), .kind = LKL_SNAP_CORE,
			.buf = &core, .buf_len = sizeof(core),
		};
		snapshot_rc = ps5wl_core_ctl(LKL_CTL_SNAPSHOT, &snapshot);
		if (snapshot_rc == 0) {
			if (snapshot.out_len < origin_end || core.size < origin_end) {
				wlr_log(WLR_ERROR, "session: core snapshot predates guest clock origin out=%u size=%u needed=%zu",
						snapshot.out_len, core.size, origin_end);
				return -EPROTO;
			}
			if (core.state == LKL_STATE_RUNNING && core.guest_clock_origin_ns) {
#ifdef LKL_STATE_GUEST_CLOCK
				/* The core's origin is on its own clock: ours is measured (and kept by the once-a-second state poll). */
				ps5wl_session_poll_core_state();
#else
				ps5_guest_clock_set_origin(core.guest_clock_origin_ns);
#endif
				fastpath_snapshot_log(&core);
				wlr_log(WLR_INFO, "session: guest clock origin=%llu ns on this CLOCK_MONOTONIC (core clock origin=%llu ns)",
						(unsigned long long)ps5_guest_clock_origin(), (unsigned long long)core.guest_clock_origin_ns);
				guest_run_start();
				return 0;
			}
		}
		const struct timespec pause = { .tv_nsec = 100000000 };
		nanosleep(&pause, NULL);
	}
	wlr_log(WLR_ERROR, "session: guest clock origin not ready 30s after BOOT rc=%d state=%u origin=%llu",
			snapshot_rc, core.state, (unsigned long long)core.guest_clock_origin_ns);
	return -ETIMEDOUT;
}
static void session_end_snapshot(const char *phase) {
	if (quartet_at_end || !atomic_load_explicit(&core_log_booted, memory_order_acquire))
		return;
	quartet_at_end = true;
	disk_journal_snapshot(phase);
	quartet_snapshot(phase);
}

enum script_op { SCRIPT_GREETER, SCRIPT_LOGIN, SCRIPT_KEY, SCRIPT_TEXT,
	SCRIPT_KWIN, SCRIPT_CLICK, SCRIPT_VKCUBE, SCRIPT_DELAY, SCRIPT_LOGOUT };
struct script_step { enum script_op op; char *arg; unsigned x, y; };
static struct {
	char data[SCRIPT_MAX + 1];
	struct script_step steps[32];
	unsigned count, next, probe;
	uint64_t wait_requests_before, deadline, wait_deadline;
	int probe_pid, fd;
	bool active, logout_confirm;
} script = { .fd = -1 };

static uint64_t script_now(void) {
	struct timespec now;
	return clock_gettime(CLOCK_MONOTONIC, &now) == 0 ? (uint64_t)now.tv_sec : 0;
}

static void script_finish(int rc) {
	if (script.active)
		wlr_log(rc ? WLR_ERROR : WLR_INFO, "script-input: %s step=%u rc=%d",
			rc ? "stopped" : "finished", script.next + (rc != 0), rc);
	memset(script.data, 0, sizeof(script.data)); /* never retain the password after execution */
	script.active = false;
	script.logout_confirm = false;
	script.probe_pid = 0;
	script.count = script.next = script.probe = 0;
}

/* Preflight the entire recipe before sending even the first key. There are
 * no shell commands, arbitrary keys or unbounded waits in this language. */
int ps5wl_session_script_submit(const char *data, size_t len) {
	if (!data || !len || len > SCRIPT_MAX || script.active ||
			!getenv("PS5WL_SCRIPTED_INPUT") ||
			strcmp(getenv("PS5WL_SCRIPTED_INPUT"), "1") ||
			!atomic_load_explicit(&core_log_booted, memory_order_acquire))
		return -EINVAL;
	char lines[SCRIPT_MAX + 1];
	memcpy(lines, data, len);
	lines[len] = 0;
	if (memchr(lines, 0, len)) return -EINVAL;
	struct script_step steps[32] = {0};
	unsigned count = 0, phase = 0, command = 0;
	bool launched_cube = false, cube_ready = false, launched_info = false, delayed = false;
	for (char *p = lines; *p;) {
		char *end = strchr(p, '\n');
		if (!end) return -EINVAL;
		*end = 0;
		if (count == 32 || end == p || memchr(p, '\r', (size_t)(end - p))) return -EINVAL;
		struct script_step *s = &steps[count++];
		if (!strcmp(p, "wait greeter") && phase == 0) {
			s->op = SCRIPT_GREETER; phase = 1;
		} else if (!strncmp(p, "login ubuntu/", 13) && phase == 1 &&
				p[13] && strlen(p + 13) <= 63) {
			s->op = SCRIPT_LOGIN; s->arg = p + 13; phase = 2;
			for (char *q = s->arg; *q; ++q)
				if (!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_", *q))
					return -EINVAL;
		} else if (!strcmp(p, "key Enter") && phase == 2) {
			s->op = SCRIPT_KEY; s->arg = p + 4; phase = 3;
		} else if (!strcmp(p, "wait kwin") && phase == 3) {
			s->op = SCRIPT_KWIN; phase = 4;
		} else if (!strcmp(p, "key Alt+Space") && phase == 4 && command == 0) {
			s->op = SCRIPT_KEY; s->arg = p + 4; command = 1;
		} else if (!strncmp(p, "text ", 5) && phase == 4 && command == 1 &&
				(!strcmp(p + 5, "glxgears") || !strcmp(p + 5, "vkcube") ||
				 !strcmp(p + 5, "konsole --hold -e glxinfo"))) {
			s->op = SCRIPT_TEXT; s->arg = p + 5; command = 2;
			if (!strcmp(s->arg, "vkcube")) launched_cube = true;
			if (!strcmp(s->arg, "konsole --hold -e glxinfo") && cube_ready)
				launched_info = true;
		} else if (!strcmp(p, "key Enter") && phase == 4 && command == 2) {
			s->op = SCRIPT_KEY; s->arg = p + 4; command = 0;
		} else if (!strcmp(p, "wait vkcube") && phase == 4 &&
				command == 0 && launched_cube && !cube_ready) {
			s->op = SCRIPT_VKCUBE; cube_ready = true;
		} else if (!strcmp(p, "delay 90") && phase == 4 &&
				command == 0 && launched_info && !delayed) {
			s->op = SCRIPT_DELAY; delayed = true;
		} else if (!strncmp(p, "click ", 6) && (phase == 1 || phase == 4) &&
				command == 0) {
			char extra;
			if (sscanf(p + 6, "%u %u%c", &s->x, &s->y, &extra) != 2 ||
					s->x > 1919 || s->y > 1079) return -EINVAL;
			s->op = SCRIPT_CLICK;
		} else if (!strcmp(p, "logout") && phase == 4 &&
				command == 0 && delayed) {
			s->op = SCRIPT_LOGOUT; phase = 5;
		} else if (!strcmp(p, "wait greeter") && phase == 5) {
			s->op = SCRIPT_GREETER; phase = 6;
		} else return -EINVAL;
		p = end + 1;
	}
	if (phase != 6 || command != 0) return -EINVAL;
	memcpy(script.data, data, len);
	script.data[len] = 0;
	for (unsigned i = 0; i < count; i++) {
		script.steps[i] = steps[i];
		if (steps[i].arg)
			script.steps[i].arg = script.data + (steps[i].arg - lines);
	}
	for (size_t i = 0; i < len; i++)
		if (script.data[i] == '\n') script.data[i] = 0;
	script.count = count;
	script.next = script.probe = 0;
	script.probe_pid = 0;
	script.wait_requests_before = 0;
	uint64_t now = script_now();
	if (!now) { memset(script.data, 0, sizeof(script.data)); return -EIO; }
	script.deadline = now + 600;
	script.wait_deadline = now + 180;
	script.active = true;
	return 0;
}

static int script_events(unsigned kind, const struct lkl_input_event *ev, unsigned n) {
	struct lkl_ctl_bridge_args a = { .size = sizeof(a), .action = LKL_BRIDGE_A_INPUT,
		.input_kind = kind, .input_n = n };
	if (!n || n > LKL_INPUT_BATCH_MAX) return -EINVAL;
	memcpy(a.input, ev, n * sizeof(*ev));
	return ps5wl_core_ctl(LKL_CTL_BRIDGE, &a);
}

static int script_key(unsigned code, unsigned mod) {
	struct lkl_input_event ev[4];
	unsigned n = 0;
	if (mod) ev[n++] = (struct lkl_input_event){ 1, mod, 1 };
	ev[n++] = (struct lkl_input_event){ 1, code, 1 };
	ev[n++] = (struct lkl_input_event){ 1, code, 0 };
	if (mod) ev[n++] = (struct lkl_input_event){ 1, mod, 0 };
	int rc = script_events(LKL_INPUT_KEYBOARD, ev, n);
	/* A failed batch might have reached the device before returning error. */
	if (rc && mod) {
		struct lkl_input_event release = { 1, mod, 0 };
		(void)script_events(LKL_INPUT_KEYBOARD, &release, 1);
	}
	return rc;
}
static int script_text(const char *text) {
	static const char *const rows[] = {
		"1234567890-=", "qwertyuiop[]", "asdfghjkl;'", "zxcvbnm,./" };
	static const unsigned first[] = { 2, 16, 30, 44 };
	for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
		unsigned code = 0, mod = 0;
		if (*p == ' ') code = 57;
		else if (*p == '_') { code = 12; mod = 42; }
		else {
			char c = *p;
			if (c >= 'A' && c <= 'Z') { c += 'a' - 'A'; mod = 42; }
			for (unsigned row = 0; row < 4 && !code; row++) {
				const char *found = strchr(rows[row], c);
				if (found) code = first[row] + (unsigned)(found - rows[row]);
			}
		}
		if (!code) return -EINVAL;
		int rc = script_key(code, mod);
		if (rc) return rc;
	}
	return 0;
}
static int script_click(unsigned x, unsigned y) {
	const struct lkl_input_event down[] = {
		{ 3, 0x2f, 0 }, { 3, 0x39, 1 }, { 3, 0x35, x }, { 3, 0x36, y },
		{ 3, 0, x }, { 3, 1, y }, { 1, 0x14a, 1 }, { 1, 0x145, 1 }
	};
	const struct lkl_input_event press = { 1, 0x110, 1 };
	const struct lkl_input_event up[] = {
		{ 1, 0x110, 0 }, { 1, 0x14a, 0 }, { 1, 0x145, 0 },
		{ 3, 0x2f, 0 }, { 3, 0x39, -1 }
	};
	int rc = script_events(LKL_INPUT_TOUCHPAD, down, 8);
	if (!rc) rc = script_events(LKL_INPUT_TOUCHPAD, &press, 1);
	int release = script_events(LKL_INPUT_TOUCHPAD, up, 5);
	return rc ? rc : release;
}

static int script_wait(const struct script_step *s) {
	const char *name = s->op == SCRIPT_GREETER ? "sddm-greeter" :
		s->op == SCRIPT_VKCUBE ? "vkcube" :
		script.probe == 0 ? "kwin_wayland" :
		script.probe == 1 ? "kwin_x11" : "plasmashell";
	if (script.probe_pid) {
		struct lkl_ctl_wait_args w = { .size = sizeof(w), .pid = script.probe_pid,
			.options = 1 };
		int rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
		if (rc || w.out_linux_errno) return rc ? rc : -EIO;
		if (!w.out_pid) return 1;
		script.probe_pid = 0;
		if (w.out_status != 0) {
			if (s->op == SCRIPT_KWIN && script.probe == 0) script.probe = 1;
			else script.probe = 0; /* poll for the preferred KWin again */
			return 1;
		}
		if (s->op == SCRIPT_KWIN && script.probe != 2) {
			script.probe = 2; /* either KWin plus Plasma shell */
			return 1;
		}
		script.probe = 0;
		/* Process existence alone does not imply a rendered greeter/desktop. */
		struct lkl_ctl_bridge_args stats = {
			.size = sizeof(stats), .action = LKL_BRIDGE_A_STATS };
		if (ps5wl_core_ctl(LKL_CTL_BRIDGE, &stats) ||
				!stats.stats.gpu.sc_frames ||
				((s->op == SCRIPT_KWIN || s->op == SCRIPT_VKCUBE) &&
				 stats.stats.gpu.requests <= script.wait_requests_before))
			return 1;
		return 0;
	}
	char argv[64];
	size_t n = strlen(name);
	memcpy(argv, "/usr/bin/pgrep\0-x\0", sizeof("/usr/bin/pgrep\0-x\0") - 1);
	memcpy(argv + sizeof("/usr/bin/pgrep\0-x\0") - 1, name, n + 1);
	struct lkl_ctl_spawn_args a = { .size = sizeof(a), .flags = LKL_SPAWN_F_CONSOLE,
		.path = "/usr/bin/pgrep", .argv_buf = argv,
		.argv_len = sizeof("/usr/bin/pgrep\0-x\0") - 1 + n + 1, .argc = 3 };
	int rc = ps5wl_core_ctl(LKL_CTL_SPAWN, &a);
	if (rc || a.out_linux_errno || a.out_pid <= 0) return rc ? rc : -EIO;
	script.probe_pid = a.out_pid;
	return 1;
}

static void script_open(void) {
	if (script.fd >= 0 || !getenv("PS5WL_SCRIPTED_INPUT") ||
			strcmp(getenv("PS5WL_SCRIPTED_INPUT"), "1")) return;
	const char *path = SCRIPT_SOCKET;
#ifdef PS5WL_BOOT_RECIPE_TEST
	if (getenv("PS5WL_SCRIPT_SOCKET")) path = getenv("PS5WL_SCRIPT_SOCKET");
#endif
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof(addr.sun_path)) return;
	strcpy(addr.sun_path, path);
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return;
	/* Never replace an existing listener or an unrelated file. */
	struct stat st;
	if (lstat(path, &st) == 0) {
		if (!S_ISSOCK(st.st_mode)) { close(fd); return; }
		int probe = socket(AF_UNIX, SOCK_STREAM, 0);
		if (probe < 0 || connect(probe, (void *)&addr, sizeof(addr)) == 0 ||
				errno != ECONNREFUSED) {
			if (probe >= 0) close(probe);
			close(fd); return;
		}
		close(probe);
		if (unlink(path)) { close(fd); return; }
	}
	if (bind(fd, (void *)&addr, sizeof(addr)) || chmod(path, 0600) ||
			listen(fd, 1) || fcntl(fd, F_SETFL, O_NONBLOCK)) {
		close(fd); unlink(path); return;
	}
	script.fd = fd;
	wlr_log(WLR_INFO, "script-input: listening on native socket");
}
static void script_close(void) {
	if (script.fd >= 0) {
		close(script.fd); script.fd = -1;
		const char *path = SCRIPT_SOCKET;
#ifdef PS5WL_BOOT_RECIPE_TEST
		if (getenv("PS5WL_SCRIPT_SOCKET")) path = getenv("PS5WL_SCRIPT_SOCKET");
#endif
		unlink(path);
	}
	script_finish(-ECANCELED);
}
static void script_tick(void) {
	if (script.fd >= 0) {
		int fd = accept(script.fd, NULL, NULL);
		if (fd >= 0) {
			struct timeval tv = { .tv_sec = 1 };
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			char data[SCRIPT_MAX + 1];
			size_t n = 0;
			ssize_t got;
			while (n < sizeof(data) && (got = recv(fd, data + n, sizeof(data) - n, 0)) > 0)
				n += (size_t)got;
			int rc = n > SCRIPT_MAX || got != 0 ? -EINVAL :
				ps5wl_session_script_submit(data, n);
			(void)send(fd, rc ? "N" : "Y", 1, 0);
			close(fd);
		}
	}
	if (!script.active) return;
	uint64_t now = script_now();
	if (now >= script.deadline) { script_finish(-ETIMEDOUT); return; }
	struct script_step *s = &script.steps[script.next];
	int rc = 0;
	if (s->op == SCRIPT_GREETER || s->op == SCRIPT_KWIN ||
			s->op == SCRIPT_VKCUBE) {
		if (now >= script.wait_deadline) { script_finish(-ETIMEDOUT); return; }
		rc = script_wait(s);
		if (rc == 1) return;
		if (rc == 0)
			wlr_log(WLR_INFO, "script-input: %s ready",
				s->op == SCRIPT_GREETER ? "greeter" :
				s->op == SCRIPT_KWIN ? "KWin/Plasma" : "vkcube");
	} else if (s->op == SCRIPT_LOGIN) {
		/* The stock PS5 greeter screenshot shows the Ubuntu account
		 * preselected with only its password field at (roughly) 940,610.
		 * Do not type a username into that password field. */
		rc = script_click(940, 610);
		if (!rc) rc = script_text(s->arg);
	} else if (s->op == SCRIPT_KEY) {
		rc = !strcmp(s->arg, "Enter") ? script_key(28, 0) : script_key(57, 56);
	} else if (s->op == SCRIPT_TEXT) rc = script_text(s->arg);
	else if (s->op == SCRIPT_CLICK) rc = script_click(s->x, s->y);
	else if (s->op == SCRIPT_DELAY) {
		if (now < script.wait_deadline) return;
		wlr_log(WLR_INFO, "script-input: 90-second observation complete");
	} else if (s->op == SCRIPT_LOGOUT) {
		if (!script.logout_confirm) {
			/* KDE's logout shortcut opens a dialog; confirm next tick. */
			const struct lkl_input_event ev[] = {
				{ 1, 29, 1 }, { 1, 56, 1 }, { 1, 111, 1 },
				{ 1, 111, 0 }, { 1, 56, 0 }, { 1, 29, 0 } };
			rc = script_events(LKL_INPUT_KEYBOARD, ev, 6);
			if (!rc) { script.logout_confirm = true; return; }
			const struct lkl_input_event release[] = { { 1, 56, 0 }, { 1, 29, 0 } };
			(void)script_events(LKL_INPUT_KEYBOARD, release, 2);
		} else rc = script_key(28, 0);
	}
	if (rc) { script_finish(rc); return; }
	if (s->op == SCRIPT_KEY && !strcmp(s->arg, "Enter") && script.next > 0 &&
			script.steps[script.next-1].op == SCRIPT_TEXT)
		wlr_log(WLR_INFO, "script-input: launched %s",
			script.steps[script.next-1].arg);
	if (++script.next == script.count) script_finish(0);
	else if (script.steps[script.next].op == SCRIPT_KWIN ||
			script.steps[script.next].op == SCRIPT_VKCUBE) {
		script.wait_deadline = now + 180;
		struct lkl_ctl_bridge_args stats = {
			.size = sizeof(stats), .action = LKL_BRIDGE_A_STATS };
		if (!ps5wl_core_ctl(LKL_CTL_BRIDGE, &stats))
			script.wait_requests_before = stats.stats.gpu.requests;
		else { script_finish(-EIO); return; }
	} else if (script.steps[script.next].op == SCRIPT_GREETER)
		script.wait_deadline = now + 180;
	else if (script.steps[script.next].op == SCRIPT_DELAY)
		script.wait_deadline = now + 90;
}
#ifdef PS5WL_BOOT_RECIPE_TEST
void ps5wl_session_script_test_tick(void) { script_tick(); }
void ps5wl_session_script_test_expire(void) { script.wait_deadline = script_now() - 1; }
void ps5wl_session_script_test_skip_delay(void) {
	if (script.active && script.steps[script.next].op == SCRIPT_DELAY)
		script.wait_deadline = script_now() - 1;
}
bool ps5wl_session_script_test_at_delay(void) {
	return script.active && script.steps[script.next].op == SCRIPT_DELAY;
}
void ps5wl_session_script_test_close(void) { script_close(); }
#endif

static int ps5_power_button(void *ctx) {
	struct lkl_ctl_bridge_args args;
	int rc;

	(void)ctx;
	if (guest_diag.running) {
		atomic_store_explicit(&guest_script_stop_pending, true, memory_order_release);
		guest_diag_end_snapshot();
	} else {
		script_close();
		session_end_snapshot("session-end-before-power");
	}
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	args.action = LKL_BRIDGE_A_INPUT;
	args.input_kind = LKL_INPUT_KEYBOARD;
	args.input_n = 2;
	args.input[0].type = EV_KEY_TYPE;       /* press, then release; the core appends EV_SYN itself */
	args.input[0].code = KEY_POWER_CODE;
	args.input[0].value = 1;
	args.input[1].type = EV_KEY_TYPE;
	args.input[1].code = KEY_POWER_CODE;
	args.input[1].value = 0;
	rc = ps5wl_core_ctl(LKL_CTL_BRIDGE, &args);
	if (rc < 0) {
		wlr_log(WLR_ERROR, "session: power button injection failed: %d (no virtio-input keyboard without a scanout)", rc);
	}
	return rc;
}

int ps5wl_session_post_input(unsigned kind, const struct ps5wl_pad_event *events, unsigned count) {
	struct lkl_ctl_bridge_args args = {0};

	if ((kind != LKL_INPUT_KEYBOARD && kind != LKL_INPUT_TOUCHPAD && !lkl_input_is_gamepad(kind) && kind != LKL_INPUT_MOUSE) ||
			events == NULL || count == 0 || count > LKL_INPUT_BATCH_MAX)
		return -EINVAL;
	args.size = sizeof(args);
	args.action = LKL_BRIDGE_A_INPUT;
	args.input_kind = kind;
	args.input_n = count;
	for (unsigned i = 0; i < count; ++i) {
		args.input[i].type = events[i].type;
		args.input[i].code = events[i].code;
		args.input[i].value = events[i].value;
	}
	return ps5wl_core_ctl(LKL_CTL_BRIDGE, &args);
}

_Static_assert(PS5WL_PAD_COUNT == LKL_INPUT_GAMEPADS &&
		PS5WL_PAD_GAMEPAD == LKL_INPUT_GAMEPAD && PS5WL_PAD_GAMEPAD_2 == LKL_INPUT_GAMEPAD_2,
		"frontend/core gamepad numbering must agree");

int ps5wl_session_pad_present(unsigned slot, bool connected, const char *name) {
	if (slot >= LKL_INPUT_GAMEPADS)
		return -EINVAL;
	struct lkl_ctl_bridge_args args = { .size = sizeof(args), .action = LKL_BRIDGE_A_PAD_PRESENT,
		.input_kind = lkl_input_gamepad_kind(slot), .input_n = connected };
	/* The core reads the model name from the event storage (lkl_bridge_abi.h pad_name; zeros = unknown). */
	if (connected && name)
		snprintf((char *)args.input, sizeof(args.input), "%s", name);
	return ps5wl_core_ctl(LKL_CTL_BRIDGE, &args);
}

int ps5wl_session_storage(bool freeze, unsigned timeout_ms) {
	struct lkl_ctl_storage_args args = { .size = sizeof(args), .cmd = freeze ? LKL_STORAGE_FREEZE : LKL_STORAGE_SYNC,
		.timeout_ms = timeout_ms };

	return ps5wl_core_ctl(LKL_CTL_STORAGE, &args);
}

int ps5wl_session_pad_ds4_rumble(unsigned slot, uint64_t addr, uint8_t strong, uint8_t weak) {
	if (slot >= LKL_INPUT_GAMEPADS)
		return -EINVAL;
	struct lkl_ctl_bridge_args args = { .size = sizeof(args), .action = LKL_BRIDGE_A_PAD_DS4_RUMBLE,
		.input_kind = lkl_input_gamepad_kind(slot) };
	args.ds4 = (struct lkl_input_ds4_rumble){ (uint32_t)addr, (uint32_t)(addr >> 32), strong, weak };
	return ps5wl_core_ctl(LKL_CTL_BRIDGE, &args);
}

int ps5wl_session_pad_rumble(struct ps5wl_pad_rumble *rumble) {
	struct lkl_ctl_bridge_args args = { .size = sizeof(args), .action = LKL_BRIDGE_A_PAD_RUMBLE };
	int rc = ps5wl_core_ctl(LKL_CTL_BRIDGE, &args);
	if (rc == 0)
		for (unsigned slot = 0; slot < LKL_INPUT_GAMEPADS; ++slot)
			rumble[slot] = (struct ps5wl_pad_rumble){ args.rumble[slot].strong, args.rumble[slot].weak };
	return rc;
}

static int ps5_guest_state(void *ctx) {
	struct lkl_ctl_state_args args;
	int rc;

	(void)ctx;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	rc = ps5wl_core_ctl(LKL_CTL_STATE, &args);
	if (rc < 0) {
		return rc;
	}
	switch (args.state) {
	case LKL_STATE_HALTED:
		return PS5WL_GUEST_STOPPED;
	case LKL_STATE_DEAD:
		return PS5WL_GUEST_FAILED;
	case LKL_STATE_SEALED:
		return PS5WL_GUEST_STOPPED;
	case LKL_STATE_RUNNING:
		/* Orderly PID 1 exit leaves the core RUNNING until our HALT. */
		return (args.flags & LKL_STATE_F_PID1_ORDERLY) ?
			PS5WL_GUEST_STOPPED : PS5WL_GUEST_RUNNING;
	default:
		return PS5WL_GUEST_RUNNING;     /* NONE/BOOTING/RUNNING/HALTING: still something to wait for */
	}
}

static int ps5_halt_once(unsigned timeout_ms) {
	struct lkl_ctl_halt_args args;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	args.flags = LKL_HALT_F_BOUND_BODY;
	args.timeout_ms = timeout_ms;
	return ps5wl_core_ctl(LKL_CTL_HALT, &args);
}

static int ps5_halt(void *ctx, unsigned timeout_ms) {
	(void)ctx;
	ps5wl_guest_run_cancel();
	wlr_log(WLR_INFO, "session: awaiting watchdog BOOT HALT before orderly HALT");
	ps5_safety_wait_boot_halt(); /* never exit or release donation during a BOOT worker/watchdog HALT */
	wlr_log(WLR_INFO, "session: watchdog BOOT HALT finished; capturing pre-HALT diagnostics");
	if (ps5_safety_grace != NULL)
		ps5_safety_grace(timeout_ms > UINT_MAX - 8000 ? UINT_MAX : timeout_ms + 8000);
	ps5wl_session_pre_halt_capture();
	wlr_log(WLR_INFO, "session: pre-HALT capture attempted; HALT budget=%u ms", timeout_ms);
	/* A HALT body can consume the entire budget. Retrying with its original
	 * timeout each time used to turn a bounded syscall into an infinite wait. */
	if (ps5_safety_grace != NULL)
		ps5_safety_grace(timeout_ms > UINT_MAX - 3000 ? UINT_MAX : timeout_ms + 3000);
	struct timespec start, now;
	if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
		return -errno;
	unsigned tries = 0;
	ps5wl_session_halt_drain(); /* the core's refusal lines from before this HALT */
	for (;;) {
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
			return -errno;
		int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
			(now.tv_nsec - start.tv_nsec) / 1000000;
		if (elapsed >= timeout_ms) {
			wlr_log(WLR_ERROR, "session: HALT budget exhausted after %u attempts", tries);
			ps5wl_session_halt_drain();
			return -EBUSY;
		}
		unsigned remaining = timeout_ms - (unsigned)elapsed;
		wlr_log(WLR_INFO, "session: HALT syscall begin attempt=%u timeout_ms=%u", tries + 1, remaining);
		int rc = ps5_halt_once(remaining);
		wlr_log(rc == 0 ? WLR_INFO : WLR_ERROR, "session: HALT syscall end attempt=%u rc=%d", ++tries, rc);
		if (rc == 0) {
			return 0;
		}
		/* The core's own refusal lines (teardown refused ...) are in its ring: surface them now. */
		ps5wl_session_halt_drain();
		if (rc != -EBUSY && rc != -ETIMEDOUT) {
			wlr_log(WLR_ERROR, "session: HALT rc=%d is not EBUSY/ETIMEDOUT: no retry here, the session treats it as a refusal and retains ownership", rc);
			return rc;
		}
		const struct timespec pause = { .tv_nsec = 100000000 };
		nanosleep(&pause, NULL);
	}
}

int ps5wl_session_halt_boot_once(void) {
	return ps5_halt_once(3000);
}

static int ps5_detach(void *ctx) {
	struct lkl_ctl_detach_args args;
	int rc;

	(void)ctx;
	memset(&args, 0, sizeof(args));
	args.size = sizeof(args);
	ps5wl_guest_run_stop();
	if (guest_diag.running) {
		/* This point follows a successful HALT. Diagnostic work may still
		 * finish on its worker, but it must return before DETACH restores
		 * native syscalls or the donor memory can be returned. */
		wlr_log(WLR_INFO, "session: post-HALT diagnostics worker join begin");
		if (ps5_safety_grace != NULL) ps5_safety_grace(30000);
		int stop_rc = ps5wl_session_diag_stop();
		if (stop_rc) return stop_rc;
		wlr_log(WLR_INFO, "session: post-HALT diagnostics worker stopped; core DETACH begin");
	} else {
		/* Host fake runs without the native diagnostics worker. */
		if (guest_log_polls < 30) guest_log_polls = 30;
		ps5wl_session_log_poll();
	}
	script_close();
	atomic_store_explicit(&core_log_ready, false, memory_order_release);
	rc = ps5wl_core_ctl(LKL_CTL_DETACH, &args); /* the core hands the loader's clone vector back */
	wlr_log(rc < 0 ? WLR_ERROR : WLR_INFO, "session: core DETACH end rc=%d", rc);
	ps5_guest_clock_set_origin(0);
	if (rc < 0)
		return rc;
	wlr_log(WLR_INFO, "session: loader detach begin");
	rc = ml_detach() == 0 ? 0 : -EIO;
	wlr_log(rc < 0 ? WLR_ERROR : WLR_INFO, "session: loader detach end rc=%d", rc);
	return rc;
}

const struct ps5wl_session_ops *ps5wl_session_ops_default(void) {
	static const struct ps5wl_session_ops ops = {
		.name = "PS5 core (ml_attach + syscall 210)",
		.attach = ps5_attach,
		.boot = ps5_boot,
		.power_button = ps5_power_button,
		.guest_state = ps5_guest_state,
		.halt = ps5_halt,
		.detach = ps5_detach,
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
		.donate_ram = ps5_donate_ram,
		.ram_return = ps5_ram_return,
#endif
		/* without -Ddonate_mib the bring-up RAM comes from VM domain 0, which HALT itself returns. */
	};

	return &ops;
}

#endif
