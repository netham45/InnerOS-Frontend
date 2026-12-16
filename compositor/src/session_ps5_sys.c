/* The raw private syscall 210 into the attached core (PS5 only).  Kept out of session_ps5.c so a host test can link a fake core instead. */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION

#include "lkl_core_abi.h"
#include "runtime.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

int ps5wl_boot_errno;

#ifdef PS5WL_BOOT_RECIPE_TEST
/* Host fake of only the raw dispatch; BOOT accounting still uses this adapter. */
int ps5wl_core_ctl_raw(unsigned op, void *args);
#else
#include "backend/ps5/ps5.h"
#include <wlr/util/log.h>

#define CTL_SYSCALL 210

/* The carry flag carries a positive FreeBSD errno in rax. */
static inline int ps5wl_core_ctl_raw(unsigned op, void *args) {
	register uint64_t rax __asm__("rax") = CTL_SYSCALL;
	register uint64_t rdi __asm__("rdi") = op;
	register uint64_t rsi __asm__("rsi") = (uint64_t)(uintptr_t)args;
	register uint64_t rdx __asm__("rdx") = 0;
	unsigned char carry;

	__asm__ volatile("syscall\n\tsetc %[cf]" : "+a"(rax), "+D"(rdi), "+S"(rsi), "+d"(rdx), [cf] "=qm"(carry)
			: : "rcx", "r8", "r9", "r10", "memory", "cc");
	return carry ? -(int)rax : 0;
}
#endif

/* R2: the ctl ledger.  Every core ctl call, whoever makes it (the diagnostics worker, the BOOT worker, gpud's RAMMAP adapter, the compositor), passes
 * through ps5wl_core_ctl, so a stuck call has an owner and an age that the frontend beacon (fe_beacon.c, watchdog thread) can read without any lock:
 * `fe: ctl op=<name> n err us_sum us_max` per op that moved, `ctl_inflight=op/cmd@tid:age_ms` for the oldest call still inside the core, and the
 * RAMMAP counters the core returns in every reply (`mapped_bytes nmaps nwindows pt_pages quiesce`), which the library's callers discard. */
#define FE_CTL_OPS 24u
#define FE_CTL_SLOTS 8u
static const char *const fe_ctl_names[] = {
	"none", "init", "boot", "halt", "state", "spawn", "wait", "log_read", "snapshot", "frame_read", "reset", "attach",
	"lifecycle", "console", "bridge", "detach", "prepare", "ram", "rammap", "dmempool", "balloon",
};
static struct {
	atomic_ullong n, err, us_sum, us_max;
	unsigned long long reported;   /* beacon thread only */
} fe_ctl_op[FE_CTL_OPS];
static struct {
	atomic_uint state;             /* 0 free, 1 being filled, 2 live */
	atomic_uint op, cmd;
	atomic_ullong tid, start_ns;
} fe_ctl_slot[FE_CTL_SLOTS];
static struct {
	atomic_ullong replies, mapped_bytes;
	atomic_uint nmaps, nwindows, pt_pages, quiesce;
} fe_ctl_rammap;

static uint64_t fe_ctl_now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The second word of the ops that carry a sub-command: size, then cmd / kind / action. */
static unsigned fe_ctl_cmd(unsigned op, const void *args) {
	if (!args)
		return 0;
	switch (op) {
	case LKL_CTL_SNAPSHOT: case LKL_CTL_BRIDGE: case LKL_CTL_RAM: case LKL_CTL_RAMMAP:
	case LKL_CTL_DMEMPOOL: case LKL_CTL_BALLOON: {
		uint32_t words[2];
		memcpy(words, args, sizeof(words));
		return words[1];
	}
	default:
		return 0;
	}
}

static int fe_ctl_begin(unsigned op, const void *args, uint64_t start_ns) {
	for (unsigned i = 0; i < FE_CTL_SLOTS; i++) {
		unsigned free_state = 0;
		if (atomic_compare_exchange_strong_explicit(&fe_ctl_slot[i].state, &free_state, 1,
				memory_order_acq_rel, memory_order_relaxed)) {
			atomic_store_explicit(&fe_ctl_slot[i].op, op, memory_order_relaxed);
			atomic_store_explicit(&fe_ctl_slot[i].cmd, fe_ctl_cmd(op, args), memory_order_relaxed);
			atomic_store_explicit(&fe_ctl_slot[i].tid, (unsigned long long)(uintptr_t)pthread_self(), memory_order_relaxed);
			atomic_store_explicit(&fe_ctl_slot[i].start_ns, start_ns, memory_order_relaxed);
			atomic_store_explicit(&fe_ctl_slot[i].state, 2, memory_order_release);
			return (int)i;
		}
	}
	return -1;   /* every slot busy: the call is still counted, only its in-flight record is lost */
}

static void fe_ctl_end(int slot, unsigned op, const void *args, int rc, uint64_t start_ns) {
	if (slot >= 0)
		atomic_store_explicit(&fe_ctl_slot[slot].state, 0, memory_order_release);
	const uint64_t us = (fe_ctl_now_ns() - start_ns) / 1000u;
	const unsigned at = op < FE_CTL_OPS ? op : FE_CTL_OPS - 1;
	atomic_fetch_add_explicit(&fe_ctl_op[at].n, 1, memory_order_relaxed);
	if (rc < 0)
		atomic_fetch_add_explicit(&fe_ctl_op[at].err, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&fe_ctl_op[at].us_sum, us, memory_order_relaxed);
	unsigned long long seen = atomic_load_explicit(&fe_ctl_op[at].us_max, memory_order_relaxed);
	while (us > seen && !atomic_compare_exchange_weak_explicit(&fe_ctl_op[at].us_max, &seen, us,
			memory_order_relaxed, memory_order_relaxed)) {}
	if (op == LKL_CTL_RAMMAP && rc == 0 && args) {
		const struct lkl_ctl_rammap_args *r = args;
		atomic_store_explicit(&fe_ctl_rammap.mapped_bytes, r->mapped_bytes, memory_order_relaxed);
		atomic_store_explicit(&fe_ctl_rammap.nmaps, r->nmaps, memory_order_relaxed);
		atomic_store_explicit(&fe_ctl_rammap.nwindows, r->nwindows, memory_order_relaxed);
		atomic_store_explicit(&fe_ctl_rammap.pt_pages, r->pt_pages, memory_order_relaxed);
		atomic_store_explicit(&fe_ctl_rammap.quiesce, r->quiesce, memory_order_relaxed);
		atomic_fetch_add_explicit(&fe_ctl_rammap.replies, 1, memory_order_relaxed);
	}
}

/* "0", or op/cmd@tid:age_ms of the oldest ctl call inside the core now. */
int ps5wl_fe_ctl_inflight(char *buf, size_t cap);
int ps5wl_fe_ctl_inflight(char *buf, size_t cap) {
	const uint64_t now = fe_ctl_now_ns();
	unsigned best = FE_CTL_SLOTS;
	uint64_t best_start = UINT64_MAX;
	unsigned best_op = 0, best_cmd = 0;
	unsigned long long best_tid = 0;
	for (unsigned i = 0; i < FE_CTL_SLOTS; i++) {
		if (atomic_load_explicit(&fe_ctl_slot[i].state, memory_order_acquire) != 2)
			continue;
		const uint64_t start = atomic_load_explicit(&fe_ctl_slot[i].start_ns, memory_order_relaxed);
		if (start < best_start) {
			best = i;
			best_start = start;
			best_op = atomic_load_explicit(&fe_ctl_slot[i].op, memory_order_relaxed);
			best_cmd = atomic_load_explicit(&fe_ctl_slot[i].cmd, memory_order_relaxed);
			best_tid = atomic_load_explicit(&fe_ctl_slot[i].tid, memory_order_relaxed);
		}
	}
	if (best == FE_CTL_SLOTS)
		return snprintf(buf, cap, "0");
	const char *name = best_op < sizeof(fe_ctl_names) / sizeof(fe_ctl_names[0]) ? fe_ctl_names[best_op] : "op";
	return snprintf(buf, cap, "%s/%u@%llx:%llu", name, best_cmd, best_tid & 0xffffffull,
			now > best_start ? (unsigned long long)((now - best_start) / 1000000u) : 0ull);
}

/* One '\n' separated `ctl op=...` line per op whose count moved since the last call (beacon thread only), then the latest RAMMAP reply as seen by the
 * ledger: the beacon prints each line behind "fe: ".  Returns the number of lines. */
int ps5wl_fe_ctl_lines(char *buf, size_t cap);
int ps5wl_fe_ctl_lines(char *buf, size_t cap) {
	size_t used = 0;
	int lines = 0;
	if (cap)
		buf[0] = '\0';
	for (unsigned i = 0; i < FE_CTL_OPS && used < cap; i++) {
		const unsigned long long n = atomic_load_explicit(&fe_ctl_op[i].n, memory_order_relaxed);
		if (n == fe_ctl_op[i].reported)
			continue;
		fe_ctl_op[i].reported = n;
		const int w = snprintf(buf + used, cap - used, "%sctl op=%s n=%llu err=%llu us_sum=%llu us_max=%llu", lines ? "\n" : "",
				i < sizeof(fe_ctl_names) / sizeof(fe_ctl_names[0]) ? fe_ctl_names[i] : "other", n,
				atomic_load_explicit(&fe_ctl_op[i].err, memory_order_relaxed),
				atomic_load_explicit(&fe_ctl_op[i].us_sum, memory_order_relaxed),
				atomic_load_explicit(&fe_ctl_op[i].us_max, memory_order_relaxed));
		if (w < 0 || (size_t)w >= cap - used)
			break;
		used += (size_t)w;
		lines++;
	}
	return lines;
}

/* The latest LKL_CTL_RAMMAP reply: bytes, live mappings, open windows, page-table pages, barrier state.  Returns the reply count (0: none yet). */
unsigned long long ps5wl_fe_ctl_rammap_reply(unsigned long long *mapped_bytes, unsigned *nmaps, unsigned *nwindows,
		unsigned *pt_pages, unsigned *quiesce);
unsigned long long ps5wl_fe_ctl_rammap_reply(unsigned long long *mapped_bytes, unsigned *nmaps, unsigned *nwindows,
		unsigned *pt_pages, unsigned *quiesce) {
	*mapped_bytes = atomic_load_explicit(&fe_ctl_rammap.mapped_bytes, memory_order_relaxed);
	*nmaps = atomic_load_explicit(&fe_ctl_rammap.nmaps, memory_order_relaxed);
	*nwindows = atomic_load_explicit(&fe_ctl_rammap.nwindows, memory_order_relaxed);
	*pt_pages = atomic_load_explicit(&fe_ctl_rammap.pt_pages, memory_order_relaxed);
	*quiesce = atomic_load_explicit(&fe_ctl_rammap.quiesce, memory_order_relaxed);
	return atomic_load_explicit(&fe_ctl_rammap.replies, memory_order_relaxed);
}

static int ps5wl_core_ctl_dispatch(unsigned op, void *args) {
	if (op != LKL_CTL_BOOT)
		return ps5wl_core_ctl_raw(op, args);
#ifndef PS5WL_BOOT_RECIPE_TEST
	const struct lkl_ctl_boot_args *boot = args;
	wlr_log(WLR_INFO, "session: entering core BOOT syscall root_size=%llu ram=%llu gpu_flags=%#x thread=%p stack=%p",
			(unsigned long long)boot->disks[0].size,
			(unsigned long long)boot->ram_bytes, boot->gpu_flags,
			(void *)(uintptr_t)pthread_self(), (void *)&boot);
	ps5_safety_boot_begin();
#endif
	int rc = ps5wl_core_ctl_raw(op, args);
	ps5wl_boot_errno = rc < 0 ? -rc : 0;
#ifndef PS5WL_BOOT_RECIPE_TEST
	ps5_safety_boot_end();
	wlr_log(WLR_INFO, "session: core BOOT syscall returned rc=%d", rc);
#endif
	return rc;
}

/* Returns 0 or negative errno. Do not mistake recipe or BRIDGE errors for BOOT. */
int ps5wl_core_ctl(unsigned op, void *args) {
	const uint64_t start = fe_ctl_now_ns();
	const int slot = fe_ctl_begin(op, args, start);
	const int rc = ps5wl_core_ctl_dispatch(op, args);
	fe_ctl_end(slot, op, args, rc, start);
	return rc;
}

#endif
