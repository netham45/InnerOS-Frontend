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
#include "backend/ps5/pad_events.h"
#include "backend/ps5/guest_clock.h"

#include <errno.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <stdatomic.h>
#include <wlr/util/log.h>

#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"
#include "ml_lib.h"
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
#include "ps5wl_donate.h"
#endif

#define CORE_ARG_MAGIC 0x3145524f434c4b4cULL    /* "LKLCORE1" */
#define STAGE_CONTROL 5u
#define STAGE_FLAG_ATTACH 0x80u                 /* rdx = stage | MiB << 8 | flags << 20 (Ps5Core ps5_abi.h) */
#define STAGE_FLAG_BIND 0x100u                  /* the core stops the guest when this process exits */
#define KEY_POWER_CODE 116
#define EV_KEY_TYPE 1

/* Supplied by the core owner's boot recipe; returns 0 or a negative errno. */
int ps5wl_session_boot_core(unsigned donated_mib);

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
#if PS5WL_PROFILE
/* Running capture counters are owned by the compositor main loop only. */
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
	gpu_last_requests_valid = false;
	gpu_last_stall_snapshot_poll = 0;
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
			if (a.out_len == 0)
				break;
			wlr_log(WLR_INFO, "guest-process: %.*s", (int)a.out_len, buf);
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
		"case \"$comm\" in Xorg|kwin_x11|plasmashell|konsole) ;; *) continue;; esac; "
		"p=${f#/proc/}; p=${p%/comm}; "
		"w=; IFS= read -r w < \"/proc/$p/wchan\" || [ -n \"$w\" ] || w=unavailable; "
		"s=$(/usr/bin/awk '$1==\"State:\" {print $2;exit}' \"/proc/$p/status\" 2>/dev/null); "
		"printf 'guest-gpu-stall pid=%s comm=%s state=%s wchan=%.70s\\n' \"$p\" \"$comm\" \"$s\" \"$w\"; "
		"/usr/bin/head -4 \"/proc/$p/stack\" 2>/dev/null | "
		"/usr/bin/awk '{print \"guest-gpu-stall stack \" substr($0,1,250)}'; "
		"n=$((n+1)); [ \"$n\" -lt 12 ] || break; done; "
		"printf 'guest-gpu-stall summary matched=%s\\n' \"$n\"; "
		"/usr/bin/ps -eo pid=,stat=,wchan:30=,comm= | "
		"/usr/bin/awk '$2 ~ /^D/ && ++n<=16 "
		"{printf \"guest-gpu-stall blocked pid=%s state=%s wchan=%s comm=%s\\n\",$1,$2,$3,$4}'\0";
	(void)guest_snapshot("gpu-stall", "no-guest-requests", "/bin/sh",
		argv, sizeof(argv) - 1, 3);
}

static void guest_soft_renderer_sample(void) {
	/* One minute, one read-only process. All matches are per-PID (not per
	 * thread); the summary makes zero offenders distinguishable from a
	 * sampler that never ran. Keep each line within the console relay. */
	static const char argv[] = "/bin/sh\0-c\0"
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
		"END { for (p in seen) { scanned++; "
			"if (!(ll[p] || lv[p] || sw[p] || kms[p] || lvp[p])) continue; "
			"name=\"?\"; file=\"/proc/\" p \"/comm\"; "
			"if ((getline value < file)>0) name=substr(value,1,16); close(file); "
			"printf \"guest-soft-render pid=%s comm=%s llvmpipe=%u lavapipe=%u swrast=%u kms_swrast=%u lvp=%u\\n\", "
			"p,name,ll[p],lv[p],sw[p],kms[p],lvp[p]; offenders++ } "
			"printf \"guest-soft-render summary scanned=%u offenders=%u\\n\", scanned, offenders }' "
		"/proc/[0-9]*/maps /proc/[0-9]*/task/[0-9]*/comm 2>/dev/null\0";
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

void ps5wl_session_log_poll(void) {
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
		if (a.out_len == 0)
			break;
		ps5_safety_guest_printk();
		wlr_log(WLR_INFO, "guest-console: %.*s", (int)a.out_len, buf);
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
				"capset=%u threads=%u fds=%u frames=%u pending=%u snd_ctl=%llu snd_err=%llu snd_tx=%llu handshake_refused=%llu",
				gpu_stats_polls, rc,
				(unsigned long long)g->requests, (unsigned long long)g->resp_ok,
				(unsigned long long)g->resp_err, (unsigned long long)g->malformed,
				(unsigned long long)g->connects, (unsigned long long)g->connect_failures,
				(unsigned long long)g->io_errors, (unsigned long long)g->io_timeouts,
				(unsigned long long)g->socket_eof, (unsigned long long)g->ctx_lost,
				g->ctx_lost_live, (unsigned long long)g->stale_events,
				(unsigned long long)g->fences_failed, (unsigned long long)g->ctx_destroyed,
				g->capset_size, g->nthreads, g->native_fds, g->sc_frames,
				g->fences_pending,
				(unsigned long long)a.stats.snd.ctl_requests,
				(unsigned long long)a.stats.snd.ctl_errors,
				(unsigned long long)a.stats.snd.tx_buffers,
				(unsigned long long)a.gpu_handshake_refused);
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

static int ps5_donate_ram(void *ctx) {
	int rc;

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
	return ps5wl_donation_donate_ex(&donate_ops, &donation, LKL_RAM_F_DMAP);
#else
	return ps5wl_donation_donate_ex(&donate_ops, &donation, LKL_RAM_F_KLEAVES);
#endif
}

static int ps5_ram_return(void *ctx) {
	(void)ctx;
	wlr_log(WLR_INFO, "session: core RAM_RETURN begin");
	int rc = ps5wl_donation_return(&donate_ops, &donation); /* after HALT; -EBUSY retains still-owned RAM */
	wlr_log(rc < 0 ? WLR_ERROR : WLR_INFO, "session: core RAM_RETURN end rc=%d", rc);
	if (rc < 0)
		return rc;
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
	ps5_guest_clock_set_origin(0);
	wlr_log(WLR_INFO, "session: BOOT begin%s",
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
			" with donated RAM");
	int rc = ps5wl_session_boot_core((unsigned)(donation.total >> 20));
#else
			" without donation");
	int rc = ps5wl_session_boot_core(0);
#endif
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

static int ps5_power_button(void *ctx) {
	struct lkl_ctl_bridge_args args;
	int rc;

	(void)ctx;
	session_end_snapshot("session-end-before-power");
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

	if ((kind != LKL_INPUT_TOUCHPAD && kind != LKL_INPUT_GAMEPAD) ||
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
	wlr_log(WLR_INFO, "session: watchdog BOOT HALT finished; pre-HALT snapshot begin");
	session_end_snapshot("session-end-before-halt");
	wlr_log(WLR_INFO, "session: pre-HALT snapshot end; HALT budget=%u ms", timeout_ms);
	/* A HALT body can consume the entire budget. Retrying with its original
	 * timeout each time used to turn a bounded syscall into an infinite wait. */
	if (ps5_safety_grace != NULL)
		ps5_safety_grace(timeout_ms > UINT_MAX - 3000 ? UINT_MAX : timeout_ms + 3000);
	struct timespec start, now;
	if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
		return -errno;
	unsigned tries = 0;
	for (;;) {
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
			return -errno;
		int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
			(now.tv_nsec - start.tv_nsec) / 1000000;
		if (elapsed >= timeout_ms) {
			wlr_log(WLR_ERROR, "session: HALT budget exhausted after %u attempts", tries);
			return -EBUSY;
		}
		unsigned remaining = timeout_ms - (unsigned)elapsed;
		wlr_log(WLR_INFO, "session: HALT syscall begin attempt=%u timeout_ms=%u", tries + 1, remaining);
		int rc = ps5_halt_once(remaining);
		wlr_log(rc == 0 ? WLR_INFO : WLR_ERROR, "session: HALT syscall end attempt=%u rc=%d", ++tries, rc);
		if (rc == 0)
			return 0;
		if (rc != -EBUSY && rc != -ETIMEDOUT)
			return rc;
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
	if (guest_log_polls < 30)
		guest_log_polls = 30; /* a short-lived guest cannot start journalctl after HALT */
	wlr_log(WLR_INFO, "session: post-HALT guest log drain begin");
	ps5wl_session_log_poll(); /* capture shutdown printk before DETACH restores native syscalls */
	wlr_log(WLR_INFO, "session: post-HALT guest log drain end; core DETACH begin");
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
