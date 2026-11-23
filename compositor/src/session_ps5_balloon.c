/* PS5 session side of the GPU balloon: see session_ps5_balloon.h.  Compiled against the sealed core receipt (lkl_core_abi.h). */
#define _GNU_SOURCE
#include "session_ps5_balloon.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lkl_core_abi.h"

#define MAX_EXT 256u

static struct {
	pthread_mutex_t lock;
	struct ps5wl_balloon_cfg cfg;
	int configured, started;
	struct ps5wl_dmem_ext ext[MAX_EXT];
	unsigned next;
	uint64_t goff[MAX_EXT];     /* guest-RAM offset of each extent (cumulative lengths) */
	uint64_t pa_delta[MAX_EXT]; /* core physical address minus direct-memory offset, learned from the first window of each extent: the two address spaces differ by a constant per extent */
	uint8_t pa_known[MAX_EXT];
	unsigned long long pa_conflicts;
	uint64_t ram_bytes;
	unsigned long long donated_frees;   /* frees of memory inside a donation extent that the arena did not know (leaked, never released to the SDK) */
} B = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void blog(const char *fmt, ...)
{
	char line[320];
	va_list ap;

	if (!B.cfg.log)
		return;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	B.cfg.log("balloon: %s", line);
}

/* The core's errno numbers (FreeBSD's) -> this process's.  Anything unknown is an I/O error. */
static int host_errno(int core)
{
	switch (core) {
	case LKL_EPERM: return EPERM;
	case LKL_ENOENT: return ENOENT;
	case LKL_ENXIO: return ENXIO;
	case LKL_ENOMEM: return ENOMEM;
	case LKL_EFAULT: return EFAULT;
	case LKL_EBUSY: return EBUSY;
	case LKL_EINVAL: return EINVAL;
	case LKL_EAGAIN: return EAGAIN;
	case LKL_ENOSYS: return ENOSYS;
	default: return EIO;
	}
}

/* ps5wl_core_ctl returns 0 or -errno with the core's numbering. */
static int call(struct lkl_ctl_balloon_args *a, unsigned cmd)
{
	a->size = sizeof(*a);
	a->cmd = cmd;
	int rc = B.cfg.ctl(LKL_CTL_BALLOON, a);
	return rc < 0 ? -host_errno(-rc) : rc;
}

/* The core reports the physical address of every run; the arena checks windows against the DIRECT-MEMORY offset of the donation extent (dmem = ext.phys + off - ext.goff).  The two differ by a constant per
 * extent (the physical base of the direct-memory area): learn it from the first window of an extent and require every later window to agree (a run whose frames are not where the extent says is handed to the
 * arena with a wrong address, which refuses it and PUTs it back).  Runs are cut at extent boundaries (the next extent is not dmem-contiguous).  Runs that do not fit `cap` after the cut go back to the core here. */
static void norm_runs(const struct lkl_balloon_run *in, unsigned n, struct ps5wl_dmem_win_run *out, unsigned cap, unsigned *nout,
		struct lkl_balloon_run *surplus, unsigned *nsurplus)
{
	unsigned i, j;

	*nout = *nsurplus = 0;
	for (i = 0; i < n; i++) {
		uint64_t off = in[i].off, len = in[i].len, pa = in[i].pa;

		while (len) {
			uint64_t piece = len, expect, want_pa = pa;

			for (j = 0; j < B.next; j++)
				if (off >= B.goff[j] && off < B.goff[j] + B.ext[j].len)
					break;
			if (j == B.next) {                   /* not inside the donation: the arena refuses it (bad run) */
				if (*nout < cap) {
					out[*nout] = (struct ps5wl_dmem_win_run){ .off = off, .len = len, .pa = ~0ull };
					(*nout)++;
				} else
					surplus[(*nsurplus)++] = (struct lkl_balloon_run){ .off = off, .len = len, .pa = pa };
				break;
			}
			if (piece > B.goff[j] + B.ext[j].len - off)
				piece = B.goff[j] + B.ext[j].len - off;
			expect = B.ext[j].phys + (off - B.goff[j]);
			if (!B.pa_known[j]) {
				B.pa_delta[j] = pa - expect;
				B.pa_known[j] = 1;
			}
			if (pa - expect != B.pa_delta[j]) {   /* frames that are not where the extent puts them */
				B.pa_conflicts++;
				want_pa = ~expect;
			} else
				want_pa = expect;
			if (*nout < cap)
				out[(*nout)++] = (struct ps5wl_dmem_win_run){ .off = off, .len = piece, .pa = want_pa };
			else if (*nsurplus < LKL_BALLOON_MAX_RUNS)
				surplus[(*nsurplus)++] = (struct lkl_balloon_run){ .off = off, .len = piece, .pa = pa };
			off += piece;
			pa += piece;
			len -= piece;
		}
	}
}

/* ---- the arena's backend ------------------------------------------------------------------------------------------------------------------------------------ */

static int be_get(void *cookie, uint64_t bytes, unsigned flags, unsigned timeout_ms,
		struct ps5wl_dmem_win_run *out, unsigned *nout, uint64_t *epoch)
{
	struct lkl_ctl_balloon_args a;
	unsigned cap = *nout, i;
	int rc;

	(void)cookie;
	memset(&a, 0, sizeof(a));
	a.epoch = (uint32_t)*epoch;
	a.bytes = bytes;
	a.timeout_ms = timeout_ms;
	a.flags = (flags & PS5WL_DMEM_GET_NO_RAISE) ? LKL_BALLOON_F_NO_RAISE : 0;
	rc = call(&a, LKL_BALLOON_GET);
	if (a.epoch)
		*epoch = a.epoch;
	*nout = 0;
	if (rc == -ENOENT)
		return -ENOENT;                         /* the reply's epoch differs: the arena halts */
	if (rc == -ENOMEM || rc == -ENXIO)          /* the guest cannot supply now / its driver is not up yet: back off and retry */
		return -EAGAIN;
	if (rc)
		return rc;
	if (a.nruns > cap || a.nruns > LKL_BALLOON_MAX_RUNS)
		return -EPROTO;
	{
		struct lkl_balloon_run surplus[LKL_BALLOON_MAX_RUNS];
		unsigned ns = 0;

		norm_runs(a.run, a.nruns, out, cap, nout, surplus, &ns);
		if (ns) {                                /* more pieces than the arena can take: give those windows straight back */
			struct lkl_ctl_balloon_args p;

			memset(&p, 0, sizeof(p));
			p.epoch = a.epoch;
			p.nruns = ns;
			for (i = 0; i < ns; i++)
				p.run[i] = surplus[i];
			if (call(&p, LKL_BALLOON_PUT))
				blog("surplus PUT of %u runs failed", ns);
		}
	}
	return 0;
}

static int be_put(void *cookie, const struct ps5wl_dmem_win_run *runs, unsigned n, uint64_t *epoch)
{
	struct lkl_ctl_balloon_args a;
	unsigned i;
	uint32_t sent = (uint32_t)*epoch;
	int rc;

	(void)cookie;
	if (!n || n > LKL_BALLOON_MAX_RUNS)
		return -EINVAL;
	memset(&a, 0, sizeof(a));
	a.epoch = sent;
	a.nruns = n;
	for (i = 0; i < n; i++) {
		a.run[i].off = runs[i].off;
		a.run[i].len = runs[i].len;
		a.run[i].pa = runs[i].pa;
	}
	rc = call(&a, LKL_BALLOON_PUT);
	if (a.epoch)
		*epoch = a.epoch;
	/* ENOENT means two things on the wire: a window that is not lent (same epoch: EINVAL for the arena, nothing was released) and a stale epoch (the arena halts). */
	if (rc == -ENOENT && sent != 0 && a.epoch == sent)
		return -EINVAL;
	return rc;
}

static int be_query(void *cookie, struct ps5wl_dmem_query *q)
{
	struct lkl_ctl_balloon_args a;
	unsigned i;
	int rc;

	(void)cookie;
	memset(&a, 0, sizeof(a));
	a.epoch = (uint32_t)q->epoch;                /* the epoch the arena knows (it pre-sets it): a HALT shows as ENOENT with the new one */
	rc = call(&a, LKL_BALLOON_QUERY);
	memset(q, 0, sizeof(*q));
	if (a.epoch)
		q->epoch = a.epoch;
	if (rc == -ENXIO)
		return -ENOSYS;                          /* no device: the arena runs on the SDK path */
	if (rc)
		return rc;
	q->reclaim_bytes = a.reclaim_bytes;
	q->nrevoke = a.nruns > PS5WL_DMEM_MAX_RUNS ? PS5WL_DMEM_MAX_RUNS : a.nruns;
	for (i = 0; i < q->nrevoke; i++) {
		q->revoke[i].off = a.run[i].off;
		q->revoke[i].len = a.run[i].len;
	}
	q->deflate_wait_ms_max = (unsigned)a.stat[LKL_BALLOON_ST_DEFLATE_WAIT_MS_MAX];
	return 0;
}

static int be_sdk_alloc(void *cookie, uint64_t bytes, uint64_t align, uint64_t *dmem)
{
	(void)cookie;
	return B.cfg.sdk_alloc ? B.cfg.sdk_alloc(bytes, align, dmem) : -ENOSYS;
}

static int be_sdk_free(void *cookie, uint64_t dmem, uint64_t bytes)
{
	(void)cookie;
	return B.cfg.sdk_free ? B.cfg.sdk_free(dmem, bytes) : -ENOSYS;
}

/* ---- configure / start / stop ------------------------------------------------------------------------------------------------------------------------------- */

int ps5wl_balloon_configure(const struct ps5wl_balloon_cfg *cfg)
{
	struct lkl_ctl_balloon_args a;
	int rc;

	if (!cfg || !cfg->ctl)
		return -EINVAL;
	pthread_mutex_lock(&B.lock);
	B.cfg = *cfg;
	if (!B.cfg.floor_bytes)
		B.cfg.floor_bytes = 2ull << 30;
	pthread_mutex_unlock(&B.lock);
	memset(&a, 0, sizeof(a));
	a.cfg_mask = LKL_BALLOON_C_ENABLE | LKL_BALLOON_C_FLOOR | (cfg->contig ? LKL_BALLOON_C_CONTIG : 0);
	a.cfg_enable = 1u | (cfg->contig ? 2u : 0u);
	a.floor_bytes = B.cfg.floor_bytes;
	rc = call(&a, LKL_BALLOON_CONFIG);
	if (rc) {
		blog("CONFIG refused rc=%d (the core has no balloon, or it is already booted): continuing without", rc);
		return rc == -ENOSYS ? -ENOSYS : rc;
	}
	B.configured = 1;
	blog("configured: enable=%u contig=%u floor=%llu MiB epoch=%u", a.cfg_enable & 1u, (a.cfg_enable >> 1) & 1u,
			(unsigned long long)(a.floor_bytes >> 20), a.epoch);
	return 0;
}

int ps5wl_balloon_start(const struct ps5wl_dmem_ext *ext, unsigned next, uint64_t ram_bytes)
{
	struct ps5wl_dmem_backend be = {
		.get = be_get, .put = be_put, .query = be_query,
		.sdk_alloc = B.cfg.sdk_alloc ? be_sdk_alloc : NULL, .sdk_free = B.cfg.sdk_free ? be_sdk_free : NULL,
	};
	struct ps5wl_dmem_config arena;
	int rc;

	if (!B.configured)
		return -ENODEV;
	if (!ext || !next || next > MAX_EXT)
		return -EINVAL;
	pthread_mutex_lock(&B.lock);
	if (B.started) {
		pthread_mutex_unlock(&B.lock);
		return -EBUSY;
	}
	memcpy(B.ext, ext, next * sizeof(*ext));
	B.next = next;
	{
		uint64_t goff = 0;
		unsigned k;

		for (k = 0; k < next; k++) {
			B.goff[k] = goff;
			goff += ext[k].len;
			B.pa_known[k] = 0;
			B.pa_delta[k] = 0;
		}
	}
	B.ram_bytes = ram_bytes;
	B.started = 1;
	pthread_mutex_unlock(&B.lock);
	ps5wl_dmem_config_default(&arena);
	{
		static const struct ps5wl_dmem_config zero;

		if (memcmp(&B.cfg.arena, &zero, sizeof(zero)) != 0)
			arena = B.cfg.arena;
	}
	rc = ps5wl_dmem_init(&be, ext, next, &arena);
	if (rc) {
		pthread_mutex_lock(&B.lock);
		B.started = 0;
		pthread_mutex_unlock(&B.lock);
		blog("arena init failed rc=%d", rc);
		return rc;
	}
	blog("arena started: %u extents, guest RAM %llu MiB, floor %llu MiB, %s", next, (unsigned long long)(ram_bytes >> 20),
			(unsigned long long)(B.cfg.floor_bytes >> 20), ps5wl_balloon_active() ? "balloon" : "SDK fallback");
	return 0;
}

void ps5wl_balloon_stop(void)
{
	pthread_mutex_lock(&B.lock);
	if (!B.started) {
		pthread_mutex_unlock(&B.lock);
		return;
	}
	pthread_mutex_unlock(&B.lock);
	ps5wl_dmem_fini();                           /* PUTs the idle windows unless the epoch already changed (HALT) */
	pthread_mutex_lock(&B.lock);
	B.started = 0;
	pthread_mutex_unlock(&B.lock);
}

int ps5wl_balloon_active(void)
{
	struct ps5wl_dmem_stats st;

	if (!B.started)
		return 0;
	ps5wl_dmem_stats_get(&st);
	return !st.fallback && !st.dead;
}

uint64_t ps5wl_balloon_capacity(void)
{
	if (!ps5wl_balloon_active())
		return 0;
	return B.ram_bytes > B.cfg.floor_bytes ? B.ram_bytes - B.cfg.floor_bytes : 0;
}

/* ---- consumers ----------------------------------------------------------------------------------------------------------------------------------------------------- */

static int in_donation(uint64_t dmem, uint64_t bytes)
{
	unsigned i;

	for (i = 0; i < B.next; i++)
		if (dmem < B.ext[i].phys + B.ext[i].len && dmem + bytes > B.ext[i].phys)
			return 1;
	return 0;
}

int ps5wl_balloon_alloc(uint64_t bytes, uint64_t alignment, unsigned timeout_ms, uint64_t *dmem)
{
	struct ps5wl_dmem_run run;
	unsigned n = 0;
	int rc;

	if (!B.started)
		return -ENODEV;
	rc = ps5wl_dmem_alloc(bytes, alignment, 0, timeout_ms, &run, 1, &n);
	if (rc || n != 1)
		return rc ? rc : -EIO;
	if (run.len != bytes) {                      /* cannot happen for a single run: give it back rather than hand out a wrong size */
		(void)ps5wl_dmem_free(&run, 1);
		return -EIO;
	}
	*dmem = run.dmem;
	return 0;
}

int ps5wl_balloon_free(uint64_t dmem, uint64_t bytes)
{
	struct ps5wl_dmem_run run = { .dmem = dmem, .len = bytes };
	int rc;

	if (!B.started) {
		return in_donation(dmem, bytes) ? 0 : -ENOENT;
	}
	rc = ps5wl_dmem_free(&run, 1);
	if (rc == 0)
		return 0;
	if (in_donation(dmem, bytes)) {              /* the arena is dead (HALT) or lost track: the memory belongs to the donation, which RAM_RETURN gives back; never release it to the SDK */
		if (rc != -ENODEV)
			__atomic_add_fetch(&B.donated_frees, 1, __ATOMIC_RELAXED);
		return 0;
	}
	return -ENOENT;
}

int ps5wl_radv_dmem_alloc(uint64_t bytes, uint64_t alignment, uint64_t *dmem)
{
	return ps5wl_balloon_alloc(bytes, alignment, 1500, dmem);
}

int ps5wl_radv_dmem_free(uint64_t dmem, uint64_t bytes)
{
	return ps5wl_balloon_free(dmem, bytes);
}
