/* Host test of the PS5 session's balloon adapter (compositor/src/session_ps5_balloon.c) over the REAL gpud arena (gpu-server/dmem) against a FAKE core.
 *
 * The fake core keeps the window state machine of ~/lkl-kernel/docs/PS5_GPU_BALLOON.md (LENT / not lent, epoch, floor, partial grants, reclaim, errno numbers of the core: EAGAIN 35, ENOENT 2 ...).
 * What it checks, and what each mutant of tests/balloon-adapter-mutants.py breaks:
 *   - every direct-memory offset the arena hands out lies in a window the core holds LENT to us (shadow table), inside one donation extent, never twice;
 *   - the LKL_CTL_BALLOON wire: the epoch travels with every call, a PUT that fails with ENOENT in the SAME epoch is "not lent" (the arena drops it and lives), a stale epoch halts the arena;
 *   - errno numbers of the core are translated (GET ENOMEM / ENXIO = retry later; QUERY ENXIO = no balloon = SDK fallback; CONFIG ENOSYS = no balloon in this core);
 *   - allocations far past what the old fixed pool would hold; reclaim returns idle windows; after HALT (epoch change) nothing is PUT and memory inside the donation is never released to the SDK.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lkl_core_abi.h"
#include "session_ps5_balloon.h"

#define MIB (1ull << 20)
#define WIN (2ull * MIB)
#define NWIN 128u                                   /* 256 MiB of guest RAM */
#define PHYS0 0x40000000ull                         /* dmem offset of extent 0 (128 MiB) */
#define PHYS1 0x80000000ull                         /* extent 1 */

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	_exit(1);
}
#define CHECK(c) do { if (!(c)) die("FAIL %s:%d: %s", __FILE__, __LINE__, #c); } while (0)

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
#define WAIT(expr, ms) ({ uint64_t _d = now_ms() + (ms); int _ok = 0; for (;;) { if (expr) { _ok = 1; break; } if (now_ms() >= _d) break; usleep(1000); } _ok; })

/* ---- fake core --------------------------------------------------------------------------------------------------------------------------------------------------- */
static struct {
	pthread_mutex_t m;
	int has_op;                    /* 0: LKL_CTL_BALLOON is ENOSYS */
	int has_device;                /* 0: QUERY ENXIO */
	int enabled, contig;
	uint64_t floor;
	uint32_t epoch;
	uint8_t lent[NWIN];
	uint8_t forget[NWIN];          /* test: the core silently stopped holding this window (a stale table on the caller's side) */
	unsigned lent_n;
	uint64_t reclaim;              /* test: what QUERY asks back */
	int fail_get_errno;            /* test: next GET fails with this core errno */
	unsigned skew_from;            /* test: the next GET reports frames from this window on 256 MiB away from where the extent puts them (then clears) */
	unsigned gets, puts, queries, put_enoent;
	int last_put_epoch_in;
	int sdk_allocs, sdk_frees;
	uint32_t epoch_seen_in_call;   /* the epoch of the last call that carried one */
	unsigned calls_without_epoch;
} F = { .m = PTHREAD_MUTEX_INITIALIZER };

/* the core's physical addresses: each extent differs from its dmem offset by a constant (the direct-memory area base), and the guest's RAM is physically consecutive across the two extents unless the
 * test opens a gap (g_pa_gap), so a core run can cross an extent boundary where the dmem offsets do not continue */
static unsigned g_skew_from;
static uint64_t g_pa_gap;
static uint64_t pa_of(unsigned w) { return (g_skew_from && w >= g_skew_from ? 0x10000000ull : 0) + 0x7000000000ull + (w >= NWIN / 2 ? g_pa_gap : 0) + (uint64_t)w * WIN; }

static int lent_count(void) { return (int)F.lent_n; }

static int fake_ctl(unsigned op, void *args)
{
	struct lkl_ctl_balloon_args *a = args;
	unsigned i, w, n;
	int rc = 0;

	if (op != LKL_CTL_BALLOON)
		return -LKL_ENOSYS;
	pthread_mutex_lock(&F.m);
	if (!F.has_op) {
		pthread_mutex_unlock(&F.m);
		return -LKL_ENOSYS;
	}
	if (a->cmd == LKL_BALLOON_CONFIG) {
		if (a->cfg_mask & LKL_BALLOON_C_ENABLE)
			F.enabled = a->cfg_enable & 1u;
		if (a->cfg_mask & LKL_BALLOON_C_CONTIG)
			F.contig = (a->cfg_enable >> 1) & 1u;
		if (a->cfg_mask & LKL_BALLOON_C_FLOOR)
			F.floor = a->floor_bytes;
		a->epoch = F.epoch;
		a->cfg_enable = (unsigned)F.enabled | ((unsigned)F.contig << 1);
		a->floor_bytes = F.floor;
		pthread_mutex_unlock(&F.m);
		return 0;
	}
	if (!F.enabled || !F.has_device) {
		a->epoch = F.epoch;
		pthread_mutex_unlock(&F.m);
		return -LKL_ENXIO;
	}
	if (a->epoch != 0)
		F.epoch_seen_in_call = a->epoch;
	else
		F.calls_without_epoch++;
	if (a->epoch != 0 && a->epoch != F.epoch) {
		a->epoch = F.epoch;
		a->nruns = 0;
		a->bytes = 0;
		pthread_mutex_unlock(&F.m);
		return -LKL_ENOENT;
	}
	switch (a->cmd) {
	case LKL_BALLOON_GET: {
		uint64_t want = a->bytes, got = 0, room;

		F.gets++;
		if (F.fail_get_errno) {
			rc = -F.fail_get_errno;
			F.fail_get_errno = 0;
			break;
		}
		g_skew_from = F.skew_from;
		room = (uint64_t)NWIN * WIN - (uint64_t)F.lent_n * WIN;
		room = room > F.floor ? room - F.floor : 0;       /* the floor: guest RAM minus what stays free */
		if (want > room)
			want = room & ~(WIN - 1);
		n = 0;
		for (w = 1; w < NWIN && got < want; w++) {          /* window 0 is the guest's kernel */
			if (F.lent[w])
				continue;
			F.lent[w] = 1;
			F.lent_n++;
			got += WIN;
			if (n && a->run[n - 1].off + a->run[n - 1].len == (uint64_t)w * WIN && a->run[n - 1].pa + a->run[n - 1].len == pa_of(w))
				a->run[n - 1].len += WIN;
			else if (n < LKL_BALLOON_MAX_RUNS) {
				a->run[n].off = (uint64_t)w * WIN;
				a->run[n].len = WIN;
				a->run[n].pa = pa_of(w);
				n++;
			} else {
				F.lent[w] = 0;
				F.lent_n--;
				got -= WIN;
				break;
			}
		}
		g_skew_from = F.skew_from = 0;
		a->nruns = n;
		a->bytes = got;
		if (!got)
			rc = -LKL_EAGAIN;
		break;
	}
	case LKL_BALLOON_PUT: {
		F.puts++;
		for (i = 0; i < a->nruns; i++) {
			uint64_t b;

			if (a->run[i].len > 512 * MIB) die("PUT run %u of %u: off=%llx len=%llx pa=%llx", i, a->nruns, (unsigned long long)a->run[i].off, (unsigned long long)a->run[i].len, (unsigned long long)a->run[i].pa);

			for (b = 0; b < a->run[i].len / WIN; b++) {
				w = (unsigned)(a->run[i].off / WIN + b);
				if (w >= NWIN || !F.lent[w] || F.forget[w])
					rc = -LKL_ENOENT;
			}
		}
		if (rc == -LKL_ENOENT) {
			F.put_enoent++;
			break;                                           /* all or nothing */
		}
		for (i = 0; i < a->nruns; i++) {
			uint64_t b;

			for (b = 0; b < a->run[i].len / WIN; b++) {
				w = (unsigned)(a->run[i].off / WIN + b);
				F.lent[w] = 0;
				F.lent_n--;
			}
		}
		break;
	}
	case LKL_BALLOON_QUERY: {
		F.queries++;
		a->reclaim_bytes = F.reclaim;
		a->stat[LKL_BALLOON_ST_DEFLATE_WAIT_MS_MAX] = 0;
		a->nruns = 0;
		break;
	}
	default:
		rc = -LKL_EINVAL;
	}
	a->epoch = F.epoch;
	pthread_mutex_unlock(&F.m);
	return rc;
}

static int sdk_alloc(uint64_t bytes, uint64_t align, uint64_t *dmem)
{
	static uint64_t next = 0x200000000ull;

	(void)align;
	F.sdk_allocs++;
	*dmem = next;
	next += (bytes + 0x1fffffu) & ~0x1fffffull;
	return 0;
}

static int sdk_free(uint64_t dmem, uint64_t bytes)
{
	(void)dmem;
	(void)bytes;
	F.sdk_frees++;
	return 0;
}

static void tlog(const char *fmt, ...) { (void)fmt; }

static const struct ps5wl_dmem_ext EXT[2] = { { PHYS0, 128 * MIB }, { PHYS1, 128 * MIB } };

/* A direct-memory offset -> the guest window it lies in (and the check that it lies inside an extent and inside the window). */
static int window_of(uint64_t dmem, uint64_t len, unsigned *w)
{
	uint64_t off;

	if (dmem >= PHYS0 && dmem + len <= PHYS0 + 128 * MIB)
		off = dmem - PHYS0;
	else if (dmem >= PHYS1 && dmem + len <= PHYS1 + 128 * MIB)
		off = 128 * MIB + (dmem - PHYS1);
	else
		return 0;
	*w = (unsigned)(off / WIN);
	return off / WIN == (off + len - 1) / WIN || len > WIN;     /* one extent; a long run spans several windows (all checked by the caller) */
}

static int all_windows_lent(uint64_t dmem, uint64_t len)
{
	uint64_t o;

	for (o = 0; o < len; o += WIN > len - o ? len - o : WIN) {
		unsigned w;
		int ok;

		if (!window_of(dmem + o, 1, &w))
			return 0;
		pthread_mutex_lock(&F.m);
		ok = F.lent[w];
		pthread_mutex_unlock(&F.m);
		if (!ok)
			return 0;
	}
	return 1;
}

static void reset_core(void)
{
	pthread_mutex_lock(&F.m);
	uint32_t e = F.epoch;

	memset(&F, 0, sizeof(F));
	pthread_mutex_init(&F.m, NULL);
	F.has_op = F.has_device = 1;
	F.epoch = e + 1;
	g_pa_gap = 0;
	g_skew_from = 0;
	pthread_mutex_unlock(&F.m);
}

static struct ps5wl_balloon_cfg cfg_base(void)
{
	struct ps5wl_balloon_cfg c = { .floor_bytes = 32 * MIB, .contig = 1, .log = tlog, .sdk_alloc = sdk_alloc, .sdk_free = sdk_free, .ctl = fake_ctl };

	ps5wl_dmem_config_default(&c.arena);
	c.arena.low_bytes = 4 * MIB;
	c.arena.high_bytes = 16 * MIB;
	c.arena.reserve_bytes = 4 * MIB;
	c.arena.trim_ms = 150;
	c.arena.query_busy_ms = 20;
	c.arena.query_wanted_ms = 20;
	c.arena.get_timeout_ms = 100;
	c.arena.retry_ms = 10;
	c.arena.holdoff_ms = 50;
	return c;
}

/* ---- tests --------------------------------------------------------------------------------------------------------------------------------------------------------- */

static void t_no_balloon_in_core(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	uint64_t d = 0;

	reset_core();
	F.has_op = 0;
	CHECK(ps5wl_balloon_configure(&c) == -ENOSYS);                    /* an old core: the session boots without the balloon */
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == -ENODEV);
	CHECK(ps5wl_radv_dmem_alloc(MIB, 16384, &d) == -ENODEV);          /* the caller uses the SDK */
	CHECK(ps5wl_radv_dmem_free(0x1234000, MIB) == -ENOENT);           /* and releases to the SDK */
	CHECK(!ps5wl_balloon_active() && ps5wl_balloon_capacity() == 0);
}

static void t_configure_wire(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();

	reset_core();
	c.floor_bytes = 48 * MIB;
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(F.enabled == 1 && F.contig == 1 && F.floor == 48 * MIB);
	reset_core();
	c.contig = 0;
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(F.enabled == 1 && F.contig == 0);
}

static void t_alloc_past_the_old_cap(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	struct ps5wl_dmem_stats st;
	uint64_t held[64][2];
	unsigned n = 0, i;
	uint64_t total = 0, d;
	const uint64_t old_cap = 64 * MIB;

	reset_core();
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	CHECK(ps5wl_balloon_active());
	CHECK(ps5wl_balloon_capacity() == 256 * MIB - 32 * MIB);
	while (total < 3 * old_cap && n < 64) {                           /* 192 MiB of 16 MiB buffers: three times the old fixed pool */
		CHECK(ps5wl_radv_dmem_alloc(16 * MIB, 2 * MIB, &d) == 0);
		CHECK(all_windows_lent(d, 16 * MIB));                         /* the touch check: only memory the core lent */
		CHECK(d % (2 * MIB) == 0);
		for (i = 0; i < n; i++)
			CHECK(d + 16 * MIB <= held[i][0] || held[i][0] + held[i][1] <= d);   /* no double ownership */
		held[n][0] = d;
		held[n][1] = 16 * MIB;
		n++;
		total += 16 * MIB;
	}
	CHECK(total >= 3 * old_cap);
	CHECK(lent_count() * WIN >= total);
	/* the floor: 32 MiB of the 256 MiB stay with the guest, so the arena can never hold more than 224 MiB */
	CHECK((uint64_t)lent_count() * WIN <= 256 * MIB - 32 * MIB);
	CHECK(ps5wl_radv_dmem_alloc(64 * MIB, 2 * MIB, &d) != 0);        /* 192 + 64 > 224: refused, bounded wait */
	{                                                                 /* an unsatisfied demand must not make the arena thread spin or hammer the core */
		struct ps5wl_dmem_stats s0, s1;
		unsigned g0 = F.gets;

		ps5wl_dmem_stats_get(&s0);
		usleep(500000);
		ps5wl_dmem_stats_get(&s1);
		CHECK(s1.arena_passes - s0.arena_passes < 400);
		CHECK(F.gets - g0 < 100);
	}
	for (i = 0; i < n; i++)                                           /* free in a different order */
		CHECK(ps5wl_radv_dmem_free(held[(i * 7 + 1) % n][0], held[(i * 7 + 1) % n][1]) == 0);
	/* idle windows go back after the trim time */
	CHECK(WAIT(lent_count() <= 4, 4000));
	ps5wl_dmem_stats_get(&st);
	CHECK(st.pa_mismatch == 0 && st.bad_runs == 0 && st.dup_windows == 0 && st.dead == 0);
	ps5wl_balloon_stop();
	CHECK(lent_count() == 0);                                         /* fini PUT the rest */
}

static void t_put_not_lent_is_einval_not_halt(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	struct ps5wl_dmem_stats st;
	uint64_t d;

	reset_core();
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	CHECK(ps5wl_radv_dmem_alloc(8 * MIB, 2 * MIB, &d) == 0);
	CHECK(ps5wl_radv_dmem_free(d, 8 * MIB) == 0);
	/* the core stops holding the windows (a stale table on our side): the arena's next PUT gets ENOENT in the SAME epoch */
	pthread_mutex_lock(&F.m);
	{
		unsigned w;

		for (w = 0; w < NWIN; w++)
			F.forget[w] = 1;
	}
	pthread_mutex_unlock(&F.m);
	CHECK(WAIT(F.put_enoent > 0, 4000));
	usleep(50000);
	ps5wl_dmem_stats_get(&st);
	CHECK(!st.dead);                                                  /* a PUT of a window that is not lent is not an epoch change */
	CHECK(st.put_einval_dropped > 0 || st.put_failures > 0);
	pthread_mutex_lock(&F.m);
	{
		unsigned w;

		for (w = 0; w < NWIN; w++)
			F.forget[w] = 0;
	}
	pthread_mutex_unlock(&F.m);
	ps5wl_balloon_stop();
}

static void t_errno_translation(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	struct ps5wl_dmem_stats st;
	uint64_t d;

	reset_core();
	g_pa_gap = 0x2000000000ull;                                         /* physically discontiguous extents */
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	/* the guest cannot supply (core ENOMEM) / its driver is not up (ENXIO): a retry later, never a hard failure of the arena */
	pthread_mutex_lock(&F.m);
	F.fail_get_errno = LKL_ENOMEM;
	pthread_mutex_unlock(&F.m);
	CHECK(ps5wl_radv_dmem_alloc(4 * MIB, 2 * MIB, &d) == 0);          /* the retry succeeds within the call's wait */
	ps5wl_dmem_stats_get(&st);
	CHECK(!st.dead && st.get_hard_failures == 0 && st.get_failures >= 1);
	pthread_mutex_lock(&F.m);
	F.fail_get_errno = LKL_ENXIO;
	pthread_mutex_unlock(&F.m);
	CHECK(ps5wl_radv_dmem_alloc(4 * MIB, 2 * MIB, &d) == 0);
	ps5wl_dmem_stats_get(&st);
	CHECK(!st.dead && st.get_hard_failures == 0);
	ps5wl_balloon_stop();
}

static void t_frames_off_the_extent(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	struct ps5wl_dmem_stats st;
	uint64_t d;

	reset_core();
	CHECK(ps5wl_balloon_configure(&c) == 0);
	/* the first window of the extent fixes the physical base; windows from #2 on then claim other frames: those are refused and PUT back, never handed out */
	pthread_mutex_lock(&F.m);
	F.skew_from = 2;
	pthread_mutex_unlock(&F.m);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	CHECK(ps5wl_radv_dmem_alloc(4 * MIB, 2 * MIB, &d) == 0);
	CHECK(all_windows_lent(d, 4 * MIB));
	ps5wl_dmem_stats_get(&st);
	CHECK(st.pa_mismatch > 0);
	CHECK(!st.dead);
	ps5wl_balloon_stop();
}

static void t_reclaim_returns_idle_windows(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	struct ps5wl_dmem_stats st;
	uint64_t d;

	reset_core();
	c.arena.trim_ms = 60000;                                          /* only a reclaim can return them */
	c.arena.reserve_bytes = 64 * MIB;
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	CHECK(ps5wl_radv_dmem_alloc(24 * MIB, 2 * MIB, &d) == 0);
	CHECK(ps5wl_radv_dmem_free(d, 24 * MIB) == 0);
	usleep(100000);
	CHECK(lent_count() > 0);                                          /* idle windows stay lent (reserve, long trim) */
	pthread_mutex_lock(&F.m);
	F.reclaim = 24 * MIB;                                             /* the core wants memory back: idle chunks first */
	pthread_mutex_unlock(&F.m);
	CHECK(WAIT(lent_count() == 0, 4000));
	ps5wl_dmem_stats_get(&st);
	CHECK(st.reclaim_windows > 0 && !st.dead);
	ps5wl_balloon_stop();
}

static void t_halt_epoch_change(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	struct ps5wl_dmem_stats st;
	uint64_t d;
	unsigned puts_before;

	reset_core();
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	CHECK(ps5wl_radv_dmem_alloc(8 * MIB, 2 * MIB, &d) == 0);
	/* HALT: the core drops its table and changes the epoch; nothing may be PUT afterwards */
	pthread_mutex_lock(&F.m);
	F.epoch += 5;
	memset(F.lent, 0, sizeof(F.lent));
	F.lent_n = 0;
	puts_before = F.puts;
	pthread_mutex_unlock(&F.m);
	CHECK(WAIT((ps5wl_dmem_stats_get(&st), st.dead), 4000));
	CHECK(ps5wl_radv_dmem_alloc(2 * MIB, 2 * MIB, &d) == -ENODEV);   /* dead */
	CHECK(F.puts == puts_before);
	/* the memory is the donation's: it is consumed (0), never released to the SDK; anything else goes to the SDK */
	CHECK(ps5wl_radv_dmem_free(PHYS0 + 4 * MIB, 2 * MIB) == 0);
	CHECK(ps5wl_radv_dmem_free(PHYS1 + 100 * MIB, 4 * MIB) == 0);
	CHECK(ps5wl_radv_dmem_free(0x300000000ull, 2 * MIB) == -ENOENT);
	ps5wl_balloon_stop();
	CHECK(F.puts == puts_before);                                     /* stopping a dead arena PUTs nothing */
	CHECK(ps5wl_radv_dmem_free(PHYS1 + 8 * MIB, 2 * MIB) == 0);      /* after the stop (HALT done, RAM_RETURN pending) the donation is still not the SDK's */
	CHECK(ps5wl_radv_dmem_free(0x300000000ull, 2 * MIB) == -ENOENT);
}

static void t_sdk_fallback(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	uint64_t d = 0;

	reset_core();
	F.has_device = 0;                                                 /* the core has the op but no device: QUERY ENXIO */
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	CHECK(!ps5wl_balloon_active());                                   /* SDK mode */
	CHECK(ps5wl_radv_dmem_alloc(4 * MIB, 2 * MIB, &d) == 0 && d != 0);
	CHECK(F.sdk_allocs == 1);
	CHECK(ps5wl_radv_dmem_free(d, 4 * MIB) == 0 && F.sdk_frees == 1);  /* through the arena's SDK free, not a second release by the caller */
	ps5wl_balloon_stop();
}

static void t_epoch_on_every_call(void)
{
	struct ps5wl_balloon_cfg c = cfg_base();
	uint64_t d;

	reset_core();
	CHECK(ps5wl_balloon_configure(&c) == 0);
	CHECK(ps5wl_balloon_start(EXT, 2, 256 * MIB) == 0);
	CHECK(ps5wl_radv_dmem_alloc(8 * MIB, 2 * MIB, &d) == 0);
	CHECK(ps5wl_radv_dmem_free(d, 8 * MIB) == 0);
	CHECK(WAIT(F.queries > 5, 2000));
	ps5wl_balloon_stop();
	/* the first call carries no epoch (unknown), every later one does */
	CHECK(F.calls_without_epoch <= 1);
	CHECK(F.epoch_seen_in_call == F.epoch);
}

int main(void)
{
	t_no_balloon_in_core();
	t_configure_wire();
	t_alloc_past_the_old_cap();
	t_put_not_lent_is_einval_not_halt();
	t_errno_translation();
	t_frames_off_the_extent();
	t_reclaim_returns_idle_windows();
	t_halt_epoch_change();
	t_sdk_fallback();
	t_epoch_on_every_call();
	puts("session-balloon-adapter: ok");
	return 0;
}
