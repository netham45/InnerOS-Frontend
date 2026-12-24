/*
 * The REAL PS5 session code path on the host: src/session.c + src/session_ps5.c + Ps5Mem's donation library (ps5/app/ps5wl_donate.c) + Ps5Core's BOOT recipe
 * (ps5/app/ps5wl_boot_core.c), against fakes of everything below them: the loader's ml_attach/ml_dispatch/ml_detach, the sce* direct-memory calls and the core's
 * syscall-210 control ops (a small model of the core: states, RAM table, BOOT/HALT/DETACH, the KEY_POWER virtio-input event).
 *
 * Built for 64 MiB, 3072 MiB (one fixed VA window), and no RAM donation by session_ps5.sh.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wayland-server-core.h>

#include "../src/session.h"
#include "../src/runtime.h"
#include "../src/session_ops.h"
#include "../src/backend/ps5/pad_events.h"
#include "../src/backend/ps5/guest_clock.h"
#include "lkl_core_abi.h"
#include "../src/guest_file_logs.h"
#include "lkl_bridge_abi.h"
#include "ml_lib.h"
#include "ps5wl_donate.h"
int ps5wl_session_boot_core(unsigned donated_mib);
int ps5wl_boot_test_edges(int first, int second, off_t size);
void ps5wl_session_test_core_text(const char *data, size_t len, _Bool reset);
uint64_t ps5wl_session_test_core_text_hash(size_t *bytes);

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", what, __LINE__); failures++; } } while (0)
#define QUARTET_REPORT(addr) \
	"fault_calls 0\nsigbus_erange 0\nsigbus_eopnotsupp 0\n" \
	"sigbus_enomem 0\nsigbus_eio 0\nsigbus_vm_fault 1\n" \
	"sigbus_last_addr " addr "\nsigbus_last_cause 4\n"
#define QUARTET_SHMEM_REPORT(addr) \
	"snapshot-file /proc/lkl_projection\n" QUARTET_REPORT(addr) \
	"snapshot-file /proc/lkl_shmem\nshmem_alloc_pages 7\n"

/* ---- the trace every fake appends to ---- */
static char trace[1024];
static void note(const char *what) {
	strncat(trace, what, sizeof(trace) - strlen(trace) - 1);
	strncat(trace, ",", sizeof(trace) - strlen(trace) - 1);
}

/* ---- HALT sequence recorder: ctl calls made by the thread that armed it (the HALT thread) ---- */
static pthread_t halt_seq_thread;
static atomic_int halt_seq_armed;
static char halt_seq[128];
static size_t halt_seq_len;
static int halt_hard_fail_remaining;
static unsigned halt_retry_override;
static void halt_seq_add(char what) {
	if (!atomic_load(&halt_seq_armed) || !pthread_equal(pthread_self(), halt_seq_thread)) return;
	if (halt_seq_len < sizeof(halt_seq) - 1) {
		halt_seq[halt_seq_len++] = what;
		halt_seq[halt_seq_len] = 0;
	}
	if (what == 'O') atomic_store(&halt_seq_armed, 0); /* HALT 0: later STATE calls belong to RAM_RETURN/DETACH */
}
static void halt_seq_begin(void) {
	halt_seq_len = 0;
	halt_seq[0] = 0;
	halt_seq_thread = pthread_self();
	atomic_store(&halt_seq_armed, 1);
}
/* session.c's weak delay seam between refused HALT rounds (default 1 s) */
unsigned ps5wl_session_halt_retry_ms(void) { return halt_retry_override ? halt_retry_override : 1000; }

/* ---- wlroots log stand-in ---- */
static int guest_log_messages, journal_log_messages, journal_spawn_calls, xorg_spawn_calls, game_log_spawn_calls;
static int quartet_spawn_calls, quartet_wait_calls, quartet_log_messages, quartet_status_messages, plasma_log_messages;
static int fbdev_spawn_calls, fbdev_wait_calls, fbdev_status_messages, fbdev_sent, last_snapshot_fbdev;
static int disk_journal_spawn_calls, disk_journal_wait_calls, last_snapshot_disk_journal;
static int disk_underlying_selected, disk_selected_original, disk_identity_mismatch, disk_open_failed;
static int disk_nullfs_selected, disk_content_matches;
static int sampler_spawn_calls, sampler_wait_calls, sampler_report_messages, sampler_lines_sent, memory_sample_messages;
static bool sampler_pending;
static int gpu_stall_spawn_calls, gpu_stall_wait_calls, last_snapshot_gpu_stall;
static uint64_t fake_gpu_requests = 1;
static uint32_t fake_gpu_frames;
static int input_spawn_calls, input_wait_calls, last_snapshot_input, pad_input_calls;
static int script_test_mode, script_greeter_ready, script_kwin_ready, script_plasma_ready, script_vkcube_ready;
static unsigned script_probes, script_input_events;
static char script_probe_name[32];
static struct lkl_input_event script_input[256];
static unsigned script_input_kind[256];
static int net_spawn_calls, net_wait_calls, net_pending_waits;
static int sigbus_log_enabled, sigbus_chunks_sent, login_log_enabled, login_chunks_sent;
static int console_sent, gpu_stats_messages;
static int profile_census_calls, profile_ext_calls, profile_perf_calls, profile_top_group;
static int pre_halt_probe, pre_halt_census_attempts, pre_halt_lease_calls, pre_halt_threads_calls;
static atomic_int core_origin_reads;
static int core_origin_delay, fastpath_lines, disk_fs_logs, disk_fd_logs;
static uint64_t core_origin_ns;
static uint64_t caller_origin_ns; /* the guest clock's origin on this process's CLOCK_MONOTONIC: not the core's */
static int profile_tail_calls, profile_graphics_tail_calls, profile_trace_calls, profile_trace_waits;
static char guest_log_line[256], journal_log_line[1024], quartet_last_line[1024], gpu_stats_line[1024];
static atomic_int ledger_test_mode, ledger_boot_ready, ledger_host_records, ledger_first_ms;
static struct timespec ledger_boot_at;
static int probe_during_boot, log_during_boot, journal_during_boot;
static atomic_int host_stall_reads[2], host_stall_disabled, host_stall_enabled;
static int force_high_fail;
static int64_t last_donor_search_start;
static int donor_high_selected, donor_fallback_selected;
void ps5_safety_guest_printk(void) {}
void ps5_safety_wait_boot_halt(void) {}
static unsigned direct_stats_lines;
static char direct_stats_last[160];
void _wlr_log(int importance, const char *fmt, ...) {
	(void)importance;
	if (!strcmp(fmt, "[%s:%d] %s")) {
		va_list telemetry_ap;
		va_start(telemetry_ap, fmt);
		(void)va_arg(telemetry_ap, const char *);
		(void)va_arg(telemetry_ap, int);
		const char *line = va_arg(telemetry_ap, const char *);
		if (!strncmp(line, "ps5: stats: ptguard ", 20) ||
				!strncmp(line, "ps5: stats: ptres ", 18)) {
			direct_stats_lines++;
			snprintf(direct_stats_last, sizeof(direct_stats_last), "%s", line);
		}
		va_end(telemetry_ap);
	}
	if (strstr(fmt, "session: donor range selected=")) {
		char line[512];
		va_list selected_ap;
		va_start(selected_ap, fmt);
		vsnprintf(line, sizeof(line), fmt, selected_ap);
		va_end(selected_ap);
		if (strstr(line, "selected=preferred >=4GiB"))
			donor_high_selected++;
		if (strstr(line, "selected=full-pool fallback"))
			donor_fallback_selected++;
		return;
	}
	if (strstr(fmt, "guest-console:") == NULL &&
			strstr(fmt, "guest-process:") == NULL &&
			strstr(fmt, "guest-gpu:") == NULL &&
			strstr(fmt, "guest-profile:") == NULL &&
			strstr(fmt, "session-fastpath:") == NULL &&
			strstr(fmt, "host-disk:") == NULL) return;
	va_list ap;
	va_start(ap, fmt);
	if (strstr(fmt, "guest-console:")) {
		vsnprintf(guest_log_line, sizeof(guest_log_line), fmt, ap);
		guest_log_messages++;
		if (atomic_load(&ledger_test_mode))
			atomic_fetch_add(&ledger_host_records, 1);
	} else if (strstr(fmt, "guest-gpu:")) {
		vsnprintf(gpu_stats_line, sizeof(gpu_stats_line), fmt, ap);
		gpu_stats_messages++;
	} else if (strstr(fmt, "guest-profile:")) {
		char profile_line[512];
		vsnprintf(profile_line, sizeof(profile_line), fmt, ap);
		if (strstr(profile_line, "blocked rank=1 n=2 comm=systemd syscall=7") &&
				strstr(profile_line, "sleep_pc=100,200,300"))
			profile_top_group++;
	} else if (strstr(fmt, "session-fastpath:")) {
		char line[512];
		vsnprintf(line, sizeof(line), fmt, ap);
		if (strstr(line, "flags=0x653 raw_enabled=1 hits=17") ||
				strstr(line, "ident_enabled=1 ident_calls=41,"))
			fastpath_lines++;
	} else if (strstr(fmt, "host-disk:")) {
		char line[512];
		vsnprintf(line, sizeof(line), fmt, ap);
		if (strstr(line, "host-disk: file fs type="))
			disk_fs_logs++;
		if (strstr(line, "host-disk: file open_flags=") && strstr(line, " blocks512="))
			disk_fd_logs++;
		if (strstr(line, "host-disk: selected path=")) {
			if (strstr(line, "underlying=1"))
				disk_underlying_selected++;
			else
				disk_selected_original++;
		}
		if (strstr(line, "host-disk: underlying identity rejected"))
			disk_identity_mismatch++;
		if (strstr(line, "host-disk: underlying read-only open failed"))
			disk_open_failed++;
		if (strstr(line, "host-disk: underlying identity accepted route=verified-nullfs"))
			disk_nullfs_selected++;
		if (strstr(line, "host-disk: underlying content match first="))
			disk_content_matches++;
	} else {
		vsnprintf(journal_log_line, sizeof(journal_log_line), fmt, ap);
		journal_log_messages++;
		if (strstr(journal_log_line, "Plasma Wayland started"))
			plasma_log_messages++;
		{	/* The guest-text forwarder (guest_log.h) logs a snapshot report LINE BY LINE; the checks below compare the whole unabridged quartet/shmem report, so
			 * rebuild it here: from its first line ("snapshot-file /proc/lkl_projection") to its last ("shmem_alloc_pages"), each line newline-terminated. */
			static int acc_active;
			const char *body = strstr(journal_log_line, "guest-process: ");
			if (body != NULL && strstr(body, "guest-process: snapshot-file /proc/lkl_projection") == body) {
				acc_active = 1;
				quartet_last_line[0] = 0;
			}
			if (acc_active && body != NULL) {
				size_t have = strlen(quartet_last_line);
				snprintf(quartet_last_line + have, sizeof(quartet_last_line) - have, "%s%s\n", have ? body + strlen("guest-process: ") : body, "");
				if (strstr(body, "shmem_alloc_pages"))
					acc_active = 0;
			}
			if (strstr(journal_log_line, "fault_calls 0"))
				quartet_log_messages++;
		}
		if (strstr(journal_log_line, "quartet-shmem status=0"))
			quartet_status_messages++;
		if (strstr(journal_log_line, "fbdev-diagnostics status=0 vmalloc=0 graphics=2"))
			fbdev_status_messages++;
		if (strstr(journal_log_line, "guest-sample /proc/")) {
			sampler_report_messages++;
			if (strstr(journal_log_line, "guest-sample /proc/meminfo") ||
					strstr(journal_log_line, "guest-sample /proc/vmstat") ||
					strstr(journal_log_line, "guest-sample /proc/buddyinfo") ||
					strstr(journal_log_line, "guest-sample /proc/slabinfo"))
				memory_sample_messages++;
		}
	}
	va_end(ap);
}

/* The rate-limited guest text forwarder (guest_log.h: 80-line burst, 40 lines/s, repeats collapsed, 5 s echo window) runs on this clock instead of the wall clock: the test feeds
 * hundreds of lines in microseconds, which on the real clock exhausts the burst and drops the sampler reports it counts.  One second per call: a fresh bucket every feed. */
uint64_t ps5wl_session_text_clock_ms(void) { static uint64_t t; return t += 6000; }

/* ---- loader library fake ---- */
static int ml_attached, ml_attach_rc, ml_hello_bad;
static uint64_t fake_fw_table = 0xffff800000012340ULL;
int ml_attach(void) { note("ml_attach"); if (ml_attach_rc == 0) ml_attached = 1; return ml_attach_rc; }
uint64_t ml_fw_table_kernel(void) { note("ml_fw_table_kernel"); return fake_fw_table; }
uint64_t ml_dispatch(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t *rdx_out, unsigned char *carry) {
	const uint64_t stage = a2 & 0xff, flags = a2 >> 20;
	int ok = ml_attached && op == 2 && a1 == 0x1000 && a3 == fake_fw_table && a4 == (uint64_t)getpid() && a5 == 0x3145524f434c4b4cULL && stage == 5 &&
		(flags & 0x80) && (flags & 0x100);
	note(ok ? "hello(CONTROL|ATTACH|BIND)" : "hello(BAD)");
	*carry = 0;
	*rdx_out = ml_hello_bad ? 0 : 0x5035050505000000ULL;
	return 0;
}
int ml_detach(void) { note("ml_detach"); ml_attached = 0; return 0; }


/* ---- sce direct memory fake ---- */
static int64_t next_phys = 0x100000000LL;
static int allocated_extents, mapped_views;
static int alloc_fail, alloc_ceiling, alloc_calls, failed_allocs, pre_donate_releases;
static int window_reservations, donated_runs;
static int64_t fake_allocated_bytes;   /* what the fake allocator handed out: no longer free */
int32_t sceKernelAllocateDirectMemory(int64_t s, int64_t e, size_t len, size_t align, int type, int64_t *phys) {
	(void)e;
	last_donor_search_start = s;
	alloc_calls++;
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_EXTENT_MIB == 1024
	if (align != (2ull << 20) || !len || len > (1ull << 30) || (len & ((2ull << 20) - 1))) return -1;
#else
	(void)align;
#endif
	if (alloc_fail || type != 12 || (alloc_ceiling && allocated_extents >= alloc_ceiling) ||
			(force_high_fail && s >= (4ll << 30))) {
		failed_allocs++;
		return -1;
	}
	if (next_phys < s)
		next_phys = s;
	*phys = next_phys; next_phys += (int64_t)len; allocated_extents++; fake_allocated_bytes += (int64_t)len; note("sce_alloc");
	return 0;
}
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t len) { (void)start; if (failed_allocs && !donated_runs) pre_donate_releases++; allocated_extents--; fake_allocated_bytes -= (int64_t)len; note("sce_release"); return 0; }
int32_t sceKernelMapDirectMemory(void **address, size_t len, int prot, int flags, int64_t phys, size_t align) {
	(void)prot; (void)phys;
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_EXTENT_MIB == 1024
	(void)len;
	if (align != (2ull << 20)) return -1; /* physical GiB alignment does not imply VA alignment */
#else
	(void)align;
#endif
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 256 && PS5WL_DONATE_EXTENT_MIB != 1024
	(void)len;
	if (flags == 0x10) {
		if (mapped_views || window_reservations == 0 || *address == NULL) return -1;
		mapped_views++;
		return 0; /* replace our last reservation, preserving this VA */
	}
	if (flags) return -1;
	*address = aligned_alloc(16384, 16384); /* fake window, not 256 MiB of real host RAM */
#else
	if (flags) return -1;
	*address = aligned_alloc(16384,
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_EXTENT_MIB == 1024
			16384);
#else
			len);
#endif
#endif
	mapped_views++;
	return *address ? 0 : -1;
}
/* What the title's flexible memory gives the heap (alloc_site.c ps5wl_host_heap_flexible_bytes): 768 MiB leaves the heap's direct part 256 MiB, and the host's share
 * of the direct pool 544 MiB. */
#define FAKE_FLEXIBLE_MIB 768u
#define HOST_SHARE_MIB (PS5WL_HOST_FIXED_MIB + PS5WL_HOST_HEAP_MIB - FAKE_FLEXIBLE_MIB)
static uint64_t fake_flexible_bytes = (uint64_t)FAKE_FLEXIBLE_MIB << 20;
uint64_t ps5wl_host_heap_flexible_bytes(void) { return fake_flexible_bytes; }
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB >= 1024 && PS5WL_DONATE_EXTENT_MIB == 1024
/* The whole-GiB DMAP build donates the pool less the host's share (runtime.h): a pool of the build's size plus that share donates exactly the build's size. */
static int64_t fake_pool_bytes = ((int64_t)PS5WL_DONATE_MIB + HOST_SHARE_MIB) << 20;
#else
static int64_t fake_pool_bytes = 12ll << 30;
#endif
int64_t sceKernelGetDirectMemorySize(void) { return fake_pool_bytes; }
/* The host already holds [0, fake_free_start) of the pool; the rest less what the fake allocator handed out is one free run. */
static int64_t fake_free_start;
int32_t sceKernelAvailableDirectMemorySize(int64_t s, int64_t e, size_t align, int64_t *start, size_t *avail) {
	int64_t at = s > fake_free_start ? s : fake_free_start;
	if (align)
		at = (at + (int64_t)align - 1) & ~((int64_t)align - 1);
	if (at >= e || e - at - fake_allocated_bytes <= 0)
		return -1;
	*start = at;
	*avail = (size_t)(e - at - fake_allocated_bytes);
	return 0;
}
int32_t sceKernelMunmap(void *address, size_t len) { (void)len; free(address); mapped_views--; return 0; }
int32_t sceKernelReserveVirtualRange(void **address, size_t len, int flags, size_t align) {
	(void)len; (void)align;
	if (flags != 0x10 || *address == NULL || mapped_views != 1) return -1;
	mapped_views = 0;
	window_reservations++;
	return 0;
}

/* ---- the core ---- */
static enum lkl_state core_state;
static uint64_t donated_bytes;
static int boot_rc, donate_rc, stop_after_polls, polls, power_seen, detach_rc, halt_busy_remaining;
static const char *const *boot_log_chunks;
static unsigned boot_log_chunk_count;
static atomic_bool boot_log_ready;
static unsigned donated_flags;
static unsigned boot_ram_mib_seen, boot_gpu_flags_seen;
static atomic_bool pid1_exited;
/* Fake BOOT publishes guest frame availability then checks the gpud capability
 * before entering the guest. The real RAMMAP worker is tested separately. */
static int fake_rammap_arm_rc, rammap_begin_calls, rammap_arm_calls;
static int bridge_add_rc;
static int dumb_begin_calls, fake_dumb_rc, stacks_calls, fake_stacks_rc, fake_heap_rc;
static uint64_t held_heap_bytes;
/* The host's fixed parts, taken right after the donation (gpud's thread stacks, the process heap's direct budget). */
int ps5wl_gpud_reserve_stacks(void) {
	stacks_calls++;
	CHECK(donated_runs && core_state != LKL_STATE_RUNNING, "gpud's thread stacks are reserved after the donation, before BOOT");
	return fake_stacks_rc;
}
int ps5wl_host_heap_hold(uint64_t bytes) {
	held_heap_bytes = bytes;
	CHECK(donated_runs && core_state != LKL_STATE_RUNNING, "the heap's direct budget is held after the donation, before BOOT");
	return fake_heap_rc;
}
/* gpud's guest-page mapping backend: bound with the donation table after every donation, before BOOT, with or without virgl. */
int ps5wl_session_dumb_begin(const struct ps5wl_donation *d, uint64_t guest_ram_bytes) {
	dumb_begin_calls++;
	CHECK(d && d->n && d->donated && guest_ram_bytes && guest_ram_bytes <= d->total &&
			core_state != LKL_STATE_RUNNING, "guest-page mapping backend bound with the donated extents before BOOT");
	return fake_dumb_rc;
}
int ps5wl_session_rammap_begin(uint64_t guest_ram_bytes) {
	rammap_begin_calls++;
	CHECK(guest_ram_bytes && guest_ram_bytes <= donated_bytes &&
			core_state != LKL_STATE_RUNNING,
			"RAMMAP preflight starts after donation and before BOOT");
	note("RAMMAP_BEGIN");
	return 0;
}
int ps5wl_session_rammap_finish(bool boot_failed) {
	CHECK(rammap_begin_calls == 1 &&
			boot_failed == (fake_rammap_arm_rc != 0),
			"RAMMAP worker joined after the core BOOT gate");
	note("RAMMAP_JOIN");
	return fake_rammap_arm_rc;
}
static atomic_int slow_guest_spawn_ms, slow_guest_spawn_entered;

int ps5wl_core_ctl_raw(unsigned op, void *args) {
	switch (op) {
	case LKL_CTL_RAM: {
		struct lkl_ctl_ram_args *a = args;

		if (a->size < sizeof(*a)) return -EINVAL;
		if (a->cmd == LKL_RAM_DONATE) {
			unsigned i;

			note("RAM_DONATE");
			donated_flags = a->flags;
			if (a->flags != LKL_RAM_F_KLEAVES && a->flags != LKL_RAM_F_DMAP) return -EINVAL;
			if (donate_rc) { a->why = 7; return donate_rc; }
			if (core_state == LKL_STATE_RUNNING) return -EBUSY;
			for (i = 0; i < a->count; i++) donated_bytes += a->ext[i].len;
			a->donated = donated_bytes; a->nruns = (donated_runs += (int)a->count);
			return 0;
		}
		if (a->cmd == LKL_RAM_RETURN) {
			note("RAM_RETURN");
			if (core_state == LKL_STATE_RUNNING || core_state == LKL_STATE_HALTING) return -EBUSY;   /* never while a guest runs on it */
			donated_bytes = 0;
			donated_runs = 0;
			return 0;
		}
		if (a->cmd == LKL_RAM_QUERY) { a->donated = donated_bytes; a->nruns = donated_runs; return 0; }
		return -EINVAL;
	}
	case LKL_CTL_LOG_READ: {
		static const char line[] = "systemd[1]: Ubuntu 24.04 boot\n";
		static const char *const sigbus_chunks[] = {
			"[ 31.0] LKL SIG", "BUS: journalctl addr 0x1000 cause -5\n",
		};
		struct lkl_ctl_log_read_args *a = args;
		if (a->size != sizeof(*a) || a->buf_len < 512 ||
				(a->flags & ~LKL_LOG_READ_PF))
			return -EINVAL;
		if (a->flags & LKL_LOG_READ_PF) {
			static const char sample[] = "\npfb core w=1 n=1 AQ==\n";
			if (a->cursor > 1) a->cursor = 1;
			a->out_len = 0;
			a->out_lost_bytes = 0;
			if (a->cursor == 0) {
				memcpy(a->buf, sample, sizeof(sample) - 1);
				a->out_len = sizeof(sample) - 1;
				a->cursor = 1;
			}
			return 0;
		}
		if (a->buf_len != 512)
			return -EINVAL; /* ordinary 512-byte forwarding chunks */
		if (boot_log_chunks) {
			const unsigned head = atomic_load(&boot_log_ready) ? boot_log_chunk_count : 1;
			if (a->cursor > head) a->cursor = head;
			if (a->cursor < head) {
				const char *text = boot_log_chunks[a->cursor++];
				a->out_len = strlen(text);
				memcpy(a->buf, text, a->out_len);
			}
			return 0;
		}
		if (atomic_load(&ledger_test_mode)) {
			static const char *const lines[] = {
				"ps5: ledger start period=50ms window=3000ms\n",
				"ps5: ledger tick=0\n", "ps5: ledger tick=1\n",
				"ps5: ledger end ticks=", "2\n",
			};
			if (!atomic_load(&ledger_boot_ready) ||
					a->cursor >= sizeof(lines) / sizeof(lines[0]))
				return 0;
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			long elapsed_ms = (now.tv_sec - ledger_boot_at.tv_sec) * 1000 +
				(now.tv_nsec - ledger_boot_at.tv_nsec) / 1000000;
			if (a->cursor == 0)
				atomic_store(&ledger_first_ms, (int)elapsed_ms);
			if (elapsed_ms < (long)a->cursor * 50)
				return 0; /* one bounded ledger record per 50 ms tick */
			size_t len = strlen(lines[a->cursor]);
			memcpy(a->buf, lines[a->cursor], len);
			a->out_len = len;
			a->cursor++;
			return 0;
		}
		if (a->cursor == 0) {
			memcpy(a->buf, line, sizeof(line) - 1);
			a->out_len = sizeof(line) - 1;
			a->cursor = sizeof(line) - 1;
		} else if (sigbus_log_enabled && sigbus_chunks_sent < 2) {
			size_t n = strlen(sigbus_chunks[sigbus_chunks_sent]);
			memcpy(a->buf, sigbus_chunks[sigbus_chunks_sent++], n);
			a->out_len = n;
			a->cursor += n;
		}
		return 0;
	}
	case LKL_CTL_SPAWN: {
		int slow_ms = atomic_exchange(&slow_guest_spawn_ms, 0);
		if (slow_ms > 0) {
			atomic_store(&slow_guest_spawn_entered, 1);
			const struct timespec pause = {
				.tv_sec = slow_ms / 1000,
				.tv_nsec = (slow_ms % 1000) * 1000000L,
			};
			nanosleep(&pause, NULL);
		}
		struct lkl_ctl_spawn_args *a = args;
		if (a->size != sizeof(*a) || a->flags != LKL_SPAWN_F_CONSOLE)
			return -EINVAL;
		if (script_test_mode && strcmp(a->path, "/usr/bin/pgrep") == 0) {
			static const char prefix[] = "/usr/bin/pgrep\0-x\0";
			if (a->argc != 3 || a->argv_len < sizeof(prefix) ||
					memcmp(a->argv_buf, prefix, sizeof(prefix)-1)) return -EINVAL;
			const char *name = (const char *)a->argv_buf + sizeof(prefix)-1;
			size_t left = a->argv_len - sizeof(prefix)+1;
			if (strnlen(name, left) != left-1 || strlen(name) >= sizeof(script_probe_name))
				return -EINVAL;
			strcpy(script_probe_name, name);
			script_probes++;
			a->out_pid = 80;
			return 0;
		}
		static const char journal_argv[] = "/usr/bin/journalctl\0--boot\0--follow\0--no-pager\0"
			"--no-tail\0--output=short-monotonic\0";
		if (strcmp(a->path, "/usr/bin/journalctl") == 0) {
			if (a->argc != 6 || a->argv_len != sizeof(journal_argv) - 1 ||
					memcmp(a->argv_buf, journal_argv, sizeof(journal_argv) - 1) != 0)
				return -EINVAL;
			journal_spawn_calls++;
		} else if (strcmp(a->path, "/usr/bin/tail") == 0 && a->argc == 7) {
			const char *argv = a->argv_buf;
			const char *expected[] = {
				"/usr/bin/tail", "--follow=name", "--retry", "--lines=+1",
				"/var/log/Xorg.0.log", "/var/log/Xorg.0.log.old",
				"/var/log/sddm.log",
			};
			size_t at = 0;
			for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
				size_t len = strlen(expected[i]) + 1;
				if (at + len > a->argv_len || memcmp(argv + at, expected[i], len) != 0)
					return -EINVAL;
				at += len;
			}
			if (at != a->argv_len)
				return -EINVAL;
			xorg_spawn_calls++;
		} else if (strcmp(a->path, "/usr/bin/tail") == 0 && a->argc == 6) {
			static const char argv[] = "/usr/bin/tail\0--follow=name\0--retry\0"
				"--lines=+1\0/var/log/ps5wl-bench.log\0/var/log/ps5wl-trace.log\0";
			if (a->argv_len != sizeof(argv) - 1 ||
					memcmp(a->argv_buf, argv, sizeof(argv) - 1) != 0)
				return -EINVAL;
			profile_tail_calls++;
		} else if (strcmp(a->path, "/usr/bin/tail") == 0 && a->argc == 5) {
			static const char argv[] = "/usr/bin/tail\0--follow=name\0--retry\0"
				"--lines=0\0/home/ps5bench/ps5wl-graphics.log\0";
			if (a->argv_len != sizeof(argv) - 1 ||
					memcmp(a->argv_buf, argv, sizeof(argv) - 1) != 0)
				return -EINVAL;
			profile_graphics_tail_calls++;
		} else if (strcmp(a->path, "/usr/local/bin/ps5wl-trace") == 0 && a->argc == 1) {
			static const char argv[] = "/usr/local/bin/ps5wl-trace\0";
			if (core_state != LKL_STATE_RUNNING ||
					a->argv_len != sizeof(argv) - 1 ||
					memcmp(a->argv_buf, argv, sizeof(argv) - 1) != 0)
				return -EINVAL;
			profile_trace_calls++;
			a->out_pid = 44;
			return 0;
		} else if (strcmp(a->path, "/bin/sh") == 0 && a->argc == 3 &&
				a->argv_len == sizeof(guest_file_logs_argv) - 1 &&
				memcmp(a->argv_buf, guest_file_logs_argv, a->argv_len) == 0) {
			if (core_state != LKL_STATE_RUNNING || !journal_spawn_calls || !xorg_spawn_calls)
				return -EINVAL;
			game_log_spawn_calls++;
		} else if (strcmp(a->path, "/bin/sh") == 0 && a->argc == 3) {
			static const char quartet[] = "/bin/sh\0-c\0"
				"/usr/bin/awk 'FNR == 1 { printf \"snapshot-file %s\\n\", FILENAME } "
				"{ if (length($0) == 0) { print \"\"; next } "
				"for (i = 1; i <= length($0); i += 400) print substr($0, i, 400) }' "
				"/proc/lkl_projection /proc/lkl_shmem 2>&1; rc=$?; "
				"printf 'quartet-shmem status=%d\\n' \"$rc\"; exit \"$rc\"\0";
			static const char fbdev[] = "/bin/sh\0-c\0"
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
			static const char net_prefix[] = "/bin/sh\0-c\0";
			static const char disk_journal[] = "/bin/sh\0-c\0"
				"/usr/bin/dmesg 2>&1 | "
				"/usr/bin/grep -iE 'EXT4-fs|journal|recovery|I/O error|permission denied' | "
				"/usr/bin/head -80 | "
				"/usr/bin/awk '{ if (length($0) == 0) { print \"\"; next } "
				"for (i = 1; i <= length($0); i += 350) print substr($0, i, 350) }'\0";
			static const char gpu_stall_prefix[] = "/bin/sh\0-c\0";
			if (a->argv_len > sizeof(gpu_stall_prefix) &&
					memcmp(a->argv_buf, gpu_stall_prefix, sizeof(gpu_stall_prefix) - 1) == 0 &&
					strstr((const char *)a->argv_buf + sizeof(gpu_stall_prefix) - 1,
						"guest-gpu-stall pid=") != NULL) {
				const char *script = (const char *)a->argv_buf + sizeof(gpu_stall_prefix) - 1;
				size_t n = a->argv_len - sizeof(gpu_stall_prefix) + 1;
				if (strnlen(script, n) != n - 1 ||
						!strstr(script, "/proc/[0-9]*/comm") ||
						!strstr(script, "/proc/$p/wchan") ||
						!strstr(script, "|| [ -n \"$w\" ] || w=unavailable") ||
						!strstr(script, "/proc/$p/stack") ||
						!strstr(script, "ps -eLo tid=,stat=") ||
						!strstr(script, "blocked tid=%s") ||
						strstr(script, "++n<=16") || strstr(script, "sysrq-trigger"))
					return -EINVAL;
				gpu_stall_spawn_calls++;
				last_snapshot_gpu_stall = 1;
				last_snapshot_fbdev = last_snapshot_disk_journal = 0;
				a->out_pid = 42;
				return 0;
			}
			if (a->argv_len == sizeof(disk_journal) - 1 &&
					memcmp(a->argv_buf, disk_journal, sizeof(disk_journal) - 1) == 0) {
				disk_journal_spawn_calls++;
				last_snapshot_disk_journal = 1;
				last_snapshot_fbdev = 0;
			} else if (a->argv_len == sizeof(quartet) - 1 &&
					memcmp(a->argv_buf, quartet, sizeof(quartet) - 1) == 0) {
				quartet_spawn_calls++;
				last_snapshot_fbdev = 0;
			} else if (a->argv_len == sizeof(fbdev) - 1 &&
					memcmp(a->argv_buf, fbdev, sizeof(fbdev) - 1) == 0) {
				if (journal_spawn_calls || xorg_spawn_calls)
					return -EINVAL; /* diagnostic must precede verbose followers */
				fbdev_spawn_calls++;
				last_snapshot_fbdev = 1;
			} else if (a->argv_len > sizeof(net_prefix) &&
					memcmp(a->argv_buf, net_prefix, sizeof(net_prefix) - 1) == 0 &&
					strstr((const char *)a->argv_buf + sizeof(net_prefix) - 1,
						"guest-input sysrq=") != NULL) {
				const char *script = (const char *)a->argv_buf + sizeof(net_prefix) - 1;
				size_t n = a->argv_len - sizeof(net_prefix) + 1;
				if (core_state != LKL_STATE_RUNNING || journal_spawn_calls || xorg_spawn_calls ||
						strnlen(script, n) != n - 1 ||
						!strstr(script, "cat /proc/sys/kernel/sysrq") ||
						!strstr(script, "test -e /dev/tty0") ||
						!strstr(script, "/usr/bin/fgconsole") ||
						!strstr(script, "/usr/bin/systemctl show getty@tty1.service") ||
						strstr(script, "systemctl enable") || strstr(script, "sysctl -w"))
					return -EINVAL;
				input_spawn_calls++;
				last_snapshot_input = 1;
				last_snapshot_fbdev = 0;
			} else if (a->argv_len > sizeof(net_prefix) &&
					memcmp(a->argv_buf, net_prefix, sizeof(net_prefix) - 1) == 0) {
				const char *script = a->argv_buf + sizeof(net_prefix) - 1;
				size_t n = a->argv_len - sizeof(net_prefix) + 1;
				if (core_state != LKL_STATE_RUNNING || !journal_spawn_calls ||
						strnlen(script, n) != n - 1 ||
						!strstr(script, "while [ \"$i\" -lt 90 ]") ||
						!strstr(script, "test -S /run/dbus/system_bus_socket") ||
						!strstr(script, "systemctl is-active --quiet NetworkManager") ||
						!strstr(script, "ip -4 -o addr show dev eth0") ||
						!strstr(script, "net-ready TIMEOUT after 180 s") ||
						!strstr(script, "resolvectl status") ||
						!strstr(script, "nmcli -t -f STATE,CONNECTIVITY general") ||
						!strstr(script, "getent hosts archive.ubuntu.com") ||
						!strstr(script, "ping -c1 -W2 10.0.2.2") ||
						!strstr(script, "curl -sS -m10") ||
						!strstr(script, "i+=350"))
					return -EINVAL;
				net_spawn_calls++;
				net_pending_waits = 2; /* WNOHANG must leave the main loop running. */
				a->out_pid = 43;
				return 0;
			} else return -EINVAL;
		} else if (strcmp(a->path, "/usr/bin/awk") == 0 && a->argc == 12) {
			static const char *const files[] = {
				"/proc/loadavg", "/proc/pressure/cpu", "/proc/pressure/memory",
				"/proc/pressure/io", "/proc/stat", "/proc/lkl_projection", "/proc/lkl_shmem",
				"/proc/meminfo", "/proc/vmstat", "/proc/buddyinfo",
			};
			const char *p = a->argv_buf;
			size_t at = sizeof("/usr/bin/awk");
			if (!p || a->argv_len < at + 1 ||
					memcmp(p, "/usr/bin/awk", at) != 0) return -EINVAL;
			const char *script = p + at;
			size_t n = strnlen(script, a->argv_len - at);
			if (n == a->argv_len - at || !strstr(script, "guest-sample %s %s%s") ||
					!strstr(script, "procs_blocked") || !strstr(script, "pswp(in|out)") || !strstr(script, "oom_kill") ||
					!strstr(script, "dirty_threshold") || !strstr(script, "dirty_background_threshold") || !strstr(script, "> 420") ||
					!strstr(script, "> 180") || !strstr(script, "/lkl_projection$/") ||
					!strstr(script, "/lkl_projection\\//") ||
					!strstr(script, "key ~ /^pq_/") ||
					!strstr(script, "key ~ /^pstage_/") ||
					!strstr(script, "map2m_") ||
					!strstr(script, "AnonHugePages:") || !strstr(script, "ShmemHugePages:") ||
					!strstr(script, "MemAvailable:") || !strstr(script, "SUnreclaim:") ||
					!strstr(script, "pgscan_") || !strstr(script, "pgsteal_") ||
					!strstr(script, "allocstall_") || !strstr(script, "workingset_refault") ||
					!strstr(script, "thp_") || !strstr(script, "slab_bytes[j]=slab_bytes[j-1]") ||
					!strstr(script, "/proc/fs/jbd2/*/info") || !strstr(script, "getline record < name"))
				return -EINVAL;
			at += n + 1;
			for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
				n = strlen(files[i]) + 1;
				if (at + n > a->argv_len || memcmp(p + at, files[i], n) != 0)
					return -EINVAL;
				at += n;
			}
			if (at != a->argv_len || core_state != LKL_STATE_RUNNING)
				return -EINVAL;
			sampler_spawn_calls++;
			a->out_pid = 45;
			return 0;
		} else {
			return -EINVAL;
		}
		a->out_pid = 42;
		return 0;
	}
	case LKL_CTL_WAIT: {
		struct lkl_ctl_wait_args *a = args;
		if (a->size != sizeof(*a) || a->options != 1 ||
				(a->pid != 42 && a->pid != 43 && a->pid != 44 && a->pid != 45 &&
				 a->pid != 46 && a->pid != 80))
			return -EINVAL;
		if (a->pid == 80 && script_test_mode) {
			a->out_pid = 80;
			a->out_status =
				!strcmp(script_probe_name,"sddm-greeter") ? !script_greeter_ready :
				!strcmp(script_probe_name,"kwin_wayland") ? !script_kwin_ready :
				!strcmp(script_probe_name,"kwin_x11") ? !script_kwin_ready :
				!strcmp(script_probe_name,"plasmashell") ? !script_plasma_ready :
				!strcmp(script_probe_name,"vkcube") ? !script_vkcube_ready : 1;
			return 0;
		}
		if (a->pid == 44) {
			profile_trace_waits++;
			a->out_pid = profile_trace_waits == 1 ? 0 : 44;
			return 0;
		}
		if (a->pid == 43) {
			net_wait_calls++;
			a->out_pid = net_pending_waits-- > 0 ? 0 : 43;
			return 0;
		}
		if (a->pid == 45) {
			sampler_wait_calls++;
			a->out_pid = sampler_pending ? 0 : 45;
			return 0;
		}
		a->out_pid = 42;
		if (last_snapshot_gpu_stall) {
			gpu_stall_wait_calls++;
			last_snapshot_gpu_stall = 0;
			return 0;
		}
		if (last_snapshot_disk_journal) {
			disk_journal_wait_calls++;
			last_snapshot_disk_journal = 0;
		} else if (last_snapshot_input) {
			input_wait_calls++;
			last_snapshot_input = 0;
		} else if (last_snapshot_fbdev)
			fbdev_wait_calls++;
		else
			quartet_wait_calls++;
		return 0;
	}
	case LKL_CTL_CONSOLE: {
		static const char *const sample_lines[] = {
			"guest-sample /proc/loadavg 0.12=0.13=0.14\n",
			"guest-sample /proc/pressure/cpu some=avg10=1.0 full=avg10=0.0\n",
			"guest-sample /proc/pressure/memory some=avg10=0.0 full=avg10=0.0\n",
			"guest-sample /proc/pressure/io some=avg10=2.0 full=avg10=1.0\n",
			"guest-sample /proc/stat cpu=100=20=30\n",
			"guest-sample /proc/lkl_projection/general sigbus_erange=0\n",
			"guest-sample /proc/lkl_projection/fault fault_calls=10 fault_anon_w=3 fault_file_x=2 fault_anon_w_2m=1\n",
			"guest-sample /proc/lkl_projection/pq pq_anon_w=n=8 lock=1 flush=2 lookup=3 project=4\n",
			"guest-sample /proc/lkl_projection/pq pq_anon_r=n=7 lock=1 flush=2 lookup=3 project=4\n",
			"guest-sample /proc/lkl_projection/pq pq_file_x=n=6 lock=1 flush=2 lookup=3 project=4\n",
			"guest-sample /proc/lkl_projection/pq pq_file_r=n=5 lock=1 flush=2 lookup=3 project=4\n",
			"guest-sample /proc/lkl_projection/pq pq_file_w=n=4 lock=1 flush=2 lookup=3 project=4\n",
			"guest-sample /proc/lkl_projection/pq pq_shared=n=3 lock=1 flush=2 lookup=3 project=4\n",
			"guest-sample /proc/lkl_projection/map2m map2m_capable_attaches=1 map2m_sent=1 map2m_ineligible_native=0\n",
			"guest-sample /proc/lkl_projection/stages pstage_projection_map n=5 wait=1 hold=2\n",
			"guest-sample /proc/lkl_shmem alloc_folio=0\n",
			"guest-sample /proc/meminfo MemFree=800000k MemAvailable=1600000k Cached=240000k Active(file)=60000k Inactive(file)=90000k\n",
			"guest-sample /proc/meminfo AnonPages=990000k AnonHugePages=2048k ShmemHugePages=0k Slab=75000k SUnreclaim=31000k\n",
			"guest-sample /proc/vmstat pgscan_kswapd=1200 pgsteal_kswapd=1000 allocstall_normal=0 pgmajfault=46 workingset_refault_file=2\n",
			"guest-sample /proc/vmstat compact_stall=0 thp_fault_alloc=8 thp_fault_fallback=1 thp_split_pmd=0\n",
			"guest-sample /proc/buddyinfo node0:DMA32=3,4,5,6,7,8,9,10,11,12,13\n",
			"guest-sample /proc/fs/jbd2/vda-8/info average=17ms,=min:=0ms,=max:=343ms\n",
			"guest-sample /proc/slabinfo kmalloc-64=59000k dentry=47000k inode_cache=1234k\n",
		};
		static const char *const lines[] = {
			"sddm: Plasma Wayland started\napport: execu",
			"table: /usr/lib/xorg/Xorg\n",
			QUARTET_SHMEM_REPORT("1000"),
			"quartet-shmem status=0\n",
			QUARTET_SHMEM_REPORT("2000"),
			"quartet-shmem status=0\n",
			QUARTET_SHMEM_REPORT("3000"),
			"quartet-shmem status=0\n",
			QUARTET_SHMEM_REPORT("4000"),
			"quartet-shmem status=0\n",
		};
		struct lkl_ctl_console_args *a = args;
		if (a->size != sizeof(*a) || a->timeout_ms != 0 ||
				a->buf_len > 512) return -EINVAL; /* ps5wl's PS5 log callback is 1024 bytes */
		if (a->flags == LKL_CONSOLE_READ_OUT &&
				sampler_lines_sent < sampler_spawn_calls * (int)(sizeof(sample_lines) / sizeof(sample_lines[0]))) {
			const char *line = sample_lines[sampler_lines_sent % (sizeof(sample_lines) / sizeof(sample_lines[0]))];
			size_t n = strlen(line);
			if (n > 240 || a->buf_len < n) return -EINVAL;
			memcpy(a->buf, line, n);
			a->out_len = n;
			sampler_lines_sent++;
		} else if (a->flags == LKL_CONSOLE_READ_OUT && fbdev_spawn_calls && !fbdev_sent) {
			static const char report[] = "MemTotal: 4000000 kB\nfbdev-diagnostics status=0 vmalloc=0 graphics=2\n";
			if (a->buf_len < sizeof(report) - 1) return -EINVAL;
			memcpy(a->buf, report, sizeof(report) - 1);
			a->out_len = sizeof(report) - 1;
			fbdev_sent = 1;
		} else if (a->flags == LKL_CONSOLE_READ_OUT && login_log_enabled && login_chunks_sent < 2 &&
				console_sent >= 6) {
			static const char *const login_chunks[] = {
				"pam_unix(sddm:session): session ope",
				"ned for user ubuntu(uid=1000) by ubuntu(uid=0)\n",
			};
			size_t n = strlen(login_chunks[login_chunks_sent]);
			if (a->buf_len < n) return -EINVAL;
			memcpy(a->buf, login_chunks[login_chunks_sent++], n);
			a->out_len = n;
		} else if (a->flags == LKL_CONSOLE_READ_OUT && console_sent < 10 &&
				((console_sent < 2 && xorg_spawn_calls > 0) ||
				 (console_sent >= 2 && quartet_spawn_calls >= (console_sent - 2) / 2 + 1))) {
			size_t n = strlen(lines[console_sent]);
			if (a->buf_len < n) return -EINVAL;
			memcpy(a->buf, lines[console_sent], n);
			a->out_len = n;
			console_sent++;
		}
		return 0;
	}
	case LKL_CTL_SNAPSHOT: {
		struct lkl_ctl_snapshot_args *a = args;
		if (a->size != sizeof(*a) || core_state != LKL_STATE_RUNNING ||
				a->buf == NULL) return -EINVAL;
		if (pre_halt_probe && a->kind == LKL_SNAP_CENSUS &&
				++pre_halt_census_attempts <= 2)
			return -EBUSY;
		if (pre_halt_probe && a->kind == LKL_SNAP_LEASE) {
			struct lkl_snap_lease_with_bind lease = {0};
			lease.lease.size = sizeof(lease);
			lease.lease.version = LKL_SNAP_LEASE_VERSION;
			lease.lease.state = LKL_STATE_RUNNING;
			lease.lease.ncpus = 1;
			if (a->buf_len < sizeof(lease)) return -EINVAL;
			memcpy(a->buf, &lease, sizeof(lease));
			a->out_len = sizeof(lease);
			pre_halt_lease_calls++;
			note("LEASE");
			return 0;
		}
		if (a->kind == LKL_SNAP_CORE) {
			if (pre_halt_probe && a->reserved[0] == LKL_SNAPF_THREADS) {
				pre_halt_threads_calls++;
				note("THREADS");
			}
			struct lkl_snap_core core = {
				.size = sizeof(core), .version = 1,
				.state = LKL_STATE_RUNNING,
				.boot_flags = LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS |
					LKL_BOOT_F_PAD_INPUT | LKL_BOOT_F_FASTIDENT |
					LKL_BOOT_F_FASTCALL | LKL_BOOT_F_FASTFUTEX,
				.fast_enabled = 1, .fast_hits = 17, .fast_per_call = {2, 3, 4, 5, 3},
				.fast_ident_enabled = 1, .fast_ident_per_call = {41, 2, 3, 4, 5, 6, 7},
				.guest_clock_origin_ns = core_origin_delay ? 0 : core_origin_ns,
			};
			if (a->buf_len == sizeof(core) && core_origin_delay) core_origin_delay--;
			memcpy(a->buf, &core, a->buf_len < sizeof(core) ? a->buf_len : sizeof(core));
			a->out_len = sizeof(core);
			if (!a->reserved[0])
				++core_origin_reads;
			return 0;
		}
		if (a->kind == LKL_SNAP_CENSUS) {
			struct lkl_snap_census h = { .size = sizeof(h),
				.version = LKL_SNAP_CENSUS_VERSION, .state = LKL_STATE_RUNNING,
				.count = 3, .entry_size = sizeof(struct lkl_snap_census_task),
				.scanned = 3, .sleep_base = 0x14000000 };
			struct lkl_snap_census_task task[3] = {0};
			size_t len = sizeof(h) + sizeof(task);
			if (a->buf_len < len) return -EINVAL;
			task[0].state = task[1].state = 1;
			task[0].syscall_number = task[1].syscall_number = 7;
			memcpy(task[0].comm, "systemd", 7);
			memcpy(task[1].comm, "systemd", 7);
			for (int i = 0; i < 2; ++i) {
				task[i].sleep_pc[0] = 0x100;
				task[i].sleep_pc[1] = 0x200;
				task[i].sleep_pc[2] = 0x300;
			}
			memcpy(a->buf, &h, sizeof(h));
			memcpy((char *)a->buf + sizeof(h), task, sizeof(task));
			if (pre_halt_probe)
				note("CENSUS");
			a->out_len = len;
			profile_census_calls++;
			return 0;
		}
		if (a->kind == LKL_SNAP_EXT_USER) {
			struct lkl_snap_ext_user ext = { .size = sizeof(ext),
				.version = LKL_SNAP_EXT_USER_VERSION, .fault_calls = 123 };
			if (a->buf_len < sizeof(ext)) return -EINVAL;
			memcpy(a->buf, &ext, sizeof(ext));
			a->out_len = sizeof(ext);
			profile_ext_calls++;
			return 0;
		}
		if (a->kind == LKL_SNAP_PERF) {
			struct lkl_snap_perf perf = { .size = sizeof(perf),
				.version = LKL_SNAP_PERF_VERSION, .flags = LKL_PERF_F_ON };
			if (a->buf_len < sizeof(perf)) return -EINVAL;
			memcpy(a->buf, &perf, sizeof(perf));
			a->out_len = sizeof(perf);
			profile_perf_calls++;
			return 0;
		}
		return -EINVAL;
	}
	case LKL_CTL_BOOT: {
		struct lkl_ctl_boot_args *a = args;

		note("BOOT");
		if (probe_during_boot) {
			if (ps5wl_session_log_ready())
				ps5wl_session_log_poll();
			log_during_boot = guest_log_messages;
			journal_during_boot = journal_spawn_calls;
		}
		static const uint8_t guest_ipv4[] = { 10, 0, 2, 15 };
		if (a->cmdline == NULL || strcmp(a->cmdline,
				"loglevel=7 printk.devkmsg=on vkms.disable=1 snd_aloop.enable=0 console=ttyLKL0 console=tty0") != 0 ||
				a->netdev != 1 || a->flags != (LKL_BOOT_F_MOUNT_ROOT |
					LKL_BOOT_F_EARLY_MOUNTS | LKL_BOOT_F_PAD_INPUT |
					LKL_BOOT_F_FASTIDENT | LKL_BOOT_F_FASTCALL |
					LKL_BOOT_F_FASTFUTEX) ||
				memcmp(a->netdev_ipv4, guest_ipv4, sizeof(guest_ipv4)) != 0) {
			note("BOOT_BAD_CONFIG");
			return -EINVAL;
		}
		boot_ram_mib_seen = (unsigned)(a->ram_bytes >> 20);
		if (!getenv("PS5WL_SOCK_DIR")) {
			struct stat sock, wl, gpu;
			CHECK(!strcmp(a->gpu_name, "ps5wl-gpu-0") && !strcmp(a->snd_name, "native") &&
				!strcmp(a->gpu_wl_name, "wayland-0") && fstat(a->snd_dirfd, &sock) == 0 &&
				fstat(a->gpu_wl_dirfd, &wl) == 0 && fstat(a->gpu_dirfd, &gpu) == 0 &&
				S_ISDIR(sock.st_mode) && sock.st_ino != wl.st_ino && wl.st_ino == gpu.st_ino,
				"BOOT socket names and directories retain the bridge layout");
		}
		boot_gpu_flags_seen = a->gpu_flags;
		if ((a->gpu_flags & LKL_BOOT_GPU_F_VIRGL) && donated_bytes) {
			CHECK(rammap_begin_calls == 1,
				"guest GPU probe requires concurrent RAMMAP preflight");
			rammap_arm_calls++;
			note("RAMMAP_ARM");
			if (fake_rammap_arm_rc) return -ENODEV;
		}
		if (boot_rc) {
			atomic_store(&boot_log_ready, true);
			return boot_rc;
		}
		if (donated_bytes && a->ram_bytes > donated_bytes) return -ENOMEM;     /* BOOT takes its RAM from the donation */
		if (a->gpu_scanout_w == 0) return -EINVAL;                              /* the scanout brings the virtio-input keyboard */
		core_state = LKL_STATE_RUNNING;
		if (atomic_load(&ledger_test_mode)) {
			clock_gettime(CLOCK_MONOTONIC, &ledger_boot_at);
			atomic_store(&ledger_boot_ready, 1);
		}
		return 0;
	}
	case LKL_CTL_BRIDGE: {
		struct lkl_ctl_bridge_args *a = args;

		if (a->action == LKL_BRIDGE_A_STATS) {
			a->stats.gpu.capset_size = 128;
			a->stats.gpu.requests = fake_gpu_requests;
			a->stats.gpu.sc_frames = fake_gpu_frames;
			a->stats.gpu.resp_ok = 1;
			a->stats.gpu.nthreads = 2;
			a->stats.snd.ctl_requests = 3;
			a->stats.snd.ctl_errors = 1;
			a->stats.snd.tx_buffers = 2;
			a->stats.snd.tx_ok = 1;
			a->stats.snd.tx_io_err = 1;
			a->stats.snd.pa_requests = 5;
			a->stats.snd.pa_bytes_out = 1920;
			a->stats.snd.pa_underflows = 2;
			a->stats.snd.io_timeouts = 1;
			return 0;
		}
		if (a->action == LKL_BRIDGE_A_ADD) { note("BRIDGE_ADD"); return bridge_add_rc; }
		if (a->action == LKL_BRIDGE_A_PAD_PRESENT) {
			CHECK(a->size == sizeof(*a) && a->input_kind == LKL_INPUT_GAMEPAD_4 && a->input_n <= 1,
					"gamepad presence ABI");
			CHECK(!strcmp((const char *)a->input, a->input_n ? "DualSense Wireless Controller" : ""),
					"gamepad model name travels with the plug");
			return 0;
		}
		if (a->action == LKL_BRIDGE_A_PAD_RUMBLE) {
			a->rumble[3] = (struct lkl_input_rumble){ 0xba00, 0x4300 };
			return 0;
		}
		if (a->action == LKL_BRIDGE_A_PAD_DS4_RUMBLE) {
			CHECK(a->size == sizeof(*a) && a->input_kind == LKL_INPUT_GAMEPAD_2 && a->ds4.addr_lo == 0xd2a15f3du &&
					a->ds4.addr_hi == 0x1c66u && a->ds4.strong == 0xc0 && a->ds4.weak == 0x28, "DualShock 4 rumble ABI");
			return -ENODEV;
		}
		if (a->action == LKL_BRIDGE_A_INPUT) {
			if (script_test_mode && core_state == LKL_STATE_RUNNING &&
					a->size == sizeof(*a) && a->input_n > 0 &&
					a->input_n <= LKL_INPUT_BATCH_MAX &&
					(a->input_kind == LKL_INPUT_KEYBOARD ||
					 a->input_kind == LKL_INPUT_TOUCHPAD)) {
				if (script_input_events + a->input_n > 256) return -EOVERFLOW;
				for (unsigned j=0;j<a->input_n;j++) {
					script_input_kind[script_input_events] = a->input_kind;
					script_input[script_input_events++] = a->input[j];
				}
				return 0;
			}
			if (core_state == LKL_STATE_RUNNING && a->size == sizeof(*a) &&
					(a->input_kind == LKL_INPUT_TOUCHPAD || lkl_input_is_gamepad(a->input_kind) || a->input_kind == LKL_INPUT_MOUSE ||
					 (a->input_kind == LKL_INPUT_KEYBOARD && !(a->input_n == 2 && a->input[0].code == 116))) &&
					a->input_n >= 1 && a->input_n <= LKL_INPUT_BATCH_MAX) {
				pad_input_calls++;
				note("PAD_INPUT");
				return 0;
			}
			if (core_state != LKL_STATE_RUNNING || a->input_kind != LKL_INPUT_KEYBOARD || a->input_n != 2 || a->input[0].type != 1 ||
					a->input[0].code != 116 || a->input[0].value != 1 || a->input[1].code != 116 || a->input[1].value != 0) {
				note("INPUT(BAD)");
				return -EINVAL;
			}
			note("KEY_POWER"); power_seen = 1;
			return 0;
		}
		return -EINVAL;
	}
	case LKL_CTL_STATE: {
		struct lkl_ctl_state_args *a = args;

		if (a->size < sizeof(*a)) return -EINVAL;
		halt_seq_add('S');
		if (power_seen && core_state == LKL_STATE_RUNNING && ++polls >= stop_after_polls) core_state = LKL_STATE_HALTED;   /* the guest's own poweroff */
		a->state = core_state;
		a->flags = atomic_load(&pid1_exited) ? LKL_STATE_F_PID1_ORDERLY : 0;
#ifdef LKL_STATE_GUEST_CLOCK
		struct timespec mono;
		clock_gettime(CLOCK_MONOTONIC, &mono);
		a->guest_monotonic_ns = core_state == LKL_STATE_RUNNING ?
			(uint64_t)mono.tv_sec * 1000000000ull + (uint64_t)mono.tv_nsec - caller_origin_ns : 0;
#endif
		return 0;
	}
	case LKL_CTL_HALT: {
		struct lkl_ctl_halt_args *a = args;

		if (a->size < sizeof(*a)) return -EINVAL;
		note(a->flags & LKL_HALT_F_BOUND_BODY ? "HALT(bound)" : "HALT");
		if (halt_hard_fail_remaining > 0) {
			halt_hard_fail_remaining--;
			halt_seq_add('H');
			return -EIO;
		}
		if (halt_busy_remaining-- > 0) {
			halt_seq_add('H');
			return -EBUSY;
		}
		halt_seq_add('O');
		core_state = LKL_STATE_HALTED;
		return 0;
	}
	case LKL_CTL_DETACH: {
		struct lkl_ctl_detach_args *a = args;

		if (a->size < sizeof(*a)) return -EINVAL;
		note("DETACH");
		a->out_was_attached = 1;
		return detach_rc;
	}
	default:
		return -ENOSYS;
	}
}

static bool done_called, done_clean;
static void done(void *data, bool clean) { (void)data; done_called = true; done_clean = clean; }
#ifdef PS5WL_DONATE_MIB
/* What the linked boot recipe (LKL_TREE) hands the guest of a `donated_mib` donation: the sizes follow the core release, not this test. */
int ps5wl_session_guest_ram_bytes(unsigned donated_mib, uint64_t *ram_bytes);
static __attribute__((unused)) unsigned recipe_mib(unsigned donated_mib) {
	uint64_t bytes = 0;
	CHECK(ps5wl_session_guest_ram_bytes(donated_mib, &bytes) == 0 && bytes < ((uint64_t)donated_mib << 20),
		"the boot recipe accepts the donation");
	return (unsigned)(bytes >> 20);
}
#endif

static void reset(void) {
	trace[0] = 0; ml_attached = 0; ml_attach_rc = 0; ml_hello_bad = 0; fake_fw_table = 0xffff800000012340ULL; allocated_extents = 0; mapped_views = 0; alloc_fail = alloc_ceiling = alloc_calls = failed_allocs = pre_donate_releases = 0;
	next_phys = 0x100000000LL;
	force_high_fail = 0;
	last_donor_search_start = 0;
	donor_high_selected = donor_fallback_selected = 0;
	guest_log_messages = journal_log_messages = journal_spawn_calls = xorg_spawn_calls = game_log_spawn_calls = 0;
	quartet_spawn_calls = quartet_wait_calls = quartet_log_messages = quartet_status_messages = plasma_log_messages = 0;
	disk_journal_spawn_calls = disk_journal_wait_calls = last_snapshot_disk_journal = 0;
	disk_nullfs_selected = disk_content_matches = 0;
	disk_underlying_selected = disk_selected_original = disk_identity_mismatch = disk_open_failed = 0;
	fbdev_spawn_calls = fbdev_wait_calls = fbdev_status_messages = fbdev_sent = last_snapshot_fbdev = 0;
	sampler_spawn_calls = sampler_wait_calls = sampler_report_messages = sampler_lines_sent = memory_sample_messages = 0;
	sampler_pending = false;
	gpu_stall_spawn_calls = gpu_stall_wait_calls = last_snapshot_gpu_stall = fake_gpu_frames = 0;
	fake_gpu_requests = 1;
	input_spawn_calls = input_wait_calls = last_snapshot_input = pad_input_calls = 0;
	net_spawn_calls = net_wait_calls = net_pending_waits = 0;
	sigbus_log_enabled = sigbus_chunks_sent = login_log_enabled = login_chunks_sent = 0;
	console_sent = gpu_stats_messages = 0;
	script_test_mode = script_greeter_ready = script_kwin_ready = script_plasma_ready = script_vkcube_ready = 0;
	script_probes = script_input_events = 0;
	script_probe_name[0] = 0;
	profile_census_calls = profile_ext_calls = profile_perf_calls = profile_top_group = 0;
	pre_halt_probe = pre_halt_census_attempts = pre_halt_lease_calls = pre_halt_threads_calls = 0;
	core_origin_reads = fastpath_lines = disk_fs_logs = disk_fd_logs = 0;
	core_origin_delay = 1; /* BOOT can return before kernel_init publishes its origin. */
	core_origin_ns = 4653000000000ull;
	{
		struct timespec mono;
		clock_gettime(CLOCK_MONOTONIC, &mono);
		caller_origin_ns = (uint64_t)mono.tv_sec * 1000000000ull + (uint64_t)mono.tv_nsec - 5000000ull;
	}
	ps5_guest_clock_set_origin(0);
	profile_tail_calls = profile_graphics_tail_calls = profile_trace_calls = profile_trace_waits = 0;
	guest_log_line[0] = journal_log_line[0] = quartet_last_line[0] = gpu_stats_line[0] = 0;
	atomic_store(&ledger_test_mode, 0);
	atomic_store(&ledger_boot_ready, 0);
	atomic_store(&ledger_host_records, 0);
	atomic_store(&ledger_first_ms, -1);
	window_reservations = donated_runs = 0;
	probe_during_boot = log_during_boot = journal_during_boot = 0;
	core_state = LKL_STATE_NONE; donated_bytes = 0; donated_flags = 0; boot_rc = 0; donate_rc = 0; stop_after_polls = 2; polls = 0; power_seen = 0; detach_rc = 0;
	boot_log_chunks = NULL;
	boot_log_chunk_count = 0;
	atomic_store(&boot_log_ready, false);
	halt_busy_remaining = 0;
	fake_rammap_arm_rc = rammap_begin_calls = rammap_arm_calls = 0;
	dumb_begin_calls = fake_dumb_rc = stacks_calls = fake_stacks_rc = fake_heap_rc = 0;
	held_heap_bytes = 0;
	fake_flexible_bytes = (uint64_t)FAKE_FLEXIBLE_MIB << 20;
	fake_free_start = 0;
	fake_allocated_bytes = 0;
	bridge_add_rc = 0;
	done_called = false; done_clean = false; boot_ram_mib_seen = boot_gpu_flags_seen = 0;
	atomic_store(&pid1_exited, false);
	halt_hard_fail_remaining = 0; halt_retry_override = 0; halt_seq_len = 0; halt_seq[0] = 0; atomic_store(&halt_seq_armed, 0);
}

static void run_until_done(struct wl_event_loop *loop, int max_ms) {
	struct timespec t0, now;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (!done_called) {
		wl_event_loop_dispatch(loop, 10);
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 > max_ms) break;
	}
}

static struct wl_event_source *diag_heartbeat_timer;
static int diag_heartbeat_count;
static int diag_heartbeat_tick(void *data) {
	(void)data;
	++diag_heartbeat_count;
	wl_event_source_timer_update(diag_heartbeat_timer, 10);
	return 0;
}

static const struct ps5wl_session_config fast = { .poll_ms = 10, .halt_timeout_ms = 3000 };

#ifdef PS5WL_DONATE_MIB
#define DON(x) x
#else
#define DON(x) ""
#endif

static void test_log_channels(void) {
	char buf[16384];
	struct lkl_ctl_log_read_args a = { .size = sizeof(a), .buf = buf,
		.buf_len = sizeof(buf), .flags = LKL_LOG_READ_PF };
	CHECK(ps5wl_core_ctl_raw(LKL_CTL_LOG_READ, &a) == 0 &&
			a.out_len > 0 && !memcmp(buf, "\npfb core ", sizeof("\npfb core ") - 1) &&
			a.cursor == 1 && a.out_lost_bytes == 0,
			"PF selector reads its own ring without text");
	CHECK(ps5wl_core_ctl_raw(LKL_CTL_LOG_READ, &a) == 0 && a.out_len == 0 &&
			a.cursor == 1, "PF cursor independently reaches its end");
	a.flags = 2;
	CHECK(ps5wl_core_ctl_raw(LKL_CTL_LOG_READ, &a) == -EINVAL,
			"unknown LOG_READ flags rejected");
	a.flags = 0;
	a.cursor = 0;
	a.buf_len = 512;
	CHECK(ps5wl_core_ctl_raw(LKL_CTL_LOG_READ, &a) == 0 &&
			a.out_len > 0 && !memcmp(buf, "systemd[1]: Ubuntu", 18) &&
			a.cursor > 1, "text ring keeps independent cursor");
}

static void test_core_text_split(void) {
	const char *guard = "ps5: stats: ptguard domain0_fallback=0 unreadable=1 reserve_eagain=2 upper_refused=3\n";
	const char *reserve = "ps5: stats: ptres pages=24290 free=24000 min_free=23999 in_use=290 room_checks=1 room_refused=0 installs=1\n";
	size_t bytes;
	char longline[1302];
	uint64_t digest = 1469598103934665603ull;

	direct_stats_lines = 0;
	ps5wl_session_test_core_text(guard, 9, true);
	ps5wl_session_test_core_text(guard + 9, strlen(guard) - 9, false);
	CHECK(direct_stats_lines == 1 && !strncmp(direct_stats_last, guard, strlen(guard) - 1) &&
			ps5wl_session_test_core_text_hash(&bytes) == digest && bytes == 0,
			"split ptguard telemetry bypasses guest-text limiter exactly once");
	ps5wl_session_test_core_text(reserve, 17, false);
	ps5wl_session_test_core_text(reserve + 17, strlen(reserve) - 17, false);
	CHECK(direct_stats_lines == 2 && !strncmp(direct_stats_last, reserve, strlen(reserve) - 1) &&
			ps5wl_session_test_core_text_hash(&bytes) == digest && bytes == 0,
			"split ptres telemetry bypasses guest-text limiter exactly once");

	memset(longline, 'x', sizeof(longline));
	memcpy(longline, "ps5: stats: ptguard ", 20);
	longline[sizeof(longline) - 1] = '\n';
	ps5wl_session_test_core_text(longline, 8, true);
	ps5wl_session_test_core_text(longline + 8, 500, false);
	ps5wl_session_test_core_text(longline + 508, sizeof(longline) - 508, false);
	for (size_t i = 0; i < sizeof(longline); i++) {
		digest ^= (unsigned char)longline[i];
		digest *= 1099511628211ull;
	}
	CHECK(ps5wl_session_test_core_text_hash(&bytes) == digest && bytes == sizeof(longline) &&
			direct_stats_lines == 2, "oversized candidate preserves every ordinary byte across reads");

	ps5wl_session_test_core_text("pf", 2, true);
	memcpy(longline, " core ", 6);
	ps5wl_session_test_core_text(longline, sizeof(longline), false);
	CHECK(ps5wl_session_test_core_text_hash(&bytes) == 1469598103934665603ull &&
			bytes == 0 && direct_stats_lines == 2,
			"oversized PF line remains filtered across reads");
}

int main(void) {
	test_log_channels();
	test_core_text_split();
	struct wl_event_loop *loop = wl_event_loop_create();
	const struct ps5wl_session_ops *ops = ps5wl_session_ops_default();
	struct ps5wl_session *s;
	const char *tmpdir = getenv("TMPDIR");
	char img[PATH_MAX], dir[PATH_MAX];
	if (tmpdir == NULL || snprintf(img, sizeof(img), "%s/ps5wl-session-img-XXXXXX", tmpdir) >= (int)sizeof(img) ||
			snprintf(dir, sizeof(dir), "%s/ps5wl-session-sock-XXXXXX", tmpdir) >= (int)sizeof(dir)) {
		fputs("session_ps5: fixture TMPDIR with room for socket paths required\n", stderr);
		return 2;
	}
	int fd = mkstemp(img);

	CHECK(ops != NULL && ops->attach && ops->boot && ops->power_button && ops->guest_state && ops->halt && ops->detach, "PS5 ops table complete");
#ifdef PS5WL_DONATE_MIB
	CHECK(ops != NULL && ops->donate_ram && ops->ram_return, "donation ops present in the donation build");
#else
	CHECK(ops != NULL && !ops->donate_ram && !ops->ram_return, "no donation ops in the bring-up build");
#endif
	if (fd < 0 || ftruncate(fd, 1 << 20) != 0 || mkdtemp(dir) == NULL) { perror("setup"); return 2; }
	close(fd);
	setenv("PS5WL_LKL_ROOT_IMG", img, 1);
	setenv("PS5WL_SOCK_DIR", dir, 1);
	setenv("PS5WL_LKL_RAM_MIB", "48", 1);       /* <= the 64 MiB donation */

#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB == 5120
	char error[256], config[PATH_MAX], pulse_dir[PATH_MAX];
	unsetenv("PS5WL_SESSION_CONFIG");
	unsetenv("PS5WL_LKL_RAM_MIB");
	unsetenv("PS5WL_RUNTIME_DIR");
	unsetenv("PS5WL_LOG_WAIT_MS");
	unsetenv("PS5WL_SOCK_DIR");
	CHECK(snprintf(pulse_dir, sizeof(pulse_dir), "%s/pulse", dir) < (int)sizeof(pulse_dir) &&
		mkdir(pulse_dir, 0700) == 0, "fixture PulseAudio socket dir");
	/* Only relocate the fixture FDs; leave all BOOT names and knobs at their defaults. */
	setenv("PS5WL_GPU_DIR", dir, 1);
	setenv("PS5WL_SND_DIR", pulse_dir, 1);
	setenv("PS5WL_WL_DIR", dir, 1);
	reset();
	CHECK(ps5wl_runtime_load(error, sizeof(error)) == 0, "default runtime settings load");
	for (unsigned mib = PS5WL_GUEST_RAM_MIN_GIB * 1024; mib <= ps5wl_donation_mib(UINT64_C(12280922112), UINT64_C(12280922112), 0); mib += 2)
		CHECK(recipe_mib(mib) >= 1024, "the boot recipe accepts every donation up to the console's pool");
	/* The guest gets the console's free 11712 MiB pool less the host's 544 MiB share: 11168 MiB (the built-in 5120 does not count); the heap holds what is then
	 * free beyond the compositor and the slack. */
	fake_pool_bytes = INT64_C(12280922112);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) == 0, "default desktop starts");
	CHECK(donated_bytes == (11168ull << 20) && boot_ram_mib_seen == recipe_mib(11168) &&
		ps5wl_donated_mib == 11168 && ps5wl_boot_mib == recipe_mib(11168) &&
		donated_flags == LKL_RAM_F_DMAP && donated_runs == 11 && last_donor_search_start == 0,
		"default desktop BOOT/donation capture: the whole pool but the host's share, searched over the whole pool");
	CHECK(dumb_begin_calls == 1 && rammap_begin_calls == 0, "the guest-page mapping backend is bound before BOOT without virgl too");
	CHECK(stacks_calls == 1 && held_heap_bytes == ((11712ull - 11168 - PS5WL_HOST_COMPOSITOR_MIB - PS5WL_HOST_SLACK_MIB) << 20) &&
		held_heap_bytes >= (256ull << 20), "the stacks and the heap's budget (what is then free) are reserved before BOOT");
	ps5wl_session_destroy(s);
	/* Flexible memory gives the heap only 256 MiB: its direct part is 1024 - 256 = 768 MiB, the host's share 1056 MiB and the donation 10656 MiB. */
	reset();
	fake_pool_bytes = INT64_C(12280922112);
	fake_flexible_bytes = 256ull << 20;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) == 0 && donated_bytes == (10656ull << 20) &&
		held_heap_bytes == ((11712ull - 10656 - PS5WL_HOST_COMPOSITOR_MIB - PS5WL_HOST_SLACK_MIB) << 20) && held_heap_bytes >= (768ull << 20),
		"the heap's direct part is what flexible memory cannot give of the heap's total, and the guest gets the rest");
	ps5wl_session_destroy(s);
	/* The host already holds 1536 MiB at the bottom of the pool: the donation is sized from what is free (10176 MiB less the host's share: 9632 MiB) and placed
	 * in the largest free run, which starts at 1536 MiB. */
	reset();
	fake_pool_bytes = INT64_C(12280922112);
	fake_free_start = 1536ll << 20;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) == 0 && donated_bytes == (9632ull << 20) && donated_runs == 10 && last_donor_search_start == (1536ll << 20),
		"the donation is sized from the free pool and placed in its largest run");
	ps5wl_session_destroy(s);
	/* Refusals before BOOT reach the session result with a reason. */
	reset();
	fake_pool_bytes = INT64_C(12280922112);
	fake_stacks_rc = -ENOMEM;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) == -ENOMEM && strstr(trace, "BOOT") == NULL && allocated_extents == 0 &&
		ps5wl_boot_errno == ENOMEM && strstr(ps5wl_boot_error, "GPU server's threads"), "unreserved thread stacks refuse BOOT with a reason");
	ps5wl_session_destroy(s);
	reset();
	fake_pool_bytes = INT64_C(12280922112);
	fake_heap_rc = -ENOMEM;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) == -ENOMEM && strstr(trace, "BOOT") == NULL && allocated_extents == 0 &&
		ps5wl_boot_errno == ENOMEM && strstr(ps5wl_boot_error, "GPU server's heap"), "an unheld heap budget refuses BOOT with a reason");
	ps5wl_session_destroy(s);
	/* A refused mapping backend refuses BOOT: no guest GPU memory could be mapped. */
	reset();
	fake_pool_bytes = INT64_C(12280922112);
	fake_dumb_rc = -ENOMEM;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) == -ENOMEM && dumb_begin_calls == 1 && strstr(trace, "BOOT") == NULL && allocated_extents == 0 &&
		ps5wl_boot_errno == ENOMEM && strstr(ps5wl_boot_error, "GPU could not be given access"),
		"a refused guest-page mapping backend refuses BOOT with a reason and releases the donation");
	ps5wl_session_destroy(s);
	/* One MiB less than the host's share plus two GiB: the session refuses to start, nothing is allocated. */
	reset();
	fake_pool_bytes = ((int64_t)HOST_SHARE_MIB << 20) + (2ll << 30) - (1ll << 20);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) < 0 && alloc_calls == 0 && strstr(trace, "BOOT") == NULL &&
		ps5wl_boot_errno == ENOMEM && strstr(ps5wl_boot_error, "Not enough free console memory"),
		"a pool that cannot leave the host its share refuses BOOT, with the reason for the launcher");
	fake_pool_bytes = ((int64_t)PS5WL_DONATE_MIB + HOST_SHARE_MIB) << 20;
	ps5wl_session_destroy(s);
	unsetenv("PS5WL_GPU_DIR");
	unsetenv("PS5WL_SND_DIR");
	unsetenv("PS5WL_WL_DIR");

	CHECK(snprintf(config, sizeof(config), "%s/session.conf", dir) < (int)sizeof(config), "config fixture path");
	FILE *fp = fopen(config, "w");
	if (!fp) return 2;
	fprintf(fp, "sock.dir=%s\n", dir);
	if (fclose(fp)) return 2;
	setenv("PS5WL_SESSION_CONFIG", config, 1);
	CHECK(ps5wl_runtime_load(error, sizeof(error)) == 0 && !strcmp(ps5wl_runtime.socket_dir, dir),
		"read runtime overrides before startup");
	reset();
	atomic_store(&ledger_test_mode, 1);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_diag_start(loop) == 0 && ps5wl_session_start(s) == 0, "runtime desktop starts");
	const unsigned runtime_boot_mib = recipe_mib(5120);
	CHECK(donated_bytes == (5120ull << 20) && boot_ram_mib_seen == runtime_boot_mib &&
		ps5wl_donated_mib == 5120 && ps5wl_boot_mib == runtime_boot_mib &&
		donated_flags == LKL_RAM_F_DMAP && donated_runs == 5, "runtime BOOT/donation capture");
	ps5wl_session_log_booted();
	CHECK(ops->guest_state(ops->ctx) == PS5WL_GUEST_RUNNING, "live PID 1 keeps the guest running");
	/* Exercise the regular diagnostics worker before setting the exit flag.
	 * The drain waits for its tick, rather than assuming the worker ran. */
	const int origin_reads = core_origin_reads;
	ps5wl_session_final_log_drain();
	CHECK(core_origin_reads == origin_reads, "runtime diagnostics never request SNAP_CORE");
	/* Orderly PID 1 exit is reported in STATE even while the core is RUNNING. */
	atomic_store(&pid1_exited, true);
	ps5wl_session_watch(s);
	/* Completion fd wakeups can return immediately, so use elapsed time
	 * rather than a number of dispatches for the test deadline. */
	const struct timespec tick = { .tv_nsec = 10000000 };
	for (unsigned i = 0; i < 150 && !done_called; i++) {
		ps5wl_session_diag_request();
		wl_event_loop_dispatch(loop, 0);
		nanosleep(&tick, NULL);
	}
	CHECK(done_called && done_clean && core_state == LKL_STATE_HALTED && !power_seen,
		"PID 1 exit under RUNNING triggers HALT without KEY_POWER");
	CHECK(core_origin_reads == origin_reads, "PID 1 exit detection never requests SNAP_CORE");
	ps5wl_session_destroy(s);
	ps5wl_session_diag_cleanup();

	reset();
	bridge_add_rc = -EIO;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s && ps5wl_session_start(s) == -EIO && core_state == LKL_STATE_HALTED &&
		ps5wl_boot_mib == runtime_boot_mib && ps5wl_donated_mib == 5120,
		"an accepted BOOT still reports actual memory when the bridge fails and startup rolls back");
	CHECK(!ps5wl_boot_errno && !ps5wl_boot_error[0], "a BRIDGE failure is not a BOOT failure");
	ps5wl_session_destroy(s);

	char result_path[PATH_MAX];
	CHECK(snprintf(result_path, sizeof(result_path), "%s/result.json", dir) < (int)sizeof(result_path),
		"result fixture path");
	strcpy(ps5wl_runtime.result_path, result_path);
	struct ps5wl_session_result result;
	struct ps5wl_session_config reporting = fast;
	reporting.result = &result;
	reset();
	static const char *const swap_chunks[] = {
		"core: swap /dev/vdc failed step=open errno=2\n", /* from a previous attempt */
		"core: BOOT err=92 stage=11 raw=0\n",
		"core: sw", "ap /dev/vdb failed step=fs", "ync errno=5\n",
	};
	boot_log_chunks = swap_chunks;
	boot_log_chunk_count = sizeof(swap_chunks) / sizeof(swap_chunks[0]);
	boot_rc = -LKL_BOOT_ERR_SWAP;
	s = ps5wl_session_create(loop, ops, &reporting, done, NULL);
	CHECK(s && ps5wl_session_diag_start(loop) == 0 && ps5wl_session_start(s) == -LKL_BOOT_ERR_SWAP,
		"the actual BOOT operation reports swap failure");
	ps5wl_session_destroy(s);
	ps5wl_session_diag_cleanup();
	CHECK(ps5wl_boot_errno == LKL_BOOT_ERR_SWAP &&
		!strcmp(ps5wl_boot_error, "core: swap /dev/vdb failed step=fsync errno=5"),
		"prefer current split swap error over generic and stale lines");
	CHECK(ps5wl_runtime_write_result(&result, ps5wl_donated_mib, ps5wl_boot_mib) == 0,
		"write BOOT failure result");
	char json[1024];
	fp = fopen(result_path, "r");
	if (!fp) return 2;
	CHECK(fgets(json, sizeof(json), fp) && strstr(json, "\"boot_errno\":92,") &&
		strstr(json, "\"boot_error\":\"core: swap /dev/vdb failed step=fsync errno=5\""),
		"last_session includes positive BOOT errno and core swap detail");
	fclose(fp);

	reset();
	static const char *const generic_chunks[] = {
		"core: BOOT err=5 stage=2 raw=0\n", /* stale */
		"core: BOOT err=5 stage=11 raw=0 detail=\"a\\b\tc\"\n",
	};
	boot_log_chunks = generic_chunks;
	boot_log_chunk_count = sizeof(generic_chunks) / sizeof(generic_chunks[0]);
	boot_rc = -EIO;
	s = ps5wl_session_create(loop, ops, &reporting, done, NULL);
	CHECK(s && ps5wl_session_start(s) == -EIO, "generic BOOT failure");
	ps5wl_session_destroy(s);
	CHECK(ps5wl_runtime_write_result(&result, ps5wl_donated_mib, ps5wl_boot_mib) == 0,
		"write generic BOOT failure result");
	fp = fopen(result_path, "r");
	if (!fp) return 2;
	CHECK(fgets(json, sizeof(json), fp) && strstr(json, "\"boot_errno\":5,") &&
		strstr(json, "\"boot_error\":\"core: BOOT err=5 stage=11 raw=0 detail=\\\"a\\\\b\\u0009c\\\"\""),
		"last_session escapes the current core diagnostic");
	fclose(fp);

	reset();
	static const char *const rootfs_chunks[] = {
		"core: rootfs xmount /previous failed errno=12\n", /* stale */
		"core: BOOT err=12 stage=11 raw=0\n",
		"core: root", "fs xmount /cfsroot-lower failed errno=12\n",
	};
	boot_log_chunks = rootfs_chunks;
	boot_log_chunk_count = sizeof(rootfs_chunks) / sizeof(rootfs_chunks[0]);
	boot_rc = -ENOMEM;
	s = ps5wl_session_create(loop, ops, &reporting, done, NULL);
	CHECK(s && ps5wl_session_start(s) == -ENOMEM, "rootfs BOOT failure");
	ps5wl_session_destroy(s);
	CHECK(ps5wl_runtime_write_result(&result, ps5wl_donated_mib, ps5wl_boot_mib) == 0,
		"write rootfs BOOT failure result");
	fp = fopen(result_path, "r");
	if (!fp) return 2;
	CHECK(fgets(json, sizeof(json), fp) && strstr(json, "\"boot_errno\":12,") &&
		strstr(json, "\"boot_error\":\"core: rootfs xmount /cfsroot-lower failed errno=12\""),
		"persist the current rootfs diagnostic rather than a generic or stale line");
	fclose(fp);

	reset();
	unlink(result_path);
	setenv("PS5WL_LKL_ROOT_IMG", result_path, 1);
	s = ps5wl_session_create(loop, ops, &reporting, done, NULL);
	CHECK(s && ps5wl_session_start(s) != 0 && !ps5wl_boot_errno && !ps5wl_boot_error[0],
		"a recipe failure before issuing LKL_CTL_BOOT has no BOOT errno or text");
	ps5wl_session_destroy(s);
	unlink(config);
	rmdir(pulse_dir);
	unlink(img);
	rmdir(dir);
	wl_event_loop_destroy(loop);
	return failures ? 1 : 0;
#endif

	/* The pre-HALT census is independent of the ordinary tick and gets
	 * several chances to acquire the guest lease before any HALT attempt. */
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "guest for pre-HALT census starts");
	pre_halt_probe = 1;
	ps5wl_session_destroy(s);
	CHECK(pre_halt_census_attempts == 3 && pre_halt_lease_calls == 1 &&
			pre_halt_threads_calls == 1 &&
			strstr(trace, "CENSUS,LEASE,THREADS,HALT(bound),") != NULL,
		"pre-HALT retries a busy census, captures lease and host threads, then HALTs");
	/* The core's log ring is drained while HALT is refused (the diagnostics worker is gone during teardown):
	 * before the first attempt, after every failed attempt and when the attempt budget ends. Each drain polls
	 * the core state once on the thread that runs HALT, so halt_seq reads S = drain, H = refused HALT, O = HALT 0. */
	{
		static const struct ps5wl_session_config budget = { .poll_ms = 10, .halt_timeout_ms = 250 };
		reset();
		halt_busy_remaining = 3;
		s = ps5wl_session_create(loop, ops, &fast, done, NULL);
		CHECK(s != NULL && ps5wl_session_start(s) == 0, "guest for the HALT drain sequence starts");
		halt_seq_begin();
		ps5wl_session_destroy(s);
		CHECK(strcmp(halt_seq, "SHSHSHSO") == 0, halt_seq);
		CHECK(strcmp(halt_seq, "SHSHSHSO") == 0, "HALT drains the core ring before the first attempt and after each of 3 refused attempts");
		reset();
		halt_busy_remaining = 4;      /* more than one 250 ms budget can hold at 100 ms per retry */
		halt_retry_override = 20;
		s = ps5wl_session_create(loop, ops, &budget, done, NULL);
		CHECK(s != NULL && ps5wl_session_start(s) == 0, "guest for the HALT budget drain sequence starts");
		halt_seq_begin();
		ps5wl_session_destroy(s);
		size_t seq_len = strlen(halt_seq), refused = 0;
		bool shaped = seq_len >= 2 && halt_seq[0] == 'S' && strcmp(halt_seq + seq_len - 2, "SO") == 0;
		for (size_t i = 0; i < seq_len; i++)
			if (halt_seq[i] == 'H') {
				refused++;
				shaped = shaped && halt_seq[i + 1] == 'S'; /* every refused attempt is followed by a drain */
			}
		CHECK(shaped && refused == 4 && strstr(halt_seq, "HSSS") != NULL, halt_seq);
		CHECK(shaped && refused == 4 && strstr(halt_seq, "HSSS") != NULL,
				"a drain follows every refused attempt, one more when the HALT budget is exhausted, one before each round");
		reset();
		halt_hard_fail_remaining = 1; /* a core rc that is neither EBUSY nor ETIMEDOUT */
		halt_retry_override = 20;
		s = ps5wl_session_create(loop, ops, &fast, done, NULL);
		CHECK(s != NULL && ps5wl_session_start(s) == 0, "guest for the non-retryable HALT rc starts");
		halt_seq_begin();
		ps5wl_session_destroy(s);
		CHECK(strcmp(halt_seq, "SHSSO") == 0, halt_seq);
		CHECK(strcmp(halt_seq, "SHSSO") == 0,
				"a non-retryable HALT rc is drained, returned at once as a refusal, and the next round succeeds");
		reset();
	}

#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB == 3072
	/* Actual 3 GiB session ops: 12 additive DONATE/QUERY calls at one
	 * reserved VA, then BOOT and full RETURN/release on orderly Quit. */
	reset();
	unsetenv("PS5WL_LKL_RAM_MIB");
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "windowed 3 GiB starts");
	CHECK(donated_bytes == (3072ull << 20) && donated_runs == 12 &&
			window_reservations == 11 && allocated_extents == 12 &&
			mapped_views == 0 && boot_ram_mib_seen == 3072 &&
			donated_flags == LKL_RAM_F_KLEAVES,
			"12 additive extents share a VA, donation survives the window unmap and BOOT");
	CHECK(donor_high_selected == 1 && donor_fallback_selected == 0 &&
			last_donor_search_start == (4ll << 30),
			"3 GiB windowed donation prefers >=4 GiB DirectMemory offsets");
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean && core_state == LKL_STATE_HALTED &&
			donated_bytes == 0 && donated_runs == 0 && allocated_extents == 0 &&
			mapped_views == 0 && strstr(trace, "RAM_RETURN,sce_release,") != NULL,
			"windowed Quit returns ALL physical runs before releasing them");
	ps5wl_session_destroy(s);
	reset();
	next_phys = 0x40000000LL;
	force_high_fail = 1;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "3 GiB windowed full-pool fallback starts");
	CHECK(donor_high_selected == 0 && donor_fallback_selected == 1 &&
			last_donor_search_start == 0 && donated_bytes == (3072ull << 20),
			"fallback uses the original full-pool search only after preferred range fails");
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean && allocated_extents == 0,
			"fallback releases every windowed donor extent on orderly Quit");
	ps5wl_session_destroy(s);
#elif defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB == 8192
	/* The GPU desktop's eight-GiB donor leaves room for RADV/Zink and
	 * virgl staging inside the PS5's twelve-GiB direct-memory pool. */
	reset();
	unsetenv("PS5WL_LKL_RAM_MIB");
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "8 GiB DMAP guest starts");
	CHECK(donated_bytes == (8192ull << 20) && donated_runs == 8 &&
			allocated_extents == 8 && mapped_views == 0 &&
			boot_ram_mib_seen == recipe_mib(8192) && donated_flags == LKL_RAM_F_DMAP &&
			window_reservations == 0 && alloc_calls == 8 &&
			failed_allocs == 0, "DONATE 8192 MiB, BOOT the recipe's RAM; eight mapped whole-GiB extents");
	CHECK(donor_high_selected == 0 && donor_fallback_selected == 1 &&
			last_donor_search_start == 0,
			"the pool-sized donation searches the whole pool");
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean && core_state == LKL_STATE_HALTED &&
			donated_bytes == 0 && donated_runs == 0 && allocated_extents == 0 &&
			mapped_views == 0 && strstr(trace, "RAM_RETURN,sce_release,") != NULL,
			"eight-GiB Quit returns every physical run before release");
	ps5wl_session_destroy(s);
#elif defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB == 12288
	/* The pool has room for twelve GiB beside the host's share, but only eleven GiB can be allocated: the session refuses to start, releases all eleven and
	 * never tries a smaller donation. */
	reset();
	unsetenv("PS5WL_LKL_RAM_MIB");
	alloc_ceiling = 11;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) < 0 && strstr(trace, "BOOT") == NULL &&
			alloc_calls == 12 && failed_allocs == 1 && pre_donate_releases == 11 &&
			allocated_extents == 0 && donated_runs == 0 && ps5wl_boot_errno == ENOMEM && strstr(ps5wl_boot_error, "Could not reserve 12288 MiB"),
			"a failed 12th GiB releases the eleven and refuses BOOT with a reason, no smaller retry");
	ps5wl_session_destroy(s);
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "12 GiB DMAP guest starts");
	CHECK(donated_bytes == (12288ull << 20) && donated_runs == 12 &&
			allocated_extents == 12 && mapped_views == 0 &&
			boot_ram_mib_seen == recipe_mib(12288) && donated_flags == LKL_RAM_F_DMAP &&
			window_reservations == 0 && last_donor_search_start == 0,
			"twelve aligned contiguous GiB donate, BOOT the recipe's RAM");
	/* The production-size session starts its 30 s read-only input probe before
	 * journal and Xorg followers; BOOT by itself does not start the follower. */
	ps5wl_session_log_booted();
	for (int i = 0; i < 30; ++i)
		ps5wl_session_log_poll();
	CHECK(input_spawn_calls == 1 && input_wait_calls == 1 &&
			sampler_spawn_calls == 3 && sampler_report_messages == 69 &&
			memory_sample_messages == 18,
			"production-size session captures stock SysRq and bounded memory pressure metrics every 10 seconds");
	CHECK(gpu_stall_spawn_calls == 0,
			"steady GPU request count at the greeter cannot trigger post-login stall diagnostics");
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean && core_state == LKL_STATE_HALTED &&
			donated_bytes == 0 && donated_runs == 0 && allocated_extents == 0 &&
			mapped_views == 0 && strstr(trace, "RAM_RETURN,sce_release,") != NULL,
			"DMAP Quit returns all accepted physical GiB before release");
	ps5wl_session_destroy(s);
#elif defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB == 4096
	/* Four physically 1 GiB-aligned extents use the core's WB DMAP route.
	 * The recipe's reserve is mandatory, so BOOT gets the recipe's RAM. */
	reset();
	unsetenv("PS5WL_LKL_RAM_MIB");
	probe_during_boot = 1;
	setenv("PS5WL_PROFILE_GUEST", "1", 1);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && !ps5wl_session_log_ready(), "ring polling disabled before core attach");
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "4 GiB DMAP guest starts");
	CHECK(log_during_boot == 1 && journal_during_boot == 0 &&
			ps5wl_session_log_ready(),
			"event loop drains the kernel ring during blocking BOOT, before journalctl");
	CHECK(donated_bytes == (4096ull << 20) && donated_runs == 4 &&
			allocated_extents == 4 && mapped_views == 0 &&
			boot_ram_mib_seen == recipe_mib(4096) && donated_flags == LKL_RAM_F_DMAP &&
			window_reservations == 0, "four aligned GiB extents, DMAP, BOOT the recipe's RAM");
	CHECK(gpu_stats_messages >= 1 && strstr(gpu_stats_line, "capset=128 threads=2") != NULL &&
			strstr(gpu_stats_line, "snd_ctl=3 snd_err=1 snd_tx=2 snd_done=1 snd_io_err=1 snd_bad=0") != NULL &&
			strstr(gpu_stats_line, "snd_pa_req=5 snd_pa_bytes=1920 snd_underflow=2 snd_timeout=1") != NULL,
			"GPU capset and PCI sound-queue counters polled during blocking BOOT");
	ps5wl_session_log_booted();
	ps5wl_session_log_poll();
	CHECK(guest_log_messages == 1 && strstr(guest_log_line, "Ubuntu 24.04 boot") != NULL,
			"guest console ring streams into the compositor log");
	CHECK(disk_journal_spawn_calls == 1 && disk_journal_wait_calls == 1,
			"session-start read-only EXT4/journal diagnostic is bounded and awaited once");
	CHECK(profile_graphics_tail_calls == 1,
			"graphics probes stream directly from current-boot X11 log, independently of benchmark service");
	ps5wl_session_log_poll();
	CHECK(guest_log_messages == 1, "the guest ring cursor does not duplicate lines");
	for (int i = 0; i < 8; i++) ps5wl_session_log_poll();
	CHECK(sampler_spawn_calls == 1 && sampler_wait_calls == 1 &&
			sampler_report_messages == 23 && sampler_lines_sent == 23 &&
			memory_sample_messages == 6 && journal_spawn_calls == 0 && xorg_spawn_calls == 0,
			"first 10-second read-only sampler emits bounded memory metrics before followers");
	sampler_pending = true;
	for (int i = 0; i < 10; i++) ps5wl_session_log_poll();
	CHECK(sampler_spawn_calls == 2 && sampler_wait_calls == 2 &&
			sampler_report_messages == 46 && memory_sample_messages == 12 &&
			journal_spawn_calls == 0,
			"second sampler starts at 20 seconds and is not yet reaped");
	for (int i = 0; i < 10; i++) ps5wl_session_log_poll();
	CHECK(journal_spawn_calls == 1 && xorg_spawn_calls == 1 && game_log_spawn_calls == 1 && quartet_spawn_calls == 1 &&
			fbdev_spawn_calls == 1 && fbdev_wait_calls == 1 && fbdev_status_messages == 1 &&
			input_spawn_calls == 1 && input_wait_calls == 1 &&
			sampler_spawn_calls == 2 && sampler_wait_calls == 12 &&
			sampler_report_messages == 46 && sampler_lines_sent == 46 &&
			memory_sample_messages == 12 &&
			plasma_log_messages == 1 && net_spawn_calls == 1 && net_wait_calls == 1,
			"30-second tick skips the running sampler; other diagnostics still run");
	CHECK(profile_tail_calls == 1 && profile_graphics_tail_calls == 1,
			"benchmark and graphics followers each stream their own guest logs");
	sampler_pending = false; /* It completed after missing the next sampling tick. */
	ps5wl_session_log_poll();
	const char *first_report = strstr(quartet_last_line, "guest-process: ");
	CHECK(quartet_log_messages == 1 && quartet_status_messages == 1 &&
			quartet_wait_calls == 1 && first_report != NULL &&
			strcmp(first_report, "guest-process: " QUARTET_SHMEM_REPORT("1000")) == 0,
			"first paired quartet/shmem report and shell status are awaited after Xorg exit");
	sigbus_log_enabled = 1;
	ps5wl_session_log_poll();
	CHECK(guest_log_messages == 2 && sigbus_chunks_sent == 2 &&         /* the forwarder joins the two chunks of the split line into ONE message (before guest_log.h each chunk was its own: 3) */
			strstr(guest_log_line, "BUS: journalctl") != NULL &&
			quartet_spawn_calls == 2 && quartet_wait_calls == 2 &&
			quartet_log_messages == 2 && quartet_status_messages == 2 &&
			strstr(quartet_last_line, QUARTET_SHMEM_REPORT("2000")) != NULL,
			"first LKL SIGBUS split across kernel-ring reads triggers immediate full quartet/shmem snapshot");
	ps5wl_session_log_poll();
	CHECK(quartet_spawn_calls == 2, "later kernel ring polls cannot repeat first-SIGBUS snapshot");
	login_log_enabled = 1;
	fake_gpu_requests = 120;
	fake_gpu_frames = 20;
	ps5wl_session_log_poll();
	CHECK(login_chunks_sent == 2 && quartet_spawn_calls == 2,
			"live SDDM PAM login marker split across CONSOLE reads does not snapshot early");
	for (int i = 0; i < 59; i++) ps5wl_session_log_poll();
	CHECK(sampler_spawn_calls == 8 && sampler_wait_calls == 19 &&
			sampler_report_messages == 184 && memory_sample_messages == 48,
			"late sampler is reaped and the next scheduled samples resume");
	CHECK(profile_census_calls == 1 && profile_ext_calls == 1 &&
			profile_perf_calls == 1 && profile_top_group == 1,
			"60-second census groups identical blocked syscall/sleep PCs and reads ext/perf once");
	ps5wl_session_trace_request();
	CHECK(profile_trace_calls == 1, "slow committed hardware frame starts exactly one guest trace");
	ps5wl_session_trace_request();
	CHECK(profile_trace_calls == 1, "active trace does not start a second capture");
	ps5wl_session_log_poll();
	CHECK(profile_trace_waits == 1 && profile_trace_calls == 1,
			"guest trace wait returns immediately when capture is still active");
	ps5wl_session_log_poll();
	CHECK(profile_trace_waits == 2 && profile_trace_calls == 1,
			"completed trace is reaped without blocking main loop");
	ps5wl_session_trace_request();
	CHECK(profile_trace_calls == 1, "trace cooldown prevents rapid repeats");

	ps5wl_session_log_poll();
	CHECK(net_spawn_calls == 1 && net_wait_calls == 3,
			"network readiness waits across main-loop polls and reports once per boot");
	CHECK(quartet_spawn_calls == 3 && quartet_wait_calls == 3 &&
			strstr(quartet_last_line, QUARTET_SHMEM_REPORT("3000")) != NULL,
			"login+60 polls snapshots both unabridged proc files once");
	CHECK(gpu_stall_spawn_calls == 0,
			"an idle desktop (frames and GPU requests both flat for 60 polls after login) never snapshots");
	fake_gpu_requests++; /* the guest keeps asking for GPU work while no frame reaches the screen (T1) */
	ps5wl_session_log_poll();
	CHECK(gpu_stall_spawn_calls == 1 && gpu_stall_wait_calls == 1,
			"after login, scanout frames flat while GPU requests rise: snapshot reads bounded proc wchan/stack once");
	for (int i = 0; i < 10; i++) { fake_gpu_requests++; ps5wl_session_log_poll(); }
	CHECK(gpu_stall_spawn_calls == 1,
			"a continuing stall does not repeat the snapshot within the minute");
	for (int i = 0; i < 10; i++) { fake_gpu_requests++; ps5wl_session_log_poll(); }
	CHECK(gpu_stall_spawn_calls == 1 && gpu_stall_wait_calls == 1,
			"twenty seconds into the stall there is still only the first snapshot");
	for (int i = 0; i < 50; i++) { fake_gpu_requests++; ps5wl_session_log_poll(); }
	CHECK(gpu_stall_spawn_calls == 2 && gpu_stall_wait_calls == 2,
			"a persistent post-login stall repeats once the minute is up");
	for (int i = 0; i < 15; i++) { fake_gpu_requests++; ps5wl_session_log_poll(); }
	CHECK(gpu_stall_spawn_calls == 2 && gpu_stall_wait_calls == 2,
			"and not again before the next minute");
	CHECK(quartet_spawn_calls == 3, "login+60 snapshot does not repeat");
	ps5wl_session_quit(s, false);
	CHECK(disk_journal_spawn_calls == 2 && disk_journal_wait_calls == 2,
			"session-end read-only EXT4/journal diagnostic precedes guest shutdown once");
	const char *last_report = strstr(quartet_last_line, "guest-process: ");
	CHECK(quartet_spawn_calls == 4 && quartet_wait_calls == 4 &&
			quartet_log_messages == 4 && quartet_status_messages == 4 &&
			last_report != NULL &&
			strcmp(last_report, "guest-process: " QUARTET_SHMEM_REPORT("4000")) == 0,
			"final paired quartet/shmem report and shell status are awaited before guest poweroff");
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean && donated_bytes == 0 &&
			allocated_extents == 0 && mapped_views == 0 && !ml_attached &&
			!ps5wl_session_log_ready(),
			"4 GiB DMAP returns all RAM, detaches, stops ring polling");
	ps5wl_session_destroy(s);
	unsetenv("PS5WL_PROFILE_GUEST");
	/* BOOT's kernel-map precheck may refuse a large guest; the app must
	 * return the accepted donation before releasing any GiB extent. */
	reset(); boot_rc = -ENOMEM; halt_busy_remaining = 1;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == -ENOMEM,
			"DMAP BOOT precheck refusal is reported");
	CHECK(strstr(trace, "BOOT,HALT(bound),HALT(bound),RAM_RETURN,sce_release,") != NULL &&
			donated_bytes == 0 && allocated_extents == 0 && mapped_views == 0 &&
			!ml_attached, "HALT EBUSY retains all GiB extents until retry succeeds, then returns/releases");
	ps5wl_session_destroy(s);
#endif
#if defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB == 64
	/* The core's BOOT reserves frames, then gates its FIRST virgl probe on
	 * the concurrent RAMMAP selftest; failure refuses BOOT, not just Xorg. */
	reset();
	setenv("PS5WL_GPU_VIRGL", "1", 1);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "virgl RAMMAP guest starts");
	CHECK(rammap_begin_calls == 1 && rammap_arm_calls == 1 &&
			strstr(trace, "RAM_DONATE,RAMMAP_BEGIN,BOOT,RAMMAP_ARM,") != NULL &&
			strstr(trace, "BRIDGE_ADD,RAMMAP_JOIN,") != NULL,
			"BOOT reserves guest frames then RAMMAP arms before guest virgl");
	ps5wl_session_quit(s, true);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean, "virgl RAMMAP session HALTs normally");
	ps5wl_session_destroy(s);
	reset();
	fake_rammap_arm_rc = -EIO;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == -ENODEV,
			"RAMMAP self-test refusal aborts BOOT before guest GPU probes");
	CHECK(rammap_begin_calls == 1 && rammap_arm_calls == 1 &&
			strstr(trace, "RAM_DONATE,RAMMAP_BEGIN,BOOT,RAMMAP_ARM,RAMMAP_JOIN,HALT(bound),") != NULL &&
			core_state != LKL_STATE_RUNNING,
			"BOOT gate rejects missing zero-copy capability; no degraded guest");
	ps5wl_session_destroy(s);
	unsetenv("PS5WL_GPU_VIRGL");
#endif
#if !defined(PS5WL_DONATE_MIB) || PS5WL_DONATE_MIB <= 256
	/* orderly session: attach -> [donate] -> BOOT (+ bridge) -> Quit: power button, the guest powers off, HALT, [RAM_RETURN + release], DETACH */
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL, "create");
	CHECK(ps5wl_session_start(s) == 0, "start");
	CHECK(strcmp(trace, "ml_attach,ml_fw_table_kernel,hello(CONTROL|ATTACH|BIND)," DON("sce_alloc,sce_alloc,sce_alloc,sce_alloc,RAM_DONATE,") "BOOT,BRIDGE_ADD,") == 0, "start order");
	CHECK(boot_ram_mib_seen == 48, "BOOT asked for the recipe's RAM");
	CHECK(core_state == LKL_STATE_RUNNING, "guest running");
#ifdef LKL_STATE_GUEST_CLOCK
	CHECK(core_origin_reads == 2 &&
			llabs((long long)(ps5_guest_clock_origin() - caller_origin_ns)) < 1000000,
			"BOOT waits for the guest clock and measures its origin on this process's clock, not the core's");
#else
	CHECK(core_origin_reads == 2 &&
			ps5_guest_clock_from_host_ns(core_origin_ns + 1234567890ull) == 1234567890ull,
			"BOOT waits until this guest clock origin is published and converts host timestamps");
#endif
	CHECK(fastpath_lines == 2, "BOOT reports raw and identity fastpath flags and counters from core snapshot");
	CHECK(disk_fs_logs == 1 && disk_fd_logs == 1,
			"read-only host image fstatfs, F_GETFL and fstat metadata logged before BOOT");
#ifdef PS5WL_DONATE_MIB
	CHECK(mapped_views == 0 && allocated_extents == 4 && donated_bytes == (64ull << 20), "donated 64 MiB in 4 extents, the app's views dropped");
	CHECK(donated_flags == LKL_RAM_F_KLEAVES, "session requested the console-proven write-back leaf arena, not DMAP");
#endif
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean, "session done clean");
	CHECK(strcmp(trace, "ml_attach,ml_fw_table_kernel,hello(CONTROL|ATTACH|BIND)," DON("sce_alloc,sce_alloc,sce_alloc,sce_alloc,RAM_DONATE,")
			"BOOT,BRIDGE_ADD,KEY_POWER,HALT(bound)," DON("RAM_RETURN,sce_release,sce_release,sce_release,sce_release,") "DETACH,ml_detach,") == 0,
			"quit order: power, HALT, [return, release], DETACH, ml_detach");
	CHECK(allocated_extents == 0 && donated_bytes == 0, "all direct memory returned and released");
	CHECK(polls == 2, "waited for the guest's own poweroff (2 STATE polls)");
	ps5wl_session_destroy(s);

	/* When the desktop shows its own power-key dialog, never time out into a forced HALT. */
	reset(); stop_after_polls = 1000000;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == 0, "start 2");
	ps5wl_session_quit(s, false);
	run_until_done(loop, 400); /* formerly the 300 ms deadline */
	CHECK(!done_called && strstr(trace, "KEY_POWER,") != NULL && strstr(trace, "HALT") == NULL,
			"power key leaves the guest in control; no timed HALT");
	ps5wl_session_quit(s, true);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean, "explicit Force off ends the guest");
	CHECK(strstr(trace, "KEY_POWER,HALT(bound)," DON("RAM_RETURN,sce_release,sce_release,sce_release,sce_release,") "DETACH,ml_detach,") != NULL,
			"explicit HALT then the same teardown");
	CHECK(allocated_extents == 0, "force off: everything released");
	ps5wl_session_destroy(s);

	/* loader attach refused: nothing taken, nothing to undo */
	reset(); ml_attach_rc = 12;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) < 0, "attach refusal fails the start");
	CHECK(strcmp(trace, "ml_attach,") == 0, "attach refusal: nothing else ran");
	ps5wl_session_destroy(s);

	/* The library attached but has no verified retained firmware table. */
	reset(); fake_fw_table = 0;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) < 0, "missing firmware table fails the start");
	CHECK(strcmp(trace, "ml_attach,ml_fw_table_kernel,ml_detach,") == 0,
			"missing firmware table: no core dispatch, library detached");
	ps5wl_session_destroy(s);

	/* the core rejects the hello: the library's attachment is unwound (ml_detach) and no control op ran */
	reset(); ml_hello_bad = 1;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) < 0, "hello refusal fails the start");
	CHECK(strcmp(trace, "ml_attach,ml_fw_table_kernel,hello(CONTROL|ATTACH|BIND),ml_detach,") == 0, "hello refusal: ml_detach, no control ops");
	ps5wl_session_destroy(s);

#ifdef PS5WL_DONATE_MIB
	/* direct memory exhausted: no extent stays allocated, BOOT never runs */
	reset(); alloc_fail = 1;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) < 0, "allocation failure fails the start");
	CHECK(strstr(trace, "BOOT") == NULL && allocated_extents == 0, "allocation failure: no BOOT, nothing left allocated");
	CHECK(strstr(trace, "HALT") != NULL && strstr(trace, "DETACH,ml_detach,") != NULL, "allocation failure: HALT and DETACH roll the attach back");
	ps5wl_session_destroy(s);

	/* core refuses the donation: library released everything, no BOOT, attach rolled back */
	reset(); donate_rc = -EINVAL;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == -EINVAL, "donation refusal code");
	CHECK(strstr(trace, "BOOT") == NULL && allocated_extents == 0 && mapped_views == 0, "donation refusal: no BOOT, no extent allocated, no view mapped");
	CHECK(strstr(trace, "DETACH,ml_detach,") != NULL, "donation refusal: detached");
	ps5wl_session_destroy(s);

	/* BOOT refused after a good donation: HALT, the donation is returned and released, detached */
	reset(); boot_rc = -ENOMEM;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == -ENOMEM, "BOOT refusal code");
	CHECK(strstr(trace, "BOOT,HALT(bound),RAM_RETURN,sce_release,sce_release,sce_release,sce_release,DETACH,ml_detach,") != NULL, "BOOT refusal: HALT, return, release, detach");
	CHECK(allocated_extents == 0 && donated_bytes == 0, "BOOT refusal: nothing left");
	ps5wl_session_destroy(s);

	/* the recipe asks for more RAM than was donated: the core refuses at BOOT, same rollback */
	reset(); setenv("PS5WL_LKL_RAM_MIB", "96", 1);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == -EINVAL, "recipe RAM larger than the donation is refused");
	CHECK(allocated_extents == 0 && donated_bytes == 0, "recipe RAM > donation: rolled back");
	ps5wl_session_destroy(s);
	setenv("PS5WL_LKL_RAM_MIB", "48", 1);
#else
	/* BOOT refused with no donation: HALT then DETACH */
	reset(); boot_rc = -ENOMEM;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == -ENOMEM, "BOOT refusal code");
	CHECK(strcmp(trace, "ml_attach,ml_fw_table_kernel,hello(CONTROL|ATTACH|BIND),BOOT,HALT(bound),DETACH,ml_detach,") == 0, "BOOT refusal: HALT, DETACH, ml_detach");
	ps5wl_session_destroy(s);
#endif

	/* the app dying or the compositor ending without a Quit: destroy() never leaves the guest running */
	/* This native-app opt-in enables real virgl while keeping global BOOT
	 * flags unchanged; an ordinary desktop still boots Venus-only. */
	setenv("PS5WL_GPU_VIRGL", "1", 1);
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
#ifdef PS5WL_DONATE_MIB
	CHECK(ps5wl_session_start(s) == 0, "donated virgl RAMMAP guest starts");
	CHECK(boot_gpu_flags_seen == LKL_BOOT_GPU_F_VIRGL &&
			rammap_begin_calls == 1 && rammap_arm_calls == 1,
			"native virgl opt-in reaches gated core GPU flags");
#else
	CHECK(ps5wl_session_start(s) == -EOPNOTSUPP &&
			rammap_begin_calls == 0, "no donated guest RAM cannot enable virgl");
#endif
	ps5wl_session_destroy(s);
	CHECK(core_state == LKL_STATE_HALTED && allocated_extents == 0 &&
			strstr(trace, "DETACH,ml_detach,") != NULL,
			"destroy after virgl gate HALTs, releases and detaches");
	unsetenv("PS5WL_GPU_VIRGL");
	/* Without an app-side RAM override, a compiled donor BOOTs on exactly its donation; plain stays at 192 MiB. */
	unsetenv("PS5WL_LKL_RAM_MIB");
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == 0, "default RAM session starts");
	CHECK(boot_gpu_flags_seen == 0, "default native BOOT keeps virgl disabled");
#ifdef PS5WL_DONATE_MIB
	CHECK(boot_ram_mib_seen == PS5WL_DONATE_MIB &&
			donated_flags == (PS5WL_DONATE_MIB == 4096 ? LKL_RAM_F_DMAP : LKL_RAM_F_KLEAVES),
			"compiled donated RAM is the BOOT default with selected donation mode");
#else
	CHECK(donated_flags == 0, "plain session never requested donation");
	CHECK(boot_ram_mib_seen == 192, "plain BOOT default stays 192 MiB");
#endif
	ps5wl_session_destroy(s);
	CHECK(core_state == LKL_STATE_HALTED && allocated_extents == 0, "default RAM session teardown");

#endif
	/* The core's opt-in gamepad/touchpad bridge is separate from Quit's
	 * keyboard event and rejects invalid batches before calling the core. */
	core_state = LKL_STATE_RUNNING;
	const struct ps5wl_pad_event pad_ev[2] = {
		{ .type = 3, .code = 0x2f, .value = 0 },
		{ .type = 1, .code = 0x14a, .value = 1 },
	};
	CHECK(ps5wl_session_post_input(LKL_INPUT_TOUCHPAD, pad_ev, 2) == 0 &&
			ps5wl_session_post_input(LKL_INPUT_GAMEPAD_4, pad_ev, 1) == 0 &&
			pad_input_calls == 2, "opt-in touchpad and gamepad events reach the core in bounded batches");
	CHECK(ps5wl_session_post_input(LKL_INPUT_MOUSE, pad_ev, 1) == 0 && pad_input_calls == 3,
			"the relative mouse's events reach the core like the touchpad's");
	CHECK(ps5wl_session_post_input(LKL_INPUT_KEYBOARD, pad_ev, 1) == 0 && pad_input_calls == 4,
			"the guest lane's key edges reach the core's keyboard like the mouse's events");
	pad_input_calls = 2;
	CHECK(ps5wl_session_post_input(LKL_INPUT_TOUCHPAD, pad_ev, 0) == -EINVAL &&
			ps5wl_session_post_input(LKL_INPUT_TOUCHPAD, pad_ev, LKL_INPUT_BATCH_MAX + 1) == -EINVAL &&
			ps5wl_session_post_input(LKL_INPUT_TABLET, pad_ev, 1) == -EINVAL &&
			pad_input_calls == 2, "invalid pad bridge batches never reach the core");
	struct ps5wl_pad_rumble rumble[PS5WL_PAD_COUNT];
	CHECK(ps5wl_session_pad_present(3, true, "DualSense Wireless Controller") == 0 &&
			ps5wl_session_pad_present(3, false, "DualSense Wireless Controller") == 0 &&
			ps5wl_session_pad_present(PS5WL_PAD_COUNT, true, NULL) == -EINVAL, "fourth gamepad can hotplug");
	CHECK(ps5wl_session_pad_rumble(rumble) == 0 && rumble[0].strong == 0 &&
			rumble[3].strong == 0xba00 && rumble[3].weak == 0x4300, "read all four FF outputs in player order");
	CHECK(ps5wl_session_pad_ds4_rumble(1, 0x1c66d2a15f3dull, 0xc0, 0x28) == -ENODEV &&
			ps5wl_session_pad_ds4_rumble(PS5WL_PAD_COUNT, 1, 1, 1) == -EINVAL, "DualShock 4 rumble reaches the core with its address, the core's answer back");
	/* A complete preflight precedes any input. The fake exposes guest
	 * process readiness independently of the key and touchpad bridge. */
	static const char recipe[] = "wait greeter\nclick 700 400\n"
		"login ubuntu/lkl-g-k1\nkey Enter\nwait kwin\n"
		"key Alt+Space\ntext glxgears\nkey Enter\n"
		"key Alt+Space\ntext vkcube\nkey Enter\nwait vkcube\n"
		"key Alt+Space\ntext konsole --hold -e glxinfo\nkey Enter\n"
		"delay 90\nlogout\nwait greeter\n";
	CHECK(ps5wl_session_script_submit(recipe, sizeof(recipe)-1) == -EINVAL,
			"default-off recipe refuses input");
	setenv("PS5WL_SCRIPTED_INPUT", "1", 1);
	char script_sock[PATH_MAX];
	CHECK(snprintf(script_sock,sizeof(script_sock),"%s/script.sock",dir) < (int)sizeof(script_sock),
			"test native socket path bounded");
	setenv("PS5WL_SCRIPT_SOCKET", script_sock, 1);
	script_test_mode=1;
	core_state=LKL_STATE_RUNNING;
	ps5wl_session_log_booted();
	ps5wl_session_log_poll(); /* the native diagnostics worker owns this tick; host fake runs it inline */
	CHECK(ps5wl_session_script_submit("key Enter\n",10) == -EINVAL &&
			ps5wl_session_script_submit("wait greeter\nlogin ubuntu/a\nkey Enter\n"
				"wait kwin\ntext sh\nlogout\n",
				sizeof("wait greeter\nlogin ubuntu/a\nkey Enter\n"
				"wait kwin\ntext sh\nlogout\n")-1) == -EINVAL &&
			script_input_events == 0,
			"illegal ordering and arbitrary command rejected before any bridge event");
	CHECK(ps5wl_session_script_submit(recipe,sizeof(recipe)-1) == 0,
			"bounded complete opt-in recipe accepted");
	ps5wl_session_script_test_tick();
	ps5wl_session_script_test_tick();
	CHECK(script_probes == 1 && script_input_events == 0,
			"no login or click before explicit greeter process readiness");
	script_greeter_ready=1;
	fake_gpu_frames=1; /* greeter has presented a frame */
	for(int i=0;i<9;i++) ps5wl_session_script_test_tick();
	unsigned before_kwin=script_input_events;
	CHECK(before_kwin>0 && !script_kwin_ready && script_probes>=3,
			"username/password and Enter follow greeter; KRunner withheld until KWin");
	script_kwin_ready=script_plasma_ready=1;
	fake_gpu_requests++;
	fake_gpu_frames++; /* KWin has made fresh GPU requests and presented */
	for(int i=0;i<24;i++) ps5wl_session_script_test_tick();
	unsigned before_cube=script_input_events;
	CHECK(before_cube>before_kwin && !ps5wl_session_script_test_at_delay(),
			"vkcube must run and gain fresh GPU work before glxinfo/90-second observation");
	script_vkcube_ready=1;
	fake_gpu_requests++;
	fake_gpu_frames++;
	for(int i=0;i<24 && !ps5wl_session_script_test_at_delay();i++)
		ps5wl_session_script_test_tick();
	CHECK(ps5wl_session_script_test_at_delay(),
			"glxinfo launched via Konsole only after vkcube readiness");
	unsigned before_delay=script_input_events;
	for(int i=0;i<3;i++) ps5wl_session_script_test_tick();
	CHECK(script_input_events==before_delay && ps5wl_session_script_test_at_delay(),
			"90-second dwell is nonblocking and prevents early logout");
	ps5wl_session_script_test_skip_delay();
	for(int i=0;i<8;i++) ps5wl_session_script_test_tick();
	int mouse_down=0,mouse_up=0,alt_space=0,ctrl_alt_delete=0;
	int held[256]={0}, balanced=1;
	for(unsigned i=0;i<script_input_events;i++) {
		const struct lkl_input_event *e=&script_input[i];
		if(e->type==1 && e->code==0x110) {
			if(e->value) mouse_down++; else mouse_up++;
		}
		if(script_input_kind[i]!=LKL_INPUT_KEYBOARD || e->type!=1) continue;
		if(e->code>=256 || (e->value!=0 && e->value!=1)) {balanced=0; continue;}
		if((e->value && held[e->code]) || (!e->value && !held[e->code])) balanced=0;
		held[e->code]=e->value;
		if(i>=1 && e->code==57 && e->value==1 &&
				script_input[i-1].code==56 && script_input[i-1].value==1)
			alt_space++;
		if(i>=2 && e->code==111 && e->value==1 &&
				script_input[i-2].code==29 && script_input[i-1].code==56)
			ctrl_alt_delete++;
	}
	for(unsigned i=0;i<256;i++) if(held[i]) balanced=0;
	CHECK(balanced && mouse_down==2 && mouse_up==2 &&
			alt_space==3 && ctrl_alt_delete==1 && before_kwin<script_input_events,
			"fake core receives balanced keyboard modifiers and touchpad click in order");
	unsigned finished_events=script_input_events;
	ps5wl_session_script_test_tick();
	CHECK(script_input_events==finished_events,
			"finished recipe never repeats input");
	script_greeter_ready=0;
	CHECK(ps5wl_session_script_submit(recipe,sizeof(recipe)-1)==0,
			"second recipe accepted after completion");
	ps5wl_session_script_test_expire();
	ps5wl_session_script_test_tick();
	CHECK(script_input_events==finished_events,
			"expired greeter wait fails closed before any new bridge event");
	struct sockaddr_un script_addr={.sun_family=AF_UNIX};
	CHECK(strlen(script_sock)<sizeof(script_addr.sun_path),
			"native socket fits sockaddr_un");
	strcpy(script_addr.sun_path,script_sock);
	int script_fd=socket(AF_UNIX,SOCK_STREAM,0);
	int connected=script_fd>=0 && connect(script_fd,(void *)&script_addr,sizeof(script_addr))==0;
	CHECK(connected, "opt-in compositor native script channel opens");
	if(connected) {
		char reply=0;
		CHECK(write(script_fd,recipe,sizeof(recipe)-1)==sizeof(recipe)-1 &&
				shutdown(script_fd,SHUT_WR)==0,
				"complete recipe delivered over native socket");
		ps5wl_session_script_test_tick();
		CHECK(read(script_fd,&reply,1)==1 && reply=='Y' &&
				script_input_events==finished_events,
				"native channel acknowledges preflight before greeter readiness");
		close(script_fd);
	}
	if(script_fd>=0 && !connected) close(script_fd);
	ps5wl_session_script_test_close();
	unsetenv("PS5WL_SCRIPT_SOCKET");
	unsetenv("PS5WL_SCRIPTED_INPUT");
	core_state = LKL_STATE_HALTED;
#ifdef PS5WL_BOOT_RECIPE_TEST
	/* Match, mismatch, and inaccessible underlay remain project-local:
	 * tests never modify production /data or /user/data mounts. */
	char data_prefix[PATH_MAX], under_dir[PATH_MAX], under_prefix[PATH_MAX], under_img[PATH_MAX];
	const char *basename = strrchr(img, '/');
	CHECK(basename != NULL, "host image name has a parent");
	CHECK(snprintf(data_prefix, sizeof(data_prefix), "%s/", tmpdir) < (int)sizeof(data_prefix) &&
			snprintf(under_dir, sizeof(under_dir), "%s/underlying", tmpdir) < (int)sizeof(under_dir) &&
			snprintf(under_prefix, sizeof(under_prefix), "%s/underlying/", tmpdir) < (int)sizeof(under_prefix) &&
			snprintf(under_img, sizeof(under_img), "%s/underlying/%s", tmpdir, basename + 1) < (int)sizeof(under_img),
			"host data and underlay paths bounded");
	CHECK(mkdir(under_dir, 0700) == 0 && link(img, under_img) == 0, "hardlinked underlay aliases original image");
	setenv("PS5WL_TEST_DATA_PREFIX", data_prefix, 1);
	setenv("PS5WL_TEST_UNDERLYING_PREFIX", under_prefix, 1);
	setenv("PS5WL_LKL_TRY_UNDERLYING", "1", 1);
	reset();
	CHECK(ps5wl_session_boot_core(0) == 0 && disk_underlying_selected == 1 &&
			disk_selected_original == 0 && disk_identity_mismatch == 0,
			"identical st_dev and st_ino select underlying image");
	setenv("PS5WL_TEST_FAKE_DEV_MISMATCH", "1", 1);
	setenv("PS5WL_TEST_NULLFS", "1", 1);
	reset();
	CHECK(ps5wl_session_boot_core(0) == 0 && disk_underlying_selected == 1 &&
			disk_nullfs_selected == 1 && disk_content_matches == 1,
			"verified /data nullfs accepts matching inode/type/size/mtime/content despite differing device numbers");
	unsetenv("PS5WL_TEST_NULLFS");
	reset();
	CHECK(ps5wl_session_boot_core(0) == 0 && disk_underlying_selected == 0 &&
			disk_selected_original == 1 && disk_identity_mismatch == 1,
			"wrong mount rejects cross-device underlay despite matching inode and content");
	unsetenv("PS5WL_TEST_FAKE_DEV_MISMATCH");
	setenv("PS5WL_TEST_NULLFS", "1", 1);
	CHECK(unlink(under_img) == 0, "remove hardlinked underlay");
	fd = open(under_img, O_CREAT | O_RDWR | O_EXCL, 0600);
	CHECK(fd >= 0 && ftruncate(fd, 1 << 20) == 0, "create a different underlay image");
	if (fd >= 0) close(fd);
	/* Both edge windows must be consulted; unchanged sizes or a matching
	 * first block must not conceal corruption at the end of a sparse image. */
	int original_fd = open(img, O_RDONLY);
	fd = open(under_img, O_RDWR);
	const char bad = 'X', zero = '\0';
	CHECK(original_fd >= 0 && fd >= 0 && pwrite(fd, &bad, 1, 0) == 1 &&
			ps5wl_boot_test_edges(original_fd, fd, 1 << 20) == -EILSEQ,
			"first 64 KiB mismatch rejects underlying content");
	CHECK(pwrite(fd, &zero, 1, 0) == 1 &&
			pwrite(fd, &bad, 1, (1 << 20) - 1) == 1 &&
			ps5wl_boot_test_edges(original_fd, fd, 1 << 20) == -EILSEQ,
			"last 64 KiB mismatch rejects underlying content");
	if (original_fd >= 0) close(original_fd);
	if (fd >= 0) close(fd);
	reset();
	CHECK(ps5wl_session_boot_core(0) == 0 && disk_underlying_selected == 0 &&
			disk_selected_original == 1 && disk_identity_mismatch == 1,
			"different inode preserves original /data image");
	CHECK(unlink(under_img) == 0, "remove different underlay");
	reset();
	CHECK(ps5wl_session_boot_core(0) == 0 && disk_underlying_selected == 0 &&
			disk_selected_original == 1 && disk_open_failed == 1,
			"inaccessible underlying path preserves original /data image");
	unsetenv("PS5WL_LKL_TRY_UNDERLYING");
	unsetenv("PS5WL_TEST_DATA_PREFIX");
	unsetenv("PS5WL_TEST_UNDERLYING_PREFIX");
	unsetenv("PS5WL_TEST_NULLFS");
	rmdir(under_dir);
#endif
	/* A guest SPAWN deliberately takes longer than the PS5's three-second
	 * main-loop watchdog. The diagnostic worker owns it while the Wayland
	 * loop keeps dispatching its heartbeat timer; busy requests are skipped
	 * instead of queued and replayed during desktop activity. */
	reset();
	setenv("PS5WL_LKL_RAM_MIB", "48", 1);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_start(s) == 0,
			"diagnostics slow-SPAWN fixture guest starts");
	CHECK(ps5wl_session_diag_start(loop) == 0,
			"diagnostics worker starts on the fake core");
	ps5wl_session_log_booted();
	diag_heartbeat_timer = wl_event_loop_add_timer(loop, diag_heartbeat_tick, NULL);
	CHECK(diag_heartbeat_timer != NULL &&
			wl_event_source_timer_update(diag_heartbeat_timer, 10) == 0,
			"independent main-loop heartbeat timer armed");
	atomic_store(&slow_guest_spawn_entered, 0);
	atomic_store(&slow_guest_spawn_ms, 3200);
	ps5wl_session_diag_request();
	for (int i = 0; i < 100 && !atomic_load(&slow_guest_spawn_entered); ++i)
		wl_event_loop_dispatch(loop, 10);
	CHECK(atomic_load(&slow_guest_spawn_entered),
			"diagnostic worker enters deliberately slow guest SPAWN");
	for (int i = 0; i < 40; ++i) {
		ps5wl_session_diag_request();
		wl_event_loop_dispatch(loop, 10);
	}
	CHECK(diag_heartbeat_count >= 10 && !journal_spawn_calls,
			"main loop stays live while the guest SPAWN blocks diagnostics worker");
	if (diag_heartbeat_timer) wl_event_source_remove(diag_heartbeat_timer);
	diag_heartbeat_timer = NULL;
	CHECK(ps5wl_session_diag_stop() == 0 && disk_journal_spawn_calls == 1 &&
			journal_spawn_calls == 0,
			"worker finishes slow snapshot exactly once before DETACH");
	ps5wl_session_diag_cleanup();
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean, "diagnostics worker guest tears down cleanly");
	ps5wl_session_destroy(s);
	/* BOOT prints a five-record ledger while its caller is still inside the
	 * recipe. A dedicated worker must forward the split end marker and return
	 * to the legacy tick queue before the four-second fallback. */
	reset();
	atomic_store(&ledger_test_mode, 1);
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL && ps5wl_session_diag_start(loop) == 0,
			"ledger reader starts before BOOT");
	CHECK(s != NULL && ps5wl_session_start(s) == 0, "ledger guest starts");
	ps5wl_session_log_booted();
	for (int i = 0; i < 35 && atomic_load(&ledger_host_records) < 5; i++)
		wl_event_loop_dispatch(loop, 10);
	CHECK(atomic_load(&ledger_host_records) == 5 &&
			atomic_load(&ledger_first_ms) >= 0 &&
			atomic_load(&ledger_first_ms) < 250,
			"all five ledger records forwarded from BOOT without waiting for the 1s timer");
	for (int i = 0; i < 30; ++i) {
		ps5wl_session_diag_request();
		wl_event_loop_dispatch(loop, 10);
	}
	CHECK(ps5wl_session_diag_stop() == 0, "ledger worker stops");
	CHECK(disk_journal_spawn_calls == 1,
			"split ledger end returns worker to normal diagnostics before 4s");
	ps5wl_session_diag_cleanup();
	atomic_store(&ledger_test_mode, 0);
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean, "ledger guest tears down cleanly");
	ps5wl_session_destroy(s);
	unlink(img); rmdir(dir);
	wl_event_loop_destroy(loop);
	if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
	puts("session_ps5: all checks passed");
	return 0;
}
