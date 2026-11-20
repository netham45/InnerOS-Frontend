/*
 * The REAL PS5 session code path on the host: src/session.c + src/session_ps5.c + Ps5Mem's donation library (ps5/app/ps5wl_donate.c) + Ps5Core's BOOT recipe
 * (ps5/app/ps5wl_boot_core.c), against fakes of everything below them: the loader's ml_attach/ml_dispatch/ml_detach, the sce* direct-memory calls and the core's
 * syscall-210 control ops (a small model of the core: states, RAM table, BOOT/HALT/DETACH, the KEY_POWER virtio-input event).
 *
 * Built twice by session_ps5.sh: with the donation (-DPS5WL_DONATE_MIB=64) and without (bring-up RAM from VM domain 0).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>

#include "../src/session.h"
#include "../src/session_ops.h"
#include "lkl_core_abi.h"
#include "lkl_bridge_abi.h"
#include "ml_lib.h"

static int failures;
#define CHECK(cond, what) do { if (!(cond)) { fprintf(stderr, "FAIL %s (line %d)\n", what, __LINE__); failures++; } } while (0)

/* ---- the trace every fake appends to ---- */
static char trace[1024];
static void note(const char *what) {
	strncat(trace, what, sizeof(trace) - strlen(trace) - 1);
	strncat(trace, ",", sizeof(trace) - strlen(trace) - 1);
}

/* ---- wlroots log stand-in ---- */
void _wlr_log(int importance, const char *fmt, ...) { (void)importance; (void)fmt; }

/* ---- loader library fake ---- */
static int ml_attached, ml_attach_rc, ml_hello_bad;
int ml_attach(void) { note("ml_attach"); if (ml_attach_rc == 0) ml_attached = 1; return ml_attach_rc; }
uint64_t ml_dispatch(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t *rdx_out, unsigned char *carry) {
	const uint64_t stage = a2 & 0xff, flags = a2 >> 20;
	int ok = ml_attached && op == 2 && a1 == 0x1000 && a3 == 0x2000 && a4 == (uint64_t)getpid() && a5 == 0x3145524f434c4b4cULL && stage == 5 &&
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
static int alloc_fail;
int32_t sceKernelAllocateDirectMemory(int64_t s, int64_t e, size_t len, size_t align, int type, int64_t *phys) {
	(void)s; (void)e; (void)align;
	if (alloc_fail || type != 12) return -1;
	*phys = next_phys; next_phys += (int64_t)len; allocated_extents++; note("sce_alloc");
	return 0;
}
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t len) { (void)start; (void)len; allocated_extents--; note("sce_release"); return 0; }
int32_t sceKernelMapDirectMemory(void **address, size_t len, int prot, int flags, int64_t phys, size_t align) {
	(void)prot; (void)flags; (void)phys; (void)align;
	*address = aligned_alloc(16384, len); mapped_views++; return *address ? 0 : -1;
}
int64_t sceKernelGetDirectMemorySize(void) { return 12ll << 30; }
int32_t sceKernelAvailableDirectMemorySize(int64_t s, int64_t e, size_t align, int64_t *start, size_t *avail) {
	(void)s; (void)e; (void)align; *start = 0; *avail = (size_t)((12ll << 30) - (int64_t)allocated_extents * (16ll << 20)); return 0;
}
int32_t sceKernelMunmap(void *address, size_t len) { (void)len; free(address); mapped_views--; return 0; }

/* ---- the core ---- */
static enum lkl_state core_state;
static uint64_t donated_bytes;
static int boot_rc, donate_rc, stop_after_polls, polls, power_seen, detach_rc;
static unsigned donated_flags;
static unsigned boot_ram_mib_seen;
int ps5wl_core_ctl(unsigned op, void *args) {
	switch (op) {
	case LKL_CTL_RAM: {
		struct lkl_ctl_ram_args *a = args;

		if (a->size < sizeof(*a)) return -EINVAL;
		if (a->cmd == LKL_RAM_DONATE) {
			unsigned i;

			note("RAM_DONATE");
			donated_flags = a->flags;
			if (a->flags != LKL_RAM_F_KLEAVES) return -EINVAL;
			if (donate_rc) { a->why = 7; return donate_rc; }
			if (core_state == LKL_STATE_RUNNING) return -EBUSY;
			for (i = 0; i < a->count; i++) donated_bytes += a->ext[i].len;
			a->donated = donated_bytes; a->nruns = a->count;
			return 0;
		}
		if (a->cmd == LKL_RAM_RETURN) {
			note("RAM_RETURN");
			if (core_state == LKL_STATE_RUNNING || core_state == LKL_STATE_HALTING) return -EBUSY;   /* never while a guest runs on it */
			donated_bytes = 0;
			return 0;
		}
		if (a->cmd == LKL_RAM_QUERY) { a->donated = donated_bytes; a->nruns = donated_bytes ? 1 : 0; return 0; }
		return -EINVAL;
	}
	case LKL_CTL_BOOT: {
		struct lkl_ctl_boot_args *a = args;

		note("BOOT");
		boot_ram_mib_seen = (unsigned)(a->ram_bytes >> 20);
		if (boot_rc) return boot_rc;
		if (donated_bytes && a->ram_bytes > donated_bytes) return -ENOMEM;     /* BOOT takes its RAM from the donation */
		if (a->gpu_scanout_w == 0) return -EINVAL;                              /* the scanout brings the virtio-input keyboard */
		core_state = LKL_STATE_RUNNING;
		return 0;
	}
	case LKL_CTL_BRIDGE: {
		struct lkl_ctl_bridge_args *a = args;

		if (a->action == LKL_BRIDGE_A_ADD) { note("BRIDGE_ADD"); return 0; }
		if (a->action == LKL_BRIDGE_A_INPUT) {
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
		if (power_seen && core_state == LKL_STATE_RUNNING && ++polls >= stop_after_polls) core_state = LKL_STATE_HALTED;   /* the guest's own poweroff */
		a->state = core_state;
		return 0;
	}
	case LKL_CTL_HALT: {
		struct lkl_ctl_halt_args *a = args;

		if (a->size < sizeof(*a)) return -EINVAL;
		note(a->flags & LKL_HALT_F_BOUND_BODY ? "HALT(bound)" : "HALT");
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

static void reset(void) {
	trace[0] = 0; ml_attached = 0; ml_attach_rc = 0; ml_hello_bad = 0; allocated_extents = 0; mapped_views = 0; alloc_fail = 0;
	(void)mapped_views;
	core_state = LKL_STATE_NONE; donated_bytes = 0; donated_flags = 0; boot_rc = 0; donate_rc = 0; stop_after_polls = 2; polls = 0; power_seen = 0; detach_rc = 0;
	done_called = false; done_clean = false; boot_ram_mib_seen = 0;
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

static const struct ps5wl_session_config fast = { .poll_ms = 10, .power_off_timeout_ms = 300, .halt_timeout_ms = 3000 };

#ifdef PS5WL_DONATE_MIB
#define DON(x) x
#else
#define DON(x) ""
#endif

int main(void) {
	struct wl_event_loop *loop = wl_event_loop_create();
	const struct ps5wl_session_ops *ops = ps5wl_session_ops_default();
	struct ps5wl_session *s;
	char img[] = "/tmp/ps5wl-session-img-XXXXXX", dir[] = "/tmp/ps5wl-session-sock-XXXXXX";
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

	/* orderly session: attach -> [donate] -> BOOT (+ bridge) -> Quit: power button, the guest powers off, HALT, [RAM_RETURN + release], DETACH */
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(s != NULL, "create");
	CHECK(ps5wl_session_start(s) == 0, "start");
	CHECK(strcmp(trace, "ml_attach,hello(CONTROL|ATTACH|BIND)," DON("sce_alloc,sce_alloc,sce_alloc,sce_alloc,RAM_DONATE,") "BOOT,BRIDGE_ADD,") == 0, "start order");
	CHECK(boot_ram_mib_seen == 48, "BOOT asked for the recipe's RAM");
	CHECK(core_state == LKL_STATE_RUNNING, "guest running");
#ifdef PS5WL_DONATE_MIB
	CHECK(mapped_views == 0 && allocated_extents == 4 && donated_bytes == (64ull << 20), "donated 64 MiB in 4 extents, the app's views dropped");
	CHECK(donated_flags == LKL_RAM_F_KLEAVES, "session requested the console-proven write-back leaf arena, not DMAP");
#endif
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean, "session done clean");
	CHECK(strcmp(trace, "ml_attach,hello(CONTROL|ATTACH|BIND)," DON("sce_alloc,sce_alloc,sce_alloc,sce_alloc,RAM_DONATE,")
			"BOOT,BRIDGE_ADD,KEY_POWER,HALT(bound)," DON("RAM_RETURN,sce_release,sce_release,sce_release,sce_release,") "DETACH,ml_detach,") == 0,
			"quit order: power, HALT, [return, release], DETACH, ml_detach");
	CHECK(allocated_extents == 0 && donated_bytes == 0, "all direct memory returned and released");
	CHECK(polls == 2, "waited for the guest's own poweroff (2 STATE polls)");
	ps5wl_session_destroy(s);

	/* the guest never powers off: the deadline HALTs it, the rest of the teardown is the same */
	reset(); stop_after_polls = 1000000;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == 0, "start 2");
	ps5wl_session_quit(s, false);
	run_until_done(loop, 3000);
	CHECK(done_called && done_clean, "deadline: done clean");
	CHECK(strstr(trace, "KEY_POWER,HALT(bound)," DON("RAM_RETURN,sce_release,sce_release,sce_release,sce_release,") "DETACH,ml_detach,") != NULL, "deadline: HALT after the power button, then the same teardown");
	CHECK(allocated_extents == 0, "deadline: everything released");
	ps5wl_session_destroy(s);

	/* loader attach refused: nothing taken, nothing to undo */
	reset(); ml_attach_rc = 12;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) < 0, "attach refusal fails the start");
	CHECK(strcmp(trace, "ml_attach,") == 0, "attach refusal: nothing else ran");
	ps5wl_session_destroy(s);

	/* the core rejects the hello: the library's attachment is unwound (ml_detach) and no control op ran */
	reset(); ml_hello_bad = 1;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) < 0, "hello refusal fails the start");
	CHECK(strcmp(trace, "ml_attach,hello(CONTROL|ATTACH|BIND),ml_detach,") == 0, "hello refusal: ml_detach, no control ops");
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
	CHECK(ps5wl_session_start(s) == -ENOMEM, "recipe RAM larger than the donation is refused");
	CHECK(allocated_extents == 0 && donated_bytes == 0, "recipe RAM > donation: rolled back");
	ps5wl_session_destroy(s);
	setenv("PS5WL_LKL_RAM_MIB", "48", 1);
#else
	/* BOOT refused with no donation: HALT then DETACH */
	reset(); boot_rc = -ENOMEM;
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == -ENOMEM, "BOOT refusal code");
	CHECK(strcmp(trace, "ml_attach,hello(CONTROL|ATTACH|BIND),BOOT,HALT(bound),DETACH,ml_detach,") == 0, "BOOT refusal: HALT, DETACH, ml_detach");
	ps5wl_session_destroy(s);
#endif

	/* the app dying or the compositor ending without a Quit: destroy() never leaves the guest running */
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == 0, "start 3");
	ps5wl_session_destroy(s);
	CHECK(core_state == LKL_STATE_HALTED && allocated_extents == 0 && strstr(trace, "DETACH,ml_detach,") != NULL, "destroy of a live session: HALT, release, DETACH");
	/* Without an app-side RAM override, a compiled donor BOOTs on exactly its donation; plain stays at 192 MiB. */
	unsetenv("PS5WL_LKL_RAM_MIB");
	reset();
	s = ps5wl_session_create(loop, ops, &fast, done, NULL);
	CHECK(ps5wl_session_start(s) == 0, "default RAM session starts");
#ifdef PS5WL_DONATE_MIB
	CHECK(boot_ram_mib_seen == PS5WL_DONATE_MIB && donated_flags == LKL_RAM_F_KLEAVES,
			"compiled donated RAM is the BOOT default with KLEAVES");
#else
	CHECK(donated_flags == 0, "plain session never requested donation");
	CHECK(boot_ram_mib_seen == 192, "plain BOOT default stays 192 MiB");
#endif
	ps5wl_session_destroy(s);
	CHECK(core_state == LKL_STATE_HALTED && allocated_extents == 0, "default RAM session teardown");

	unlink(img); rmdir(dir);
	wl_event_loop_destroy(loop);
	if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
	puts("session_ps5: all checks passed");
	return 0;
}
