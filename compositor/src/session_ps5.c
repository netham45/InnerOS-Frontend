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

#include "session_ops.h"
#include "mmap_census.h"
#include "backend/ps5/pad_events.h"
#include "backend/ps5/guest_clock.h"
#if PS5WL_ALLOC_CENSUS
#include "backend/ps5/alloc_site.h"
#include "../../common/census/ps5wl_vmcensus.h"
#include "../../common/ps5log/ps5log.h"
#if PS5WL_PROCESS_ALLOC
#include "ps5wl_alloc.h"
#endif
#endif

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
/* This SDK ships the FreeBSD header but its Sony libc import library does
 * not export mallctl. Never require a missing symbol just for diagnostics. */
extern int mallctl(const char *, void *, size_t *, void *, size_t)
		__attribute__((weak));
#if PS5WL_ALLOC_CENSUS
/* Sony libc heap totals (census builds only). The SDK import library exports malloc_stats_fast without a header; the argument is the
 * SceLibcMallocManagedSize of the PS4/PS5 SDK convention [INFERENCE: layout from that convention, not from a header in this tree]. libc
 * checks size/version and returns nonzero on a mismatch. */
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
#endif
/* PS5 RADV's process-wide BO accounting is in the bundled Vulkan DSO:
 * require this export at link time rather than silently shipping no BO data. */
void ps5wl_radv_memory_snapshot(uint64_t *total, uint64_t *vram, uint64_t *gtt);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end,
		size_t alignment, int64_t *physical_start, size_t *available);
#endif
#include <wayland-server-core.h>

#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"
#include "ml_lib.h"
#ifndef PS5WL_BOOT_RECIPE_TEST
#include "ps5wl_gpu_budget.h"
#if PS5WL_ALLOC_SITE_PROFILE
/* Compiled only into the opt-in native idle-audit installer. */
int gpud_vtest_virgl_context_census(char *out, size_t capacity);
#endif
#endif
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
#include "ps5wl_donate.h"
#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
#include "session_ps5_balloon.h"
#ifndef PS5WL_BALLOON_FLOOR_MIB
#define PS5WL_BALLOON_FLOOR_MIB 2048   /* guest free memory the core keeps while it lends to the GPU */
#endif
#endif
#if defined(PS5WL_VENUS_DIRECT_POOL) && PS5WL_VENUS_DIRECT_POOL
#include "ps5wl_venus_direct.h"
#include "ps5wl_gpud.h"
#include "ps5wl_gpu_budget.h"
#endif
#endif
#ifndef PS5WL_BOOT_RESERVE_MIB
/* A session without a configured hosted page-table reserve boots all donated RAM. */
#define PS5WL_BOOT_RESERVE_MIB 0
#endif

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL    /* "LKLCORE1" */
#define STAGE_CONTROL 5u
#define STAGE_FLAG_ATTACH 0x80u                 /* rdx = stage | MiB << 8 | flags << 20 (Ps5Core ps5_abi.h) */
#define STAGE_FLAG_BIND 0x100u                  /* the core stops the guest when this process exits */
#define KEY_POWER_CODE 116
#define EV_KEY_TYPE 1
/* Only the opt-in installer opens this native AF_UNIX channel. */
#define SCRIPT_SOCKET "/data/ps5wl/script-input.sock"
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

/* LOG_READ has a per-reader cursor; polling does not consume the loader's
 * copy. Read-only journalctl and tail followers share LKL's CONSOLE ring.
 * Drain at most 16 KiB per channel per callback in 512-byte records: the PS5
 * wlroots log callback formats into only 1024 bytes, so larger reads silently
 * discard the tail (including unrelated snapshot output). */
/* Guest text forwarding: rate limited, repeats collapsed, kernel-ring/journal echoes dropped (guest_log.h). */
#include "guest_log.h"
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
static void guest_text_sink(const char *source, const char *text) {
	if (source[6] == 'c')
		wlr_log(WLR_INFO, "guest-console: %s", text);
	else
		wlr_log(WLR_INFO, "guest-process: %s", text);
}
static void guest_text_init(void) {
	guest_log_init(&guest_text, guest_text_sink, "guest-console", "guest-process", guest_text_now_ms());
}
static void guest_text_feed(unsigned source, const char *data, size_t n) {
	pthread_once(&guest_text_once, guest_text_init);
	guest_log_feed(&guest_text, source, data, n, guest_text_now_ms());
}
static void guest_text_idle(void) {
	pthread_once(&guest_text_once, guest_text_init);
	guest_log_idle(&guest_text, guest_text_now_ms());
}
static uint64_t guest_log_cursor;
static unsigned guest_log_polls;
static unsigned gpu_stats_polls;
static uint64_t gpu_last_requests;
static unsigned gpu_last_request_poll, gpu_last_stall_snapshot_poll;
static bool gpu_last_requests_valid;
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
static bool sampler_disabled;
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
	unsigned end_snapshot; /* 0 none, 1 power-button, 2 pre-HALT */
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

/* A bounded read-only guest process routed through the shared CONSOLE ring.
 * WAIT reports command failure rather than treating a missing or partial
 * diagnostic as a successful snapshot. */
static bool guest_snapshot(const char *kind, const char *phase, const char *path,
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
		return false;
	}
	guest_output_active = 1;
	wlr_log(WLR_INFO, "guest-process: %s snapshot %s pid=%d", kind, phase, s.out_pid);
	/* WAIT is nonblocking; the bounded console drain runs on every attempt. */
	bool complete = false;
	for (unsigned i = 0; i < 100; i++) {
		struct lkl_ctl_wait_args w = {
			.size = sizeof(w), .pid = s.out_pid, .options = 1, /* Linux WNOHANG */
		};
		guest_process_drain();
		rc = ps5wl_core_ctl(LKL_CTL_WAIT, &w);
		if (rc < 0 || w.out_linux_errno || w.out_pid == s.out_pid) {
			complete = rc == 0 && w.out_linux_errno == 0 &&
				w.out_pid == s.out_pid && w.out_status == 0;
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
	return complete;
}

static void quartet_snapshot(const char *phase) {
	/* Both proc files, read-only and unabridged. Split individual long lines
	 * rather than passing >512-byte records through PS5's bounded CONSOLE
	 * reader/logger, which would silently discard diagnostic suffixes. */
	static const char argv[] = "/bin/sh\0-c\0"
		"/usr/bin/awk 'FNR == 1 { printf \"snapshot-file %s\\n\", FILENAME } "
		"{ if (length($0) == 0) { print \"\"; next } "
		"for (i = 1; i <= length($0); i += 400) print substr($0, i, 400) }' "
		"/proc/lkl_quartet /proc/lkl_shmem 2>&1; rc=$?; "
		"printf 'quartet-shmem status=%d\\n' \"$rc\"; exit \"$rc\"\0";
	(void)guest_snapshot("quartet-shmem", phase, "/bin/sh", argv, sizeof(argv) - 1, 3);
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
	(void)guest_snapshot("disk-journal", phase, "/bin/sh", argv, sizeof(argv) - 1, 3);
}

static void fbdev_snapshot(void) {
	static const char argv[] = "/bin/sh\0-c\0"
		"printf '\\nfbdev: cmdline meminfo buddyinfo quartet shmem\\n'; "
		"/usr/bin/cat /proc/cmdline /proc/meminfo /proc/buddyinfo /proc/lkl_quartet /proc/lkl_shmem 2>&1; memrc=$?; "
		"printf '\\nfbdev: vmallocinfo first 50\\n'; "
		"/usr/bin/head -50 /proc/vmallocinfo 2>&1; vmrc=$?; "
		"printf '\\nfbdev: warn/err dmesg first 50\\n'; "
		"/usr/bin/dmesg -l warn,err 2>&1 | /usr/bin/head -50; "
		"printf '\\nfbdev: graphics nodes\\n'; "
		"/usr/bin/ls -la /sys/class/graphics/ /dev/fb* 2>&1; gfxrc=$?; "
		"printf 'fbdev-diagnostics status=%d vmalloc=%d graphics=%d\\n' \"$memrc\" \"$vmrc\" \"$gfxrc\"; "
		"test \"$memrc\" -eq 0 && test \"$vmrc\" -eq 0\0";
	(void)guest_snapshot("fbdev", "after-boot", "/bin/sh", argv, sizeof(argv) - 1, 3);
}

static void guest_sample(void) {
	/* One read-only awk process samples ten proc files every 10 seconds.
	 * Split quartet counters on key/family boundaries instead of clipping
	 * them at 420 bytes. Keep every emitted line under the 268-byte relay
	 * limit, including the guest-sample label. */
	static const char argv[] = "/usr/bin/awk\0"
		"function chunk(t) { if (length(line)+length(t)+1 > 180) { "
			"printf(\"guest-sample %s %s\\n\", name, line); line=\"\" } "
			"line=line (line == \"\" ? \"\" : \" \") t } "
		"function emit( i) { if (name == \"\") return; "
			"if (name ~ /slabinfo$/) for (i=1; i<=10 && slab_name[i]!=\"\"; i++) "
				"chunk(slab_name[i] \"=\" int(slab_bytes[i]/1024) \"k\"); "
			"if (name ~ /(meminfo|vmstat|buddyinfo|slabinfo)$/ || name ~ /lkl_quartet\\//) { "
				"if (line!=\"\") printf(\"guest-sample %s %s\\n\", name, line); "
			"} else printf(\"guest-sample %s %s%s\\n\", name, line, clipped ? \" [truncated]\" : \"\") } "
		"function slab_rank(label, bytes, i, j) { for (i=1; i<=10; i++) "
			"if (bytes > slab_bytes[i]) { "
			"for (j=10; j>i; j--) { slab_bytes[j]=slab_bytes[j-1]; slab_name[j]=slab_name[j-1] } "
			"slab_bytes[i]=bytes; slab_name[i]=substr(label,1,18); break } } "
		"FNR == 1 { emit(); name=FILENAME; line=\"\"; clipped=0 } "
		"FILENAME ~ /lkl_quartet$/ { "
			"key=$1; group=key ~ /^fault_/ ? \"fault\" : "
				"key ~ /^pq_/ ? \"pq\" : "
				"key ~ /^map2m_/ ? \"map2m\" : "
				"key ~ /^recolour_large_/ ? \"recolour_large\" : "
				"key ~ /^recolour/ ? \"recolour\" : "
				"key ~ /^sigbus_/ ? \"sigbus\" : "
				"key ~ /^rehome_/ ? \"rehome\" : \"general\"; "
			"label=FILENAME \"/\" group; "
			"if (name != label) { if (line != \"\") emit(); name=label; line=\"\" } "
			"if (group == \"pq\" && line != \"\") { emit(); line=\"\" } "
			"if (NF > 1) chunk($1 \"=\" $2); "
			"for (i=3; i<=NF; i++) chunk($i); next } "
		"FILENAME ~ /meminfo$/ { if ($1 ~ /^(MemFree:|MemAvailable:|Cached:|Active\\(file\\):|Inactive\\(file\\):|AnonPages:|AnonHugePages:|ShmemHugePages:|Slab:|SUnreclaim:|KernelStack:|PageTables:|Shmem:)$/) "
			"{ sub(/:$/, \"\", $1); chunk($1 \"=\" $2 \"k\") } next } "
		"FILENAME ~ /vmstat$/ { if ($1 ~ /^(pgscan_|pgsteal_|allocstall_|workingset_refault|thp_|nr_(dirty|writeback|file_pages|shmem|free_pages)$)/ || "
			"$1 == \"pgfault\" || $1 == \"pgmajfault\" || "
			"$1 == \"workingset_activate_file\" || "
			"$1 == \"compact_stall\" || $1 == \"compact_fail\" || $1 == \"compact_success\") "
			"chunk($1 \"=\" $2); next } "
		"FILENAME ~ /buddyinfo$/ { if (FNR > 0) { "
			"zone=\"node\" $2 \":\" $4 \"=\"; sub(/,/, \"\", zone); "
			"for (i=5; i<=NF; i++) zone=zone (i==5 ? \"\" : \",\") $i; chunk(zone) } next } "
		"FILENAME == \"/proc/stat\" && FNR > 1 { next } "
		"{ text=$0; gsub(/[[:space:]]+/, \"=\", text); "
			"if (length(line)+length(text)+1 > 420) { clipped=1; next } "
			"line=line (line == \"\" ? \"\" : \" \") text } "
		"END { emit(); name=\"/proc/slabinfo\"; line=\"\"; "
			"if ((getline slab_record < name) < 0) line=\"unreadable\"; "
			"else while ((getline slab_record < name) > 0) { "
			"split(slab_record, fields, /[[:space:]]+/); "
			"if (fields[1] == \"#\" || fields[2] !~ /^[0-9]+$/) continue; "
			"slab_rank(fields[1], fields[2]*fields[4]) } "
			"emit(); close(name) }\0"
		"/proc/loadavg\0/proc/pressure/cpu\0/proc/pressure/memory\0"
		"/proc/stat\0/proc/lkl_quartet\0/proc/lkl_shmem\0"
		"/proc/meminfo\0/proc/vmstat\0/proc/buddyinfo\0";
	if (!guest_snapshot("sample", "periodic", "/usr/bin/awk", argv, sizeof(argv) - 1, 11))
		sampler_disabled = true; /* no accumulating timed-out guest processes */
}
static void guest_gpu_stall_snapshot(void) {
	/* Read-only procfs; cap stack lines before the fixed-size CONSOLE relay. */
	static const char argv[] = "/bin/sh\0-c\0"
		"n=0; for f in /proc/[0-9]*/comm; do "
		"IFS= read -r comm < \"$f\" || continue; "
		"case \"$comm\" in Xorg|kwin_x11|plasmashell|konsole|vkcube) ;; *) continue;; esac; "
		"p=${f#/proc/}; p=${p%/comm}; "
		"w=; IFS= read -r w < \"/proc/$p/wchan\" || [ -n \"$w\" ] || w=unavailable; "
		"s=$(/usr/bin/awk '$1==\"State:\" {print $2;exit}' \"/proc/$p/status\" 2>/dev/null); "
		"printf 'guest-gpu-stall pid=%s comm=%s state=%s wchan=%.70s\\n' \"$p\" \"$comm\" \"$s\" \"$w\"; "
		"sys=$(/usr/bin/head -c 180 \"/proc/$p/syscall\" 2>/dev/null); "
		"printf 'guest-gpu-stall syscall pid=%s values=%.180s\\n' \"$p\" \"$sys\"; "
		"/usr/bin/head -4 \"/proc/$p/stack\" 2>/dev/null | "
		"/usr/bin/awk '{print \"guest-gpu-stall stack \" substr($0,1,250)}'; "
		"n=$((n+1)); [ \"$n\" -lt 12 ] || break; done; "
		"printf 'guest-gpu-stall summary matched=%s\\n' \"$n\"; "
		"/usr/bin/ps -eLo tid=,stat= | "
		"/usr/bin/awk '$2 ~ /^D/ {print $1}' | "
		"while IFS= read -r p; do "
		"IFS= read -r comm < \"/proc/$p/comm\" || comm=?; "
		"sys=$(/usr/bin/head -c 180 \"/proc/$p/syscall\" 2>/dev/null); "
		"printf 'guest-gpu-stall blocked tid=%s comm=%s syscall=%.180s\\n' \"$p\" \"$comm\" \"$sys\"; "
		"/usr/bin/head -4 \"/proc/$p/stack\" 2>/dev/null | "
		"/usr/bin/awk '{print \"guest-gpu-stall blocked-stack \" substr($0,1,250)}'; "
		"done\0";
	(void)guest_snapshot("gpu-stall", "no-guest-requests", "/bin/sh",
		argv, sizeof(argv) - 1, 3);
}

static void guest_soft_renderer_sample(void) {
	/* One minute, one read-only process. All matches are per-PID (not per
	 * thread); the summary makes zero offenders distinguishable from a
	 * sampler that never ran. Keep each line within the console relay. */
	static const char argv[] = "/bin/sh\0-c\0"
		"scan=0; mapped=0; offenders=0; "
		"/usr/bin/awk '"
		"function pid(path,a,n,i) { n=split(path,a,\"/\"); "
			"for (i=1; i<n; i++) if (a[i]==\"proc\") return a[i+1]; return \"\" } "
		"FILENAME ~ /\\/maps$/ { p=pid(FILENAME); seen[p]=1; "
			"if (index($0,\"/swrast_dri.so\")) sw[p]=1; "
			"if (index($0,\"/kms_swrast_dri.so\")) kms[p]=1; "
			"if (index($0,\"libvulkan_lvp.so\")) lvp[p]=1; next } "
		"FILENAME ~ /\\/comm$/ { p=pid(FILENAME); "
			"if ($0 ~ /^llvmpipe-/) ll[p]++; "
			"if ($0 ~ /^(lavapipe|lvp-)/) lv[p]++ } "
		"END { for (p in seen) { "
			"name=\"?\"; file=\"/proc/\" p \"/comm\"; "
			"if ((getline value < file)>0) name=substr(value,1,16); close(file); "
			"printf \"%s|%s|%u|%u|%u|%u|%u\\n\", "
			"p,name,ll[p],lv[p],sw[p],kms[p],lvp[p] } }' "
		"/proc/[0-9]*/maps /proc/[0-9]*/task/[0-9]*/comm 2>/dev/null | { "
		"while IFS='|' read -r p name ll lv sw kms lvp; do "
		"scan=$((scan+1)); [ $((ll+lv+sw+kms+lvp)) -ne 0 ] || continue; "
		"hardware=0; for f in /proc/$p/fd/*; do "
		"dest=$(/usr/bin/readlink \"$f\" 2>/dev/null) || continue; "
		"case \"$dest\" in /dev/dri/*) hardware=1; break;; esac; done; "
		"software=0; if [ $((ll+lv)) -gt 0 ] || "
		"{ [ $((sw+kms+lvp)) -gt 0 ] && [ \"$hardware\" -eq 0 ]; }; then "
		"software=1; offenders=$((offenders+1)); else mapped=$((mapped+1)); fi; "
		"printf 'guest-soft-render pid=%s comm=%s llvmpipe=%s lavapipe=%s "
		"swrast=%s kms_swrast=%s lvp=%s hardware_fd=%s selected=%s\\n' "
		"\"$p\" \"$name\" \"$ll\" \"$lv\" \"$sw\" \"$kms\" \"$lvp\" \"$hardware\" \"$software\"; "
		"done; printf 'guest-soft-render summary scanned=%s mapped_only=%s offenders=%s\\n' "
		"\"$scan\" \"$mapped\" \"$offenders\"; }\0";
	(void)guest_snapshot("soft-renderers", "minute", "/bin/sh", argv, sizeof(argv) - 1, 3);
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
		if (a.out_len == 0) {
			guest_text_idle();
			break;
		}
		ps5_safety_guest_printk();
		/* wlroots forwards this directly to ps5log; do not queue ledger
		 * records behind ordinary, potentially blocking guest snapshots. */
		guest_text_feed(0, buf, a.out_len);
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

void ps5wl_session_log_poll(void) {
	if (atomic_exchange_explicit(&guest_boot_setup_pending, false, memory_order_acq_rel)) {
		gpu_last_requests_valid = false;
		gpu_last_stall_snapshot_poll = 0;
		script_open();
	}
	(void)guest_log_ring_drain(NULL);
	if (sigbus_seen && !quartet_after_sigbus &&
			atomic_load_explicit(&core_log_booted, memory_order_acquire)) {
		quartet_after_sigbus = true;
		quartet_snapshot("after-first-sigbus");
	}
	if (++gpu_stats_polls <= 12 || gpu_stats_polls % 5 == 0) {
		struct lkl_ctl_bridge_args a = {
			.size = sizeof(a), .action = LKL_BRIDGE_A_STATS,
		};
		int rc = ps5wl_core_ctl(LKL_CTL_BRIDGE, &a);
		const struct lkl_gpu_stats *g = &a.stats.gpu;
		wlr_log(WLR_INFO, "guest-gpu: poll=%u rc=%d req=%llu ok=%llu err=%llu malformed=%llu "
				"conn=%llu conn_err=%llu io_err=%llu io_to=%llu socket_eof=%llu "
				"ctx_lost=%llu ctx_lost_live=%u stale_events=%llu fences_failed=%llu ctx_destroyed=%llu "
				"fences_submitted=%llu fences_completed=%llu waits_armed=%llu "
				"doorbells_fired=%llu doorbell_eof=%llu "
				"capset=%u threads=%u fds=%u frames=%u pending=%u snd_ctl=%llu snd_err=%llu snd_tx=%llu",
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
				(unsigned long long)a.stats.snd.ctl_requests,
				(unsigned long long)a.stats.snd.ctl_errors,
				(unsigned long long)a.stats.snd.tx_buffers);
#if !defined(PS5WL_BOOT_RECIPE_TEST)
		/* The sealed bridge ABI and running core both carry this counter. */
		wlr_log(WLR_INFO, "guest-gpu: gpu_handshake_refused=%llu",
			(unsigned long long)a.gpu_handshake_refused);
#endif
		/* A steady greeter is normal. Diagnose only after user login, when
		 * scanout has already presented frames and GPU requests stop for
		 * ten poll-seconds; repeat at most once per minute until progress. */
		if (rc == 0 && login_seen && g->requests && g->sc_frames) {
			if (!gpu_last_requests_valid || gpu_last_requests != g->requests) {
				gpu_last_requests = g->requests;
				gpu_last_request_poll = gpu_stats_polls;
				gpu_last_stall_snapshot_poll = 0;
				gpu_last_requests_valid = true;
			} else if (gpu_stats_polls - gpu_last_request_poll >= 10 &&
					(!gpu_last_stall_snapshot_poll ||
					 gpu_stats_polls - gpu_last_stall_snapshot_poll >= 60)) {
				gpu_last_stall_snapshot_poll = gpu_stats_polls;
				wlr_log(WLR_ERROR, "guest-gpu: requests stalled req=%llu frames=%u for %u polls; read-only task snapshot",
					(unsigned long long)g->requests, g->sc_frames,
					gpu_stats_polls - gpu_last_request_poll);
				guest_gpu_stall_snapshot();
			}
		} else {
			gpu_last_requests_valid = false;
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
		if (guest_log_polls % 10 == 0 && !sampler_disabled)
			guest_sample();
		if (guest_log_polls % 60 == 0)
			guest_soft_renderer_sample();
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
		/* Capture small proc reports before journalctl and `tail -F` replay
		 * previous boots into the same destructive stdout console ring. */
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
		static const char argv[] = "/usr/bin/journalctl\0--follow\0--no-pager\0"
			"--lines=0\0--output=short-monotonic\0";
		struct lkl_ctl_spawn_args s = {
			.size = sizeof(s), .flags = LKL_SPAWN_F_CONSOLE,
			.path = "/usr/bin/journalctl", .argv_buf = argv,
			.argv_len = sizeof(argv) - 1, .argc = 5,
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

#if PS5WL_ALLOC_CENSUS
static void host_vmcensus_emit(void *ctx, const char *line) {
	(void)ctx;
	wlr_log(WLR_INFO, "host-memory: %s", line);
}
#endif

#if PS5WL_ALLOC_CENSUS && PS5WL_PROCESS_ALLOC
static void census_mi_line(const char *line, void *arg) {
	(void)arg;
	wlr_log(WLR_INFO, "census: process-alloc-mimalloc %s", line);
}
#endif

static void host_memory_sample(void) {
#if PS5WL_ALLOC_SITE_PROFILE
	/* Stop before benchmarks: Runner waits for this one-time native marker
	 * before launching any GPU workload. The early BOOT sample is included. */
	static uint64_t audit_started_ns;
	static bool audit_ended;
	struct timespec audit_now;
	if (!audit_ended && clock_gettime(CLOCK_MONOTONIC, &audit_now) == 0) {
		uint64_t ns = (uint64_t)audit_now.tv_sec * 1000000000ull + (uint64_t)audit_now.tv_nsec;
		if (!audit_started_ns) audit_started_ns = ns;
		if (ns - audit_started_ns < 90000000000ull) {
			static char census[32768];
			int census_rc = gpud_vtest_virgl_context_census(census, sizeof(census));
			if (!census_rc) {
				for (char *line = census; line && *line;) {
					char *end = strchr(line, '\n');
					if (end) *end = '\0';
					wlr_log(WLR_INFO, "gpu-idle-context: %s", line);
					line = end ? end + 1 : NULL;
				}
			} else if (census_rc != -EAGAIN && census_rc != -EBUSY) {
				wlr_log(WLR_INFO, "gpu-idle-context: unavailable rc=%d", census_rc);
			}
		} else {
			audit_ended = true;
			wlr_log(WLR_INFO, "gpu-idle-audit: completed window_ms=90000 scope=executable_and_instrumented_DSOs_only; GPU workloads may start");
		}
	}
#endif
#if PS5WL_ALLOC_CENSUS
	/* Allocation census (alloc_site.c): all session long, once per diagnostics sample; never printed from an allocation path. */
	ps5wl_alloc_site_report();
	{   /* what the descriptor-2 drain swallowed (ps5wl.c): Mesa/RADV stderr volume, which reached the console's descriptor 2 before */
		uint64_t drained_bytes = 0, drained_lines = 0;
		char drained_last[160];
		ps5log_stderr_stats(&drained_bytes, &drained_lines, drained_last, sizeof(drained_last));
		wlr_log(WLR_INFO, "census: stderr-drain bytes=%llu lines=%llu last=%s", (unsigned long long)drained_bytes,
				(unsigned long long)drained_lines, drained_last);
	}
	{   /* Sony libc's own view of its heap: system = bytes the heap holds from the kernel, inuse = bytes in live blocks. system far above inuse
	     * = freed memory the allocator keeps (the anonymous map grows without a leak); inuse close to system = live blocks (a holder exists). */
		struct ps5wl_libc_malloc_managed_size heap = { .size = sizeof(heap), .version = 1 };
		const int heap_rc = malloc_stats_fast ? malloc_stats_fast(&heap) : ENOSYS;
		wlr_log(WLR_INFO, "census: libc-heap rc=%d system=%zu system_max=%zu inuse=%zu inuse_max=%zu", heap_rc, heap.current_system,
				heap.max_system, heap.current_inuse, heap.max_inuse);
	}
#if PS5WL_PROCESS_ALLOC
	{   /* the process allocator layer (gpu-server/alloc): fallback_exhausted rising = the arena is full and requests went back to libc */
		struct ps5wl_alloc_stats st;
		ps5wl_alloc_get_stats(&st);
		wlr_log(WLR_INFO, "census: process-alloc state=%d arena=%zu MiB base=%#lx fallback_size=%lu fallback_exhausted=%lu fallback_init=%lu misrouted=%lu",
				st.state, st.arena_bytes >> 20, (unsigned long)st.arena_base, st.fallback_size, st.fallback_exhausted, st.fallback_init,
				st.misrouted);
		/* mimalloc's own counters: committed current/peak = arena bytes made accessible (mprotect), commits = commit calls */
		ps5wl_alloc_mi_stats(census_mi_line, NULL);
	}
#endif
	{   /* The console's page pool (vm.stats.vm): free pages falling toward zero while this process grows means the whole console runs out of memory,
	     * not only this process (pre-freeze klogs showed "LOW FMEM" / "FMEM allocation timeout"). -1 = the kernel refused the name. */
		static const char *const names[] = { "v_page_size", "v_page_count", "v_free_count", "v_inactive_count", "v_active_count",
				"v_wire_count", "v_cache_count", "v_swappgsout", "v_swappgsin" };
		char line[480];
		size_t used = 0;
		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]) && used < sizeof(line); i++) {
			char name[48];
			snprintf(name, sizeof(name), "vm.stats.vm.%s", names[i]);
			union { uint32_t u32; uint64_t u64; } value = { .u64 = 0 };
			size_t value_length = sizeof(value);
			const int value_rc = sysctlbyname(name, &value, &value_length, NULL, 0);
			const long long shown = value_rc ? -1LL : value_length == sizeof(uint32_t) ? (long long)value.u32 : (long long)value.u64;
			const int n = snprintf(line + used, sizeof(line) - used, " %s=%lld", names[i] + 2, shown);
			used += n > 0 ? (size_t)n : 0;
		}
		wlr_log(WLR_INFO, "census: vm-stats%s", line);
	}
#endif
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
	uint64_t bo_total = 0, bo_vram = 0, bo_gtt = 0;
	ps5wl_radv_memory_snapshot(&bo_total, &bo_vram, &bo_gtt);
	struct ps5wl_gpu_budget_snapshot direct_before = {0};
	ps5wl_gpu_budget_snapshot(&direct_before);
	const int64_t pool = sceKernelGetDirectMemorySize();
	int64_t physical = -1;
	size_t largest = 0;
	int direct_rc = pool > 0 ?
			sceKernelAvailableDirectMemorySize(0, pool, 16384, &physical, &largest) : EINVAL;
	wlr_log(WLR_INFO, "host-memory: radv_bo_total=%llu radv_bo_vram=%llu radv_bo_gtt=%llu direct_pool_bytes=%lld direct_largest_free=%zu direct_largest_start=0x%llx direct_query_rc=0x%x",
			(unsigned long long)bo_total, (unsigned long long)bo_vram,
			(unsigned long long)bo_gtt, (long long)pool, largest,
			(unsigned long long)physical, direct_rc);
	/* Own-process SDK query runs only here on the diagnostics worker; account
	 * for gpud allocations racing it before refreshing admission capacity. */
	int direct_budget_rc = ps5wl_gpu_budget_direct_free(
			direct_rc ? 0 : largest, direct_before.direct_live_bytes);
	if (direct_rc || direct_budget_rc)
		wlr_log(WLR_ERROR, "host-memory: direct budget sample refused sdk_rc=0x%x budget_rc=%d largest=%zu",
				direct_rc, direct_budget_rc, largest);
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
	ps5wl_gpud_log_threads();
	ps5wl_gpud_log_kernel_threads();

	int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, getpid()};
	const uint64_t tracked_before = ps5wl_gpu_budget_flexible_live();
	size_t size = 0;
	int map_rc = sysctl(mib, 4, NULL, &size, NULL, 0);
	if (map_rc != 0 || size == 0 || size > HOST_MEMORY_MAP_MAX / 2) {
		int error = map_rc ? errno : E2BIG;
		ps5wl_gpu_budget_flexible_sample(false, 0, 0, 0, 0);
		wlr_log(WLR_INFO, "host-memory: own-vmmap status=%d required=%zu cap=%u",
				error, size, HOST_MEMORY_MAP_MAX);
		return;
	}
	size += size / 2;
	char *entries = malloc(size);
	if (!entries) {
		ps5wl_gpu_budget_flexible_sample(false, 0, 0, 0, 0);
		wlr_log(WLR_INFO, "host-memory: own-vmmap status=%d required=%zu", ENOMEM, size);
		return;
	}
	if (sysctl(mib, 4, entries, &size, NULL, 0) != 0) {
		int error = errno;
		free(entries);
		ps5wl_gpu_budget_flexible_sample(false, 0, 0, 0, 0);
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
	/* default anonymous regions that overlap an mmap made by the executable's own code (mmap_census.c) and those that do not (libc/Mesa/RADV) */
	uint64_t cover_regions[2] = {0}, cover_resident[2] = {0}, small_cover_regions[2] = {0}, small_cover_resident[2] = {0};
#if PS5WL_ALLOC_CENSUS
	static struct ps5wl_vm_entry census_entries[HOST_MEMORY_REGIONS_MAX];
#endif
	ps5wl_mmap_census_begin();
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
			const unsigned covered = ps5wl_mmap_census_cover(entry->kve_start, entry->kve_end) ? 1u : 0u;
			cover_regions[covered]++;
			cover_resident[covered] += bytes;
			if (b <= 2) {
				small_cover_regions[covered]++;
				small_cover_resident[covered] += bytes;
			}
			if (entry->kve_protection == 0) {
				no_access_regions++;
				no_access_bytes += span;
			}
		}
#if PS5WL_ALLOC_CENSUS
		census_entries[count] = (struct ps5wl_vm_entry){entry->kve_start, entry->kve_end, entry->kve_offset,
			(uint32_t)entry->kve_protection, (uint32_t)entry->kve_protection, (uint32_t)entry->kve_type,
			(uint32_t)entry->kve_flags, bytes,
			(size_t)entry->kve_structsize > minimum && entry->kve_path[0] ? 1u : 0u,
			(uint32_t)entry->kve_ref_count, (uint32_t)entry->kve_shadow_count,
			(uint64_t)(entry->kve_private_resident > 0 ? entry->kve_private_resident : 0) * page_size};
#endif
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
		ps5wl_gpu_budget_flexible_sample(false, 0, 0, 0, 0);
		wlr_log(WLR_INFO, "host-memory: own-vmmap status=%d regions=%zu offset=%zu size=%zu",
				count == HOST_MEMORY_REGIONS_MAX ? E2BIG : EPROTO, count, offset, size);
		return;
	}
	memcpy(host_memory_previous, host_memory_current, count * sizeof(host_memory_previous[0]));
	host_memory_previous_count = count;
	qsort(host_memory_previous, count, sizeof(host_memory_previous[0]),
			host_memory_compare_region);
	/* Publish only after the complete self-map passes structural checks.
	 * Sampled mappings plus post-sample tracked deltas catch bursts without
	 * repeating sysctl at each native allocation. */
	struct rusage peak = {0};
	uint64_t rss_peak = getrusage(RUSAGE_SELF, &peak) == 0 && peak.ru_maxrss >= 0 &&
			(uint64_t)peak.ru_maxrss <= UINT64_MAX / 1024 ?
			(uint64_t)peak.ru_maxrss * 1024 : 0;
	ps5wl_gpu_budget_flexible_sample(true, virtual_bytes[0], virtual_bytes[1],
			tracked_before, rss_peak);
	{
		char line[400];
		size_t at = 0;
		for (unsigned i = 0; i < SPAN_BUCKETS && at < sizeof(line); i++)
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %s:%llu/%lluMiB", span_names[i],
				(unsigned long long)span_count[i], (unsigned long long)(span_resident[i] >> 20));
		wlr_log(WLR_INFO, "host-memory: own-vmmap anon-owner: default anonymous regions overlapping an executable-made mmap=%llu/%lluMiB, not (libc malloc, Mesa, RADV, kernel)=%llu/%lluMiB; of those <=256K: executable=%llu/%lluMiB other=%llu/%lluMiB",
			(unsigned long long)cover_regions[1], (unsigned long long)(cover_resident[1] >> 20), (unsigned long long)cover_regions[0],
			(unsigned long long)(cover_resident[0] >> 20), (unsigned long long)small_cover_regions[1], (unsigned long long)(small_cover_resident[1] >> 20),
			(unsigned long long)small_cover_regions[0], (unsigned long long)(small_cover_resident[0] >> 20));
		ps5wl_mmap_census_log();
#if PS5WL_ALLOC_CENSUS
		ps5wl_vmcensus_report(census_entries, count, page_size, 24, host_vmcensus_emit, NULL);
#endif
		wlr_log(WLR_INFO, "host-memory: own-vmmap anon-spans (regions/resident)%s no_access=%llu/%lluKiB",
			line, (unsigned long long)no_access_regions, (unsigned long long)(no_access_bytes >> 10));
	}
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

#if defined(PS5WL_VENUS_DIRECT_POOL) && PS5WL_VENUS_DIRECT_POOL
static bool venus_guest_halted;
static int virgl_pool_busy(uint64_t handle, uint64_t offset, size_t bytes, unsigned *slots) {
	struct lkl_ctl_dmempool_args args = {
		.size = sizeof(args), .cmd = LKL_DMEMPOOL_BUSY,
		.handle = handle, .va = offset, .len = bytes
	};
	int rc = ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &args);
	if (rc == 0) *slots = args.nslots;
	return rc;
}
#endif

#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0 && defined(PS5WL_BALLOON) && PS5WL_BALLOON
static void balloon_budget_refresh(void);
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
#if defined(PS5WL_VENUS_DIRECT_POOL) && PS5WL_VENUS_DIRECT_POOL
		(void)ps5wl_gpud_virgl_pool_reap(virgl_pool_busy, 4);
		/* Give back Venus direct chunks that grew on demand and have been idle (SDK + core calls: this worker, never a vkr
		 * worker or the Wayland loop). */
		if (!__atomic_load_n(&venus_guest_halted, __ATOMIC_ACQUIRE)) (void)ps5wl_venus_trim(ns / 1000000ull, false);
#endif
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0 && defined(PS5WL_BALLOON) && PS5WL_BALLOON
		balloon_budget_refresh();     /* the arena's live bytes and capacity, for the budget's balloon headroom */
#endif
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
				session_end_snapshot(end_snapshot == 1 ?
						"session-end-before-power" : "session-end-before-halt");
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
	int rc = ps5wl_core_ctl(LKL_CTL_STATE, &args);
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

void ps5wl_session_diag_request(void) {
	/* A contended producer drops this tick rather than waiting on a
	 * diagnostics mutex in the compositor's event loop. */
	if (pthread_mutex_trylock(&guest_diag.mutex) != 0)
		return;
	if (guest_diag.running && !guest_diag.stop && !guest_diag.busy &&
			!guest_diag.pending && ps5wl_session_log_ready()) {
		guest_diag.pending = true;
		pthread_cond_signal(&guest_diag.ready);
	} else {
		guest_diag.dropped++;
	}
	pthread_mutex_unlock(&guest_diag.mutex);
}

static void guest_diag_end_snapshot(unsigned kind) {
	if (pthread_mutex_trylock(&guest_diag.mutex) != 0) {
		wlr_log(WLR_INFO, "guest-process: end snapshot skipped (diagnostics queue contended)");
		return;
	}
	if (!guest_diag.running) {
		pthread_mutex_unlock(&guest_diag.mutex);
		/* Host fake: direct session tests intentionally have no worker. */
		session_end_snapshot(kind == 1 ? "session-end-before-power" : "session-end-before-halt");
		return;
	}
	if (!guest_diag.stop && !guest_diag.busy && !guest_diag.pending && !guest_diag.end_snapshot) {
		guest_diag.end_snapshot = kind;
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
#ifndef PS5WL_BOOT_RECIPE_TEST
	/* Once the sampler stops, an established mapping baseline cannot be
	 * trusted for future native allocations in a plain compositor. */
	ps5wl_gpu_budget_flexible_sample(false, 0, 0, 0, 0);
#endif
	pthread_mutex_lock(&guest_diag.mutex);
	guest_diag.running = false;
	wlr_log(WLR_INFO, "guest-console: diagnostics worker stopped skipped_ticks=%u",
			guest_diag.dropped);
	pthread_mutex_unlock(&guest_diag.mutex);
	return 0;
}

void ps5wl_session_diag_cleanup(void) {
	/* Main-loop-only: remove its fd source after the session worker has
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

	(void)ctx;
	guest_log_cursor = 0;
	guest_log_polls = 0;
	gpu_stats_polls = 0;
	net_probe_pid = 0;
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
	wlr_log(WLR_INFO, "session: ml_attach complete; binding core to pid=%d", getpid());
	rax = ml_dispatch(2 /* hello */, (uint64_t)KERNEL_ADDRESS_TEXT_BASE,
			STAGE_CONTROL | ((uint64_t)(STAGE_FLAG_ATTACH | STAGE_FLAG_BIND) << 20), (uint64_t)KERNEL_ADDRESS_DATA_BASE,
			(uint64_t)getpid(), CORE_ARG_MAGIC, &rdx, &carry);
	if (carry || (rdx >> 48) != 0x5035 || (rdx & 0xffffff)) {
		wlr_log(WLR_ERROR, "session: core attach refused: rax=0x%llx rdx=0x%llx carry=%u",
				(unsigned long long)rax, (unsigned long long)rdx, carry);
		(void)ml_detach();      /* the core did not take the vector: the library's own attachment goes */
		return -EIO;
	}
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
#if defined(PS5WL_DONATION_WINDOWED)
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
#define PS5WL_MAP_FIXED 0x10
#endif

static int sce_alloc(size_t len, size_t align, int64_t *phys) {
	return sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, align, PS5WL_DMEM_TYPE_CPU, phys);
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

#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
/*
 * GPU balloon (docs/PS5_GPU_BALLOON.md in the core tree): guest RAM the Linux guest lends back to the GPU, so there is no fixed split between the guest
 * and gpud/RADV/Venus.  The lifecycle follows the guest's: CONFIG before BOOT (the core adds the device only when enabled), the arena starts after BOOT,
 * stops after HALT (the core dropped every lent window; nothing is returned to it), and the donation is never released to the SDK while a consumer
 * can still map a lent range.
 */
static bool balloon_configured;
static bool balloon_started;
static uint64_t balloon_retained_bytes;      /* arena bytes still allocated at HALT: gpud/RADV may still map them */

static void balloon_log(const char *fmt, ...) {
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	wlr_log(WLR_INFO, "%s", line);
}

/* BOOT is next: ask the core for the balloon device.  An older core (-ENOSYS) boots as before, without. */
static void balloon_configure(void) {
	struct ps5wl_balloon_cfg cfg = {
		.floor_bytes = (uint64_t)PS5WL_BALLOON_FLOOR_MIB << 20, .contig = 1, .log = balloon_log, .ctl = ps5wl_core_ctl,
	};
	int rc = ps5wl_balloon_configure(&cfg);
	balloon_configured = rc == 0;
	if (rc)
		wlr_log(WLR_INFO, "session: balloon unavailable rc=%d: the GPU keeps the SDK's direct memory only", rc);
}

static void balloon_budget_refresh(void) {
#ifndef PS5WL_BOOT_RECIPE_TEST
	struct ps5wl_dmem_stats st;
	if (!__atomic_load_n(&balloon_started, __ATOMIC_ACQUIRE)) return;
	ps5wl_dmem_stats_get(&st);
	ps5wl_gpu_budget_set_balloon(ps5wl_balloon_capacity(), st.used_bytes);
	/* An event log, not a poll: one line when the amount lent to the GPU moved by 128 MiB since the last line. */
	static uint64_t logged_lent;
	if (st.lent_bytes + (128ull << 20) <= logged_lent || st.lent_bytes >= logged_lent + (128ull << 20)) {
		logged_lent = st.lent_bytes;
		wlr_log(WLR_INFO, "session: balloon lent=%llu MiB used=%llu MiB idle=%llu MiB get_windows=%llu put_windows=%llu reclaim_windows=%llu get_failures=%llu dead=%d",
				(unsigned long long)(st.lent_bytes >> 20), (unsigned long long)(st.used_bytes >> 20), (unsigned long long)(st.idle_bytes >> 20),
				(unsigned long long)st.get_windows, (unsigned long long)st.put_windows, (unsigned long long)st.reclaim_windows,
				(unsigned long long)st.get_failures, (int)st.dead);
	}
#endif
}

/* BOOT succeeded: the arena over the donation's extents (guest RAM order); the budget gets its headroom. */
static void balloon_start(void) {
	struct ps5wl_dmem_ext ext[PS5WL_DONATE_MAX_RUNS];
	unsigned i;
	if (!balloon_configured || donation.n == 0 || donation.n > PS5WL_DONATE_MAX_RUNS)
		return;
	for (i = 0; i < donation.n; i++) {
		ext[i].phys = (uint64_t)donation.ext[i].phys;
		ext[i].len = donation.ext[i].len;
	}
	int rc = ps5wl_balloon_start(ext, donation.n, donation.total - ((uint64_t)PS5WL_BOOT_RESERVE_MIB << 20));
	if (rc) {
		wlr_log(WLR_ERROR, "session: balloon arena did not start rc=%d: the GPU keeps the SDK's direct memory only", rc);
		return;
	}
	__atomic_store_n(&balloon_started, true, __ATOMIC_RELEASE);
	balloon_budget_refresh();
	wlr_log(WLR_INFO, "session: balloon %s, capacity %llu MiB over the SDK's direct memory",
			ps5wl_balloon_active() ? "active" : "in SDK fallback", (unsigned long long)(ps5wl_balloon_capacity() >> 20));
}

/* HALT returned: the core dropped every lent window.  Remember what gpud/RADV may still map, stop the arena (nothing is PUT). */
static void balloon_halted(void) {
	struct ps5wl_dmem_stats st;
	if (!balloon_started) return;
	ps5wl_dmem_stats_get(&st);
	balloon_retained_bytes = st.used_bytes;
	__atomic_store_n(&balloon_started, false, __ATOMIC_RELEASE);
	ps5wl_balloon_stop();
#ifndef PS5WL_BOOT_RECIPE_TEST
	ps5wl_gpu_budget_set_balloon(0, 0);
#endif
	wlr_log(WLR_INFO, "session: balloon stopped after HALT; %llu KiB of lent memory still allocated to gpud",
			(unsigned long long)(balloon_retained_bytes >> 10));
}
#endif
#if defined(PS5WL_VENUS_DIRECT_POOL) && PS5WL_VENUS_DIRECT_POOL
static uint64_t venus_pool_handle;
static size_t venus_pool_budget_bytes;
static bool venus_pool_registered;

static void venus_pool_log(const char *fmt, ...) {
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	wlr_log(WLR_INFO, "venus-pool: %s", line);
}

/* Core side of the pool's on-demand chunks (ps5wl_venus_set_ops): EXPORT/RELEASE of a range of THIS process, any thread. */
static int venus_chunk_export(void *address, size_t length, uint64_t *handle) {
	struct lkl_ctl_dmempool_args pool = {
		.size = sizeof(pool), .cmd = LKL_DMEMPOOL_EXPORT,
		.va = (lkl_u64)(uintptr_t)address, .len = length
	};
	int rc = ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &pool);
	venus_pool_log("core export (grow) rc=%d va=%p size=%zu handle=0x%llx runs=%u pool_bytes=%llu pools=%u why=%u why_va=0x%llx",
			rc, address, length, (unsigned long long)pool.handle, pool.nruns,
			(unsigned long long)pool.pool_bytes, pool.npools, pool.why, (unsigned long long)pool.why_va);
	if (rc) return rc;
	*handle = pool.handle;
	return *handle ? 0 : -EPROTO;
}

static int venus_chunk_release(uint64_t handle) {
	struct lkl_ctl_dmempool_args pool = {
		.size = sizeof(pool), .cmd = LKL_DMEMPOOL_RELEASE, .handle = handle
	};
	int rc = ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &pool);
	if (rc && rc != -ENOENT)
		venus_pool_log("core release (trim) rc=%d handle=0x%llx slots=%u pools=%u",
				rc, (unsigned long long)handle, pool.nslots, pool.npools);
	return rc == -ENOENT ? 0 : rc;
}

#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
/* A grown chunk is a run of guest RAM the guest lent (the arena waits up to 1.5 s for the guest to inflate). */
static int venus_chunk_dmem_alloc(size_t length, size_t alignment, int64_t *physical) {
	uint64_t dmem = 0;
	int rc = ps5wl_balloon_alloc(length, alignment, 1500, &dmem);
	if (rc) return rc;
	*physical = (int64_t)dmem;
	return 0;
}
static int venus_chunk_dmem_free(int64_t physical, size_t length) {
	return ps5wl_balloon_free((uint64_t)physical, length);
}
#endif

static const struct ps5wl_venus_ops venus_chunk_ops = {
	.export_range = venus_chunk_export,
	.release_range = venus_chunk_release,
#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
	.dmem_alloc = venus_chunk_dmem_alloc,
	.dmem_free = venus_chunk_dmem_free,
#endif
};

static int venus_pool_export(void) {
	int64_t start = -1;
	size_t available = 0;
	const int64_t end = sceKernelGetDirectMemorySize();
	const uint64_t gib = UINT64_C(1) << 30;
	int rc = end > (int64_t)gib ?
		sceKernelAvailableDirectMemorySize((int64_t)gib, end, (size_t)gib,
				&start, &available) : -1;
	size_t donation_bytes = (size_t)PS5WL_DONATE_MIB << 20;
	if (donation_bytes > available)
		donation_bytes = available & ~((size_t)gib - 1);
	venus_pool_log("upper guest budget rc=0x%x start=0x%llx largest=%zu requested_donation=%zu",
			rc, (unsigned long long)start, available, donation_bytes);
	if (rc || start < (int64_t)gib || donation_bytes < 2 * gib)
		return -ENOMEM;
	/* A clean pool refusal keeps the existing SHM route; an SDK
	 * unmap/release failure MUST NOT boot with physical pages still owned
	 * but unregistered. A top-end 512 MiB pool leaves the 8 GiB donor whole,
	 * keeps at least a GiB of high direct memory and the low RADV floor. */
	/* Charge physical pool capacity before its SDK allocation, not when a
	 * guest later suballocates already-owned direct pages. */
	const size_t pool_budget = (size_t)PS5WL_VENUS_POOL_MIB << 20;
	int admission = ps5wl_gpu_budget_reserve(PS5WL_GPU_BUDGET_VENUS_POOL, pool_budget);
	if (admission) {
		venus_pool_log("native GPU budget refused Venus direct pool size=%zu status=%d fallback=shm",
				pool_budget, admission);
		return 0;
	}
	venus_pool_budget_bytes = pool_budget;
	rc = ps5wl_venus_prepare(pool_budget, donation_bytes, venus_pool_log);
	if (rc == -ENOMEM) {
		ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_POOL, venus_pool_budget_bytes);
		venus_pool_budget_bytes = 0;
		venus_pool_log("pool reservation refused without retained pages; using existing SHM path");
		return 0;
	}
	if (rc) return rc;
	void *address = NULL;
	size_t length = 0;
	rc = ps5wl_venus_mapping(&address, &length);
	if (rc) return rc;
	if (length > venus_pool_budget_bytes) return -EPROTO;
	if (length < venus_pool_budget_bytes) {
		ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_POOL,
				venus_pool_budget_bytes - length);
		venus_pool_budget_bytes = length;
	}
	struct lkl_ctl_dmempool_args pool = {
		.size = sizeof(pool), .cmd = LKL_DMEMPOOL_EXPORT,
		.va = (lkl_u64)(uintptr_t)address, .len = length
	};
	rc = ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &pool);
	venus_pool_log("core export rc=%d va=%p size=%zu handle=0x%llx runs=%u pool_bytes=%llu why=%u why_va=0x%llx",
			rc, address, length, (unsigned long long)pool.handle,
			pool.nruns, (unsigned long long)pool.pool_bytes, pool.why,
			(unsigned long long)pool.why_va);
	if (rc) return rc;
	venus_pool_handle = pool.handle; /* Keep a successful export for HALT rollback. */
	if (!venus_pool_handle) return -EPROTO;
	rc = ps5wl_venus_register(venus_pool_handle);
	if (!rc) {
		venus_pool_registered = true;
		ps5wl_venus_set_ops(&venus_chunk_ops);   /* from here a request that fits no chunk grows the pool */
	}
	return rc;
}

static int venus_pool_release_core(void) {
	if (!venus_pool_handle) return 0;
	struct lkl_ctl_dmempool_args pool = {
		.size = sizeof(pool), .cmd = LKL_DMEMPOOL_RELEASE,
		.handle = venus_pool_handle
	};
	int rc = ps5wl_core_ctl(LKL_CTL_DMEMPOOL, &pool);
	/* HALT of a booted core already drops every pool; an unbooted core
	 * instead keeps it until this explicit RELEASE. Both are successful. */
	venus_pool_log("core release after HALT rc=%d handle=0x%llx slots=%u pools=%u",
			rc, (unsigned long long)venus_pool_handle, pool.nslots, pool.npools);
	return rc == -ENOENT ? 0 : rc;
}

/* HALT already succeeded: a failing pool RELEASE must not turn it into a refusal (the session would retry
 * a HALT that the core has completed). Bounded: three attempts 100 ms apart, then log and report HALT's
 * success; the gpud stop path unregisters the pool afterwards (ps5wl_session_venus_release). */
static int venus_pool_release_core_bounded(void) {
	const struct timespec pause = { .tv_nsec = 100000000 };
	int rc = 0;
	for (unsigned attempt = 1; attempt <= 3; attempt++) {
		rc = venus_pool_release_core();
		if (!rc) return 0;
		wlr_log(WLR_ERROR, "session: Venus pool core release after HALT failed rc=%d attempt=%u/3", rc, attempt);
		if (attempt < 3)
			nanosleep(&pause, NULL);
	}
	wlr_log(WLR_ERROR, "session: Venus pool core release still failing rc=%d after 3 attempts; HALT itself succeeded, reporting HALT success (the gpud stop path unregisters the pool)", rc);
	return 0;
}

int ps5wl_session_venus_release(void) {
	size_t length = 0, free_bytes = 0;
	if (ps5wl_venus_capacity(&length, &free_bytes) == -ENODEV)
		return 0;
	if (!venus_guest_halted) return -EBUSY;
	/* Called only after successful guest HALT and a completed GPUD worker
	 * drain: the core has removed every guest slot, including stale peer-EOF
	 * mappings. Return quarantined slices before unregistering the pool. */
	ps5wl_gpud_virgl_pool_release_after_halt();
	if (venus_pool_registered) {
		ps5wl_venus_set_ops(NULL);
		int rc = ps5wl_venus_unregister(venus_pool_handle);
		if (rc) return rc;
		venus_pool_registered = false;
	}
	int rc = ps5wl_venus_release(true);
	if (!rc) {
		if (venus_pool_budget_bytes) {
			ps5wl_gpu_budget_release(PS5WL_GPU_BUDGET_VENUS_POOL, venus_pool_budget_bytes);
			venus_pool_budget_bytes = 0;
		}
		venus_pool_handle = 0;
		venus_guest_halted = false;
	}
	return rc;
}
#endif


static int ps5_donate_ram(void *ctx) {
	int rc;

#if defined(PS5WL_VENUS_DIRECT_POOL) && PS5WL_VENUS_DIRECT_POOL
	/* BIND completed in attach; export the physical pool before allocating
	 * or donating guest RAM so no GPUD worker calls an SDK memory allocator. */
	rc = venus_pool_export();
	if (rc) return rc;
#endif
	(void)ctx;
	wlr_log(WLR_INFO, "session: allocating up to %u MiB donation in %u MiB extents (%s VA)",
			(unsigned)PS5WL_DONATE_MIB, (unsigned)PS5WL_DONATE_EXTENT_MIB,
#if defined(PS5WL_DONATION_WINDOWED)
			"reused window");
	rc = ps5wl_donation_alloc_window(&donate_ops, &donation, PS5WL_DONATE_MIB, PS5WL_DONATE_EXTENT_MIB);
#elif defined(PS5WL_DONATE_ADAPTIVE) && PS5WL_DONATE_ADAPTIVE
			"mapped extents; adaptive whole GiB");
	size_t available = 0;
	int64_t start = -1;
	unsigned target = PS5WL_DONATE_MIB / 1024;
	const int query_rc = sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(),
			1ull << 30, &start, &available);
	if (query_rc == 0) {
		unsigned n = available / (1ull << 30);
		if (n < target)
			target = n;
	}
	wlr_log(WLR_INFO, "session: whole-GiB direct-memory query rc=0x%x start=0x%llx available=%zu MiB; target=%u GiB",
			(unsigned)query_rc, (unsigned long long)(uint64_t)start,
			available >> 20, target);
	if (target < 2) {
		wlr_log(WLR_ERROR, "session: adaptive donor needs at least two whole contiguous GiB and 192 MiB reserve");
		return -ENOMEM;
	}
	for (; target >= 2; target--) {
		rc = ps5wl_donation_alloc(&donate_ops, &donation, target * 1024, 1024);
		if (rc == 0)
			break; /* each GiB is aligned/contiguous; nothing donated yet */
		if (rc != -ENOMEM)
			return rc;
		if (target > 2)
			wlr_log(WLR_INFO, "session: %u GiB allocation failed before DONATE; all extents released, retrying %u GiB",
					target, target - 1);
	}
	if (rc != 0) {
		wlr_log(WLR_ERROR, "session: cannot retain two contiguous whole GiB; refusing guest BOOT");
		return rc;
	}
	if (donation.total <= (uint64_t)(PS5WL_BOOT_RESERVE_MIB + 16) << 20) {
		wlr_log(WLR_ERROR, "session: donated RAM cannot leave %u MiB BOOT reserve; releasing all extents",
				(unsigned)PS5WL_BOOT_RESERVE_MIB);
		(void)ps5wl_donation_release(&donate_ops, &donation);
		return -ENOMEM;
	}
	wlr_log(WLR_INFO, "session: adaptive donor retained %u contiguous whole GiB; BOOT %llu MiB with %u MiB hosted PT reserve",
			donation.n, (unsigned long long)(donation.total >> 20) - PS5WL_BOOT_RESERVE_MIB,
			(unsigned)PS5WL_BOOT_RESERVE_MIB);
#else
			"mapped extents");
	rc = ps5wl_donation_alloc(&donate_ops, &donation, PS5WL_DONATE_MIB, PS5WL_DONATE_EXTENT_MIB);
#endif
	if (rc < 0)
		return rc;
#if defined(PS5WL_DONATION_DMAP)
	rc = ps5wl_donation_donate_ex(&donate_ops, &donation, LKL_RAM_F_DMAP);
#else
	rc = ps5wl_donation_donate_ex(&donate_ops, &donation, LKL_RAM_F_KLEAVES);
#endif
	if (!rc) {
		int64_t free_start = -1;
#if !defined(PS5WL_BOOT_RECIPE_TEST) && !PS5WL_VIDEOOUT_ONLY
		struct ps5wl_gpu_budget_snapshot direct_before = {0};
		ps5wl_gpu_budget_snapshot(&direct_before);
#endif
		size_t largest_free = 0;
		int64_t pool = sceKernelGetDirectMemorySize();
		int free_rc = sceKernelAvailableDirectMemorySize(0, pool, 16384,
				&free_start, &largest_free);
		wlr_log(WLR_INFO, "session: post-donation direct largest-free rc=0x%x start=0x%llx bytes=%zu MiB=%zu donor_mib=%llu boot_mib=%llu",
				free_rc, (unsigned long long)free_start, largest_free,
				largest_free >> 20, (unsigned long long)(donation.total >> 20),
				(unsigned long long)(donation.total >> 20) - PS5WL_BOOT_RESERVE_MIB);
#if !defined(PS5WL_BOOT_RECIPE_TEST) && !PS5WL_VIDEOOUT_ONLY
		/* The largest measured free extent is a conservative available
		 * capacity; subtract the system reserve and add tracked live once. */
		if (free_rc || largest_free <= ((size_t)PS5WL_GPU_DIRECT_RESERVE_MIB << 20)) {
			wlr_log(WLR_ERROR, "session: cannot establish post-donation GPU direct reserve rc=0x%x free=%zu reserve_mib=%u",
					free_rc, largest_free, (unsigned)PS5WL_GPU_DIRECT_RESERVE_MIB);
			return -ENOMEM;
		}
		int budget_rc = ps5wl_gpu_budget_direct_free(
				largest_free, direct_before.direct_live_bytes);
		if (budget_rc) {
			wlr_log(WLR_ERROR, "session: post-donation GPU direct budget unavailable rc=%d", budget_rc);
			return -budget_rc;
		}
#endif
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
#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
	if (balloon_retained_bytes) {
		/* gpud/RADV still map lent windows (they are unmapped after the gpud drain, after this point): releasing the extents under them
		 * would pull the pages from live mappings.  The memory is this process's until the native exit reclaims it, exactly like the
		 * other drain-refused paths. */
		wlr_log(WLR_INFO, "session: donated memory kept until process exit: %llu KiB of it is still allocated to gpud",
				(unsigned long long)(balloon_retained_bytes >> 10));
		return rc;
	}
#endif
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

static int ps5_boot(void *ctx) {
	(void)ctx;
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
	/* BOOT reserves the guest frame table INSIDE the blocking syscall, so
	 * pre-BOOT MAP always returns ENXIO. Run QUERY -> one-frame selftest ->
	 * QUIESCE_ARM on another thread concurrently with BOOT. The core waits
	 * for gpud GET_PARAM(0x10A1) BEFORE exposing virgl to the guest; there
	 * is never a software-GL fallback or a preflight on the main loop. */
	bool rammap_started = false;
	if (ps5wl_session_virgl_enabled()) {
		uint64_t guest_ram_bytes = 0;
		int preflight_rc = ps5wl_session_guest_ram_bytes(
			(unsigned)(donation.total >> 20), &guest_ram_bytes);
		if (!preflight_rc)
			preflight_rc = ps5wl_session_rammap_begin(guest_ram_bytes);
		if (!preflight_rc) {
			/* 2D (dumb) scanouts: SDK views of the donated pages. A refusal
			 * leaves 0x10A4 at 1 (3D only): 2D shows no output, never a copy. */
			int dumb_rc = ps5wl_session_dumb_begin(&donation, guest_ram_bytes);
			if (dumb_rc)
				wlr_log(WLR_ERROR, "session: 2D scanout windows unavailable rc=%d; 2D clients show no output", dumb_rc);
		}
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
	bool rammap_started = false;
#endif
	ps5_guest_clock_set_origin(0);
	/* Arm on the diagnostics worker before the BOOT syscall can emit its
	 * first ledger line. This worker already owns the LOG_READ cursor. */
	pthread_mutex_lock(&guest_diag.mutex);
	if (guest_diag.running) {
		guest_diag.ledger_pending = true;
		guest_diag.ledger_returned = guest_diag.ledger_cancelled = false;
		pthread_cond_signal(&guest_diag.ready);
	}
	pthread_mutex_unlock(&guest_diag.mutex);
#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
	balloon_configure();
#endif
	wlr_log(WLR_INFO, "session: BOOT begin%s",
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
			" with donated RAM");
	int rc = ps5wl_session_boot_core((unsigned)(donation.total >> 20));
#else
			" without donation");
	int rc = ps5wl_session_boot_core(0);
#endif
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
#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
	balloon_start();
#endif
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
				ps5_guest_clock_set_origin(core.guest_clock_origin_ns);
				fastpath_snapshot_log(&core);
				wlr_log(WLR_INFO, "session: guest clock origin=%llu ns (host CLOCK_MONOTONIC)",
						(unsigned long long)core.guest_clock_origin_ns);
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
		guest_diag_end_snapshot(1);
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

	if ((kind != LKL_INPUT_TOUCHPAD && kind != LKL_INPUT_GAMEPAD && kind != LKL_INPUT_MOUSE) ||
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
	case LKL_STATE_DEAD:
	case LKL_STATE_SEALED:
		return PS5WL_GUEST_STOPPED;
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
	wlr_log(WLR_INFO, "session: awaiting watchdog BOOT HALT before orderly HALT");
	ps5_safety_wait_boot_halt(); /* never exit or release donation during a BOOT worker/watchdog HALT */
	wlr_log(WLR_INFO, "session: watchdog BOOT HALT finished; queuing pre-HALT diagnostic snapshot");
	guest_diag_end_snapshot(2);
	wlr_log(WLR_INFO, "session: pre-HALT snapshot queued/skipped; HALT budget=%u ms", timeout_ms);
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
#if defined(PS5WL_BALLOON) && PS5WL_BALLOON
			balloon_halted();
#endif
#if defined(PS5WL_VENUS_DIRECT_POOL) && PS5WL_VENUS_DIRECT_POOL
			__atomic_store_n(&venus_guest_halted, true, __ATOMIC_RELEASE);
			return venus_pool_release_core_bounded();
#else
			return 0;
#endif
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
