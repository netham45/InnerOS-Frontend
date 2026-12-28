/* Page heaps; see ps5wl_bigheap.h. */
#include "ps5wl_bigheap.h"

#include <sched.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>

#define UNIT_PAGES ((unsigned)(PS5WL_BIGHEAP_UNIT / PS5WL_BIGHEAP_PAGE))
/* The kind of a run, in the top bits of its head entry.  A free run has none. */
#define USED 0x80000000u
#define QUAR 0x40000000u   /* with USED: a freed block held back from reuse, never handed out, never freed twice */
#define HOLE 0x20000000u   /* no memory behind these pages */
#define BUSY 0x10000000u   /* with HOLE: one unit being committed or given back outside the lock */
#define KIND(h) ((uint32_t)(h) & 0xf0000000u)
#define LEN(h) ((unsigned)((h) & 0x0fffffffu))
#define MAP_BACKOFF 256u
#define SLACK_UNITS 8u     /* free committed units kept (16 MiB), so a burst does not commit and give back units around every block; none where the backend places */

/* A freed block is quarantined before its pages can be handed out again: a stale pointer into it (a destroyed object another thread still touches) then
 * writes into memory nobody owns instead of into the next block's data.  Taken back when space runs out (alloc drains it before committing a unit), when the
 * ring is full, or past QUAR_PAGES, so it never costs capacity, only reuse distance. */
#define QUAR_ENTRIES 32u
#define QUAR_PAGES 1024u            /* 16 MiB */
#define STAMP_STRIDE 4u             /* a stamp word at the first page of every 4th page (64 KiB) of a freed block */
#define STAMP_MAGIC UINT64_C(0xF4EEDEADC0DEF00D)

struct quar { unsigned page, len; };

/* The range is npages pages cut into runs that tile it: free, used (or quarantined) and holes.  hd[p] at a run's first page is (length | kind), ft[p] at its
 * last page is the length: the usual boundary tags, so a run merges with both neighbours of its kind without a search.  Entries at other pages are zero (a
 * merge clears the head it absorbs) and never trusted.  Holes always start and end on unit boundaries. */
struct ps5wl_bigheap {
	atomic_flag lock;
	const struct ps5wl_bigheap_backend *backend;
	uintptr_t base;                        /* set once before `enabled` */
	unsigned npages, limit_units, slack;   /* the range, the budget in units, the free pages kept (set once before `enabled`) */
	unsigned units_live, free_pages;       /* under lock: committed units, pages of free runs */
	struct quar quar_ring[QUAR_ENTRIES];   /* under lock */
	unsigned quar_head, quar_count, quar_pages;
	atomic_bool enabled, growing;
	atomic_uint map_backoff;
	_Atomic uint64_t st_units_peak, st_mapped, st_live, st_live_peak, st_alloc, st_free, st_map, st_unmap, st_map_failed, st_unmap_failed;
	_Atomic uint64_t st_fb_cap, st_fb_map, st_fb_busy, st_fb_full;
	_Atomic uint64_t st_poison_hits, st_poison_addr, st_poison_val, st_poison_site, st_double_free, st_quar_pages;
	/* the tables, for max_range bytes */
	const uint64_t max_range;
	const size_t max_block;
	uint32_t *hd, *ft;
	uint64_t *cookie;              /* backend cookie of each committed unit */
	atomic_bool *placed;           /* a place backend's range is shared: the units that are this heap's */
	uint64_t *stamped;             /* stamp words written into freed memory and not yet checked */
	uintptr_t *site;               /* who freed the block that holds each stamp */
};

/* The first allocation starts the flexible heap: its tables are there already.  The guest heaps' cover four times as much, most of it never the heap's: they are
 * mapped at init, and only the pages of them that are written take memory. */
#define FLEXIBLE_PAGES (PS5WL_BIGHEAP_MAX_RANGE / PS5WL_BIGHEAP_PAGE)
static uint32_t flexible_hd[FLEXIBLE_PAGES], flexible_ft[FLEXIBLE_PAGES];
static uint64_t flexible_cookie[FLEXIBLE_PAGES / UNIT_PAGES], flexible_stamped[FLEXIBLE_PAGES / STAMP_STRIDE / 64];
static atomic_bool flexible_placed[FLEXIBLE_PAGES / UNIT_PAGES];
static uintptr_t flexible_site[FLEXIBLE_PAGES / STAMP_STRIDE];
static struct ps5wl_bigheap heaps[3] = {
	{ .lock = ATOMIC_FLAG_INIT, .max_range = PS5WL_BIGHEAP_MAX_RANGE, .max_block = PS5WL_BIGHEAP_MAX_BLOCK, .hd = flexible_hd, .ft = flexible_ft, .cookie = flexible_cookie, .placed = flexible_placed,
	  .stamped = flexible_stamped, .site = flexible_site },
	{ .lock = ATOMIC_FLAG_INIT, .max_range = PS5WL_BIGHEAP_GUEST_RANGE, .max_block = PS5WL_BIGHEAP_GUEST_MAX_BLOCK },
	{ .lock = ATOMIC_FLAG_INIT, .max_range = PS5WL_BIGHEAP_GUEST_RANGE, .max_block = PS5WL_BIGHEAP_GUEST_MAX_BLOCK },
};
struct ps5wl_bigheap *const ps5wl_bigheap_flexible = &heaps[0];
struct ps5wl_bigheap *const ps5wl_bigheap_guest = &heaps[1];
struct ps5wl_bigheap *const ps5wl_bigheap_device = &heaps[2];

/* Units taken out of the free space while the lock was held: given back to the backend after it is dropped. */
struct release { unsigned unit, n; };
#define MAX_RELEASES (QUAR_ENTRIES + 2u)

static void lock_take(struct ps5wl_bigheap *h)
{
	unsigned spins = 0;
	while (atomic_flag_test_and_set_explicit(&h->lock, memory_order_acquire))
		if (++spins > 128)
			sched_yield();
}

static void lock_drop(struct ps5wl_bigheap *h) { atomic_flag_clear_explicit(&h->lock, memory_order_release); }

static void run_set(struct ps5wl_bigheap *h, unsigned page, unsigned len, uint32_t kind)
{
	h->hd[page] = len | kind;
	h->ft[page + len - 1] = len;
}

/* Under lock.  Make [*page, *page + *len) one run of `kind`, merged with the neighbours of exactly that kind. */
static void merge(struct ps5wl_bigheap *h, unsigned *page, unsigned *len, uint32_t kind)
{
	unsigned p = *page, n = *len;

	if (p + n < h->npages && KIND(h->hd[p + n]) == kind) {
		const unsigned next = LEN(h->hd[p + n]);
		h->hd[p + n] = 0;
		n += next;
	}
	if (p > 0) {
		const unsigned before = h->ft[p - 1], start = p - before;
		if (KIND(h->hd[start]) == kind) {
			h->hd[p] = 0;
			p = start;
			n += before;
		}
	}
	run_set(h, p, n, kind);
	*page = p;
	*len = n;
}

static uint64_t whole_units(uint64_t bytes, uint64_t max)
{
	if (bytes > max)
		bytes = max;
	return bytes - bytes % PS5WL_BIGHEAP_UNIT;
}

static bool tables_map(struct ps5wl_bigheap *h)
{
	if (h->hd)
		return true;
	const size_t pages = (size_t)(h->max_range / PS5WL_BIGHEAP_PAGE), units = pages / UNIT_PAGES, stamps = pages / STAMP_STRIDE;
	const size_t bytes = stamps * sizeof(*h->site) + stamps / 64 * sizeof(*h->stamped) + units * sizeof(*h->cookie) + pages * (sizeof(*h->hd) + sizeof(*h->ft)) +
		units * sizeof(*h->placed);
	void *at = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (at == MAP_FAILED)
		return false;
	h->site = at;   /* the widest entries first: each table is aligned */
	h->stamped = (uint64_t *)(h->site + stamps);
	h->cookie = h->stamped + stamps / 64;
	h->hd = (uint32_t *)(h->cookie + units);
	h->ft = h->hd + pages;
	h->placed = (atomic_bool *)(h->ft + pages);
	return true;
}

bool ps5wl_bigheap_init(struct ps5wl_bigheap *h, const struct ps5wl_bigheap_backend *be, uint64_t range_bytes, uint64_t budget_bytes)
{
	if (!be || !be->reserve || !be->commit == !be->place || !be->decommit)
		return false;
	range_bytes = whole_units(range_bytes, h->max_range);
	budget_bytes = whole_units(budget_bytes, range_bytes);
	if (!range_bytes)
		return false;
	lock_take(h);
	const bool first = !h->backend;
	if (first)
		h->backend = be;
	lock_drop(h);
	if (!first)
		return false;
	void *at = NULL;
	if (!tables_map(h) || be->reserve((size_t)range_bytes, &at) || !at) {
		lock_take(h);
		h->backend = NULL;
		lock_drop(h);
		return false;
	}
	h->base = (uintptr_t)at;
	h->npages = (unsigned)(range_bytes / PS5WL_BIGHEAP_PAGE);
	h->limit_units = (unsigned)(budget_bytes / PS5WL_BIGHEAP_UNIT);
	h->slack = be->place ? 0 : SLACK_UNITS * UNIT_PAGES;
	run_set(h, 0, h->npages, HOLE);
	atomic_store_explicit(&h->enabled, true, memory_order_release);
	return true;
}

bool ps5wl_bigheap_enabled(const struct ps5wl_bigheap *h) { return atomic_load_explicit(&h->enabled, memory_order_acquire); }

static uint64_t *stamp_at(struct ps5wl_bigheap *h, unsigned page)
{
	return (uint64_t *)(h->base + (size_t)page * PS5WL_BIGHEAP_PAGE);
}

/* Under lock.  A freed block gets a stamp word in its first page of every STAMP_STRIDE pages, made of its own address so a block copied over it does not
 * match.  The next time those pages are handed out the words are read back: a different value is a write into the block after it was freed. */
static void poison(struct ps5wl_bigheap *h, unsigned page, unsigned len, uintptr_t from)
{
	for (unsigned p = (page + STAMP_STRIDE - 1) / STAMP_STRIDE * STAMP_STRIDE; p < page + len; p += STAMP_STRIDE) {
		uint64_t *w = stamp_at(h, p);
		*w = STAMP_MAGIC ^ (uint64_t)(uintptr_t)w;
		h->stamped[(p / STAMP_STRIDE) / 64] |= UINT64_C(1) << ((p / STAMP_STRIDE) % 64);
		h->site[p / STAMP_STRIDE] = from;
	}
}

static void poison_check(struct ps5wl_bigheap *h, unsigned page, unsigned len)
{
	for (unsigned p = (page + STAMP_STRIDE - 1) / STAMP_STRIDE * STAMP_STRIDE; p < page + len; p += STAMP_STRIDE) {
		const unsigned s = p / STAMP_STRIDE;
		const uint64_t bit = UINT64_C(1) << (s % 64);
		if (!(h->stamped[s / 64] & bit))
			continue;
		h->stamped[s / 64] &= ~bit;
		uint64_t *w = stamp_at(h, p);
		const uint64_t seen = *w;
		if (seen == (STAMP_MAGIC ^ (uint64_t)(uintptr_t)w))
			continue;
		if (atomic_fetch_add_explicit(&h->st_poison_hits, 1, memory_order_relaxed) == 0) {   /* the first one is the evidence */
			atomic_store_explicit(&h->st_poison_addr, (uint64_t)(uintptr_t)w, memory_order_relaxed);
			atomic_store_explicit(&h->st_poison_val, seen, memory_order_relaxed);
			atomic_store_explicit(&h->st_poison_site, (uint64_t)h->site[s], memory_order_relaxed);
		}
	}
}

/* Under lock.  First fit over the free runs, the block starting on a multiple of `align` pages. */
static void *take(struct ps5wl_bigheap *h, unsigned pages, unsigned align)
{
	if (h->free_pages < pages)
		return NULL;
	const uint32_t *const heads = h->hd;
	const unsigned end = h->npages;
	for (unsigned i = 0; i < end;) {
		const uint32_t hd = heads[i];
		const unsigned len = LEN(hd);
		if (KIND(hd) || len < pages) {
			i += len;
			continue;
		}
		const unsigned at = (i + align - 1) / align * align;
		if (at + pages <= i + len) {
			if (at > i)
				run_set(h, i, at - i, 0);
			if (at + pages < i + len)
				run_set(h, at + pages, i + len - at - pages, 0);
			run_set(h, at, pages, USED);
			h->free_pages -= pages;
			poison_check(h, at, pages);
			return (void *)(h->base + (size_t)at * PS5WL_BIGHEAP_PAGE);
		}
		i += len;
	}
	return NULL;
}

/* Under lock.  The free run [page, page + len) holds whole units: beyond the slack, the highest of them leave the free space (holes being given back) and go to
 * `rel` for the caller to decommit once the lock is dropped.  Returns whether it did. */
static bool trim(struct ps5wl_bigheap *h, unsigned page, unsigned len, struct release *rel)
{
	const unsigned u0 = (page + UNIT_PAGES - 1) / UNIT_PAGES, u1 = (page + len) / UNIT_PAGES;
	if (u1 <= u0 || h->free_pages <= h->slack)
		return false;
	unsigned n = u1 - u0;
	const unsigned spare = (h->free_pages - h->slack) / UNIT_PAGES;
	if (n > spare)
		n = spare;
	if (!n)
		return false;
	const unsigned c0 = (u1 - n) * UNIT_PAGES, c1 = u1 * UNIT_PAGES;
	if (c0 > page)
		run_set(h, page, c0 - page, 0);
	if (c1 < page + len)
		run_set(h, c1, page + len - c1, 0);
	for (unsigned u = u1 - n; u < u1; u++)
		run_set(h, u * UNIT_PAGES, UNIT_PAGES, HOLE | BUSY);
	for (unsigned s = c0 / STAMP_STRIDE; s < c1 / STAMP_STRIDE; s++)   /* the memory goes: its stamps with it */
		h->stamped[s / 64] &= ~(UINT64_C(1) << (s % 64));
	h->free_pages -= n * UNIT_PAGES;
	h->units_live -= n;
	rel->unit = u1 - n;
	rel->n = n;
	return true;
}

/* Under lock.  The run [page, page + freed) is free for good now: merge it with its free neighbours and trim what that leaves. */
static bool release_run(struct ps5wl_bigheap *h, unsigned page, unsigned freed, struct release *rel)
{
	unsigned len = freed;
	merge(h, &page, &len, 0);
	h->free_pages += freed;
	return trim(h, page, len, rel);
}

/* Under lock.  The oldest quarantined block becomes free. */
static bool quar_pop(struct ps5wl_bigheap *h, struct release *rel)
{
	const struct quar q = h->quar_ring[h->quar_head];

	h->quar_head = (h->quar_head + 1) % QUAR_ENTRIES;
	h->quar_count--;
	h->quar_pages -= q.len;
	atomic_fetch_sub_explicit(&h->st_quar_pages, q.len, memory_order_relaxed);
	return release_run(h, q.page, q.len, rel);
}

/* Under lock.  Every quarantined block becomes free: the heap is out of room, or it is being flushed. */
static unsigned quar_drain(struct ps5wl_bigheap *h, struct release *rels)
{
	unsigned n = 0;

	while (h->quar_count && n < MAX_RELEASES)
		if (quar_pop(h, &rels[n]))
			n++;
	return n;
}

static void do_releases(struct ps5wl_bigheap *h, const struct release *rels, unsigned n)
{
	const bool placed = h->backend->place;
	for (unsigned k = 0; k < n; k++)
		for (unsigned u = rels[k].unit; u < rels[k].unit + rels[k].n; u++) {
			unsigned page = u * UNIT_PAGES, len = UNIT_PAGES;
			if (placed) {   /* a plain hole before the backend has it back: from then on it may place it again, for another thread */
				atomic_store_explicit(&h->placed[u], false, memory_order_relaxed);
				lock_take(h);
				merge(h, &page, &len, HOLE);
				lock_drop(h);
			}
			const int rc = h->backend->decommit((void *)(h->base + (size_t)u * PS5WL_BIGHEAP_UNIT), PS5WL_BIGHEAP_UNIT, h->cookie[u]);
			if (placed) {
				atomic_fetch_add_explicit(&h->st_unmap, 1, memory_order_relaxed);
				atomic_fetch_sub_explicit(&h->st_mapped, PS5WL_BIGHEAP_UNIT, memory_order_relaxed);
				continue;
			}
			lock_take(h);
			if (rc) {   /* the memory is still there: it is free space again */
				merge(h, &page, &len, 0);
				h->free_pages += UNIT_PAGES;
				h->units_live++;
			} else {
				merge(h, &page, &len, HOLE);
			}
			lock_drop(h);
			if (rc) {
				atomic_fetch_add_explicit(&h->st_unmap_failed, 1, memory_order_relaxed);
			} else {
				atomic_fetch_add_explicit(&h->st_unmap, 1, memory_order_relaxed);
				atomic_fetch_sub_explicit(&h->st_mapped, PS5WL_BIGHEAP_UNIT, memory_order_relaxed);
			}
		}
}

static void count_units(struct ps5wl_bigheap *h, unsigned added, unsigned now)
{
	atomic_fetch_add_explicit(&h->st_map, added, memory_order_relaxed);
	atomic_fetch_add_explicit(&h->st_mapped, (uint64_t)added * PS5WL_BIGHEAP_UNIT, memory_order_relaxed);
	for (uint64_t peak = atomic_load(&h->st_units_peak); now > peak && !atomic_compare_exchange_weak(&h->st_units_peak, &peak, now););
}

/* With `growing` held.  The backend chooses where whole units for `pages` lie. */
static bool place_units(struct ps5wl_bigheap *h, unsigned pages)
{
	const unsigned n = (pages + UNIT_PAGES - 1) / UNIT_PAGES;
	lock_take(h);
	const bool room = h->units_live + n <= h->limit_units;
	lock_drop(h);
	if (!room) {
		atomic_fetch_add_explicit(&h->st_fb_cap, 1, memory_order_relaxed);
		return false;
	}
	const void *va = h->backend->place((size_t)n * PS5WL_BIGHEAP_UNIT);
	if (!va) {
		atomic_fetch_add_explicit(&h->st_fb_map, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&h->st_map_failed, 1, memory_order_relaxed);
		return false;
	}
	unsigned page = (unsigned)(((uintptr_t)va - h->base) / PS5WL_BIGHEAP_PAGE), len = n * UNIT_PAGES, i = 0;
	for (unsigned u = 0; u < n; u++)
		atomic_store_explicit(&h->placed[page / UNIT_PAGES + u], true, memory_order_relaxed);
	lock_take(h);
	while (i + LEN(h->hd[i]) <= page)
		i += LEN(h->hd[i]);
	const unsigned end = i + LEN(h->hd[i]);   /* the hole it lies in: the backend places only what it was given back or never placed */
	if (page > i)
		run_set(h, i, page - i, HOLE);
	if (page + len < end)
		run_set(h, page + len, end - page - len, HOLE);
	merge(h, &page, &len, 0);
	h->free_pages += n * UNIT_PAGES;
	h->units_live += n;
	const unsigned now = h->units_live;
	lock_drop(h);
	count_units(h, n, now);
	return true;
}

/* With `growing` held.  Commits up to `n` units into the first hole that holds them (`at`, chosen under the lock); returns how many it committed. */
static unsigned commit_units(struct ps5wl_bigheap *h, unsigned at, unsigned n)
{
	unsigned done = 0;
	for (; done < n; done++) {
		const unsigned u = at / UNIT_PAGES + done;
		uint64_t ck = 0;
		if (h->backend->commit((void *)(h->base + (size_t)u * PS5WL_BIGHEAP_UNIT), PS5WL_BIGHEAP_UNIT, &ck))
			break;
		h->cookie[u] = ck;
	}
	lock_take(h);
	for (unsigned k = 0; k < n; k++) {
		unsigned page = at + k * UNIT_PAGES, len = UNIT_PAGES;
		merge(h, &page, &len, k < done ? 0u : HOLE);
	}
	h->free_pages += done * UNIT_PAGES;
	h->units_live += done;
	const unsigned now = h->units_live;
	lock_drop(h);
	count_units(h, done, now);
	if (done < n)
		atomic_fetch_add_explicit(&h->st_map_failed, 1, memory_order_relaxed);
	return done;
}

/* Under lock.  The first hole that, with the free run just below it, holds `pages` aligned to `align` pages, within the budget: its first page (npages:
 * none) and the units to commit; those are marked busy. */
static unsigned pick_hole(struct ps5wl_bigheap *h, unsigned pages, unsigned align, unsigned *n)
{
	for (unsigned i = 0; i < h->npages;) {
		const uint32_t hd = h->hd[i];
		const unsigned len = LEN(hd);
		if (KIND(hd) == HOLE) {
			const unsigned below = i > 0 && !KIND(h->hd[i - h->ft[i - 1]]) ? h->ft[i - 1] : 0;
			const unsigned need = pages + (below ? align - 1 : 0);
			const unsigned want = need > below ? (need - below + UNIT_PAGES - 1) / UNIT_PAGES : 1;
			if (h->units_live + want > h->limit_units)
				return h->npages;
			if (want * UNIT_PAGES <= len) {
				if (want * UNIT_PAGES < len)
					run_set(h, i + want * UNIT_PAGES, len - want * UNIT_PAGES, HOLE);
				for (unsigned k = 0; k < want; k++)
					run_set(h, i + k * UNIT_PAGES, UNIT_PAGES, HOLE | BUSY);
				*n = want;
				return i;
			}
		}
		i += len;
	}
	return h->npages;
}

/* One thread at a time commits units for a request of `pages`.  Another thread's request waits for that commit (it may make room for it too) and is then
 * tried again: true.  false: nothing more can be committed for it. */
static bool grow(struct ps5wl_bigheap *h, unsigned pages, unsigned align)
{
	if (atomic_exchange_explicit(&h->growing, true, memory_order_acquire)) {
		atomic_fetch_add_explicit(&h->st_fb_busy, 1, memory_order_relaxed);
		while (atomic_load_explicit(&h->growing, memory_order_acquire))
			sched_yield();
		return true;
	}
	bool ok = false;
	if (h->backend->place) {   /* a refusal costs no kernel call: no back-off */
		ok = place_units(h, pages);
		goto out;
	}
	const unsigned backoff = atomic_load_explicit(&h->map_backoff, memory_order_relaxed);
	if (backoff) {
		atomic_store_explicit(&h->map_backoff, backoff - 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&h->st_fb_map, 1, memory_order_relaxed);
		goto out;
	}
	unsigned n = 0;
	lock_take(h);
	const unsigned at = pick_hole(h, pages, align, &n);
	lock_drop(h);
	if (at == h->npages) {
		atomic_fetch_add_explicit(&h->st_fb_cap, 1, memory_order_relaxed);
		goto out;
	}
	ok = commit_units(h, at, n) == n;
	if (!ok) {
		atomic_fetch_add_explicit(&h->st_fb_map, 1, memory_order_relaxed);
		atomic_store_explicit(&h->map_backoff, MAP_BACKOFF, memory_order_relaxed);
	}
out:
	atomic_store_explicit(&h->growing, false, memory_order_release);
	return ok;
}

void *ps5wl_bigheap_alloc(struct ps5wl_bigheap *h, size_t size, size_t alignment)
{
	if (!ps5wl_bigheap_enabled(h) || !size || (alignment & (alignment - 1)) || alignment > PS5WL_BIGHEAP_UNIT)
		return NULL;
	if (size > h->max_block) {
		atomic_fetch_add_explicit(&h->st_fb_full, 1, memory_order_relaxed);
		return NULL;
	}
	const unsigned pages = (unsigned)((size + PS5WL_BIGHEAP_PAGE - 1) / PS5WL_BIGHEAP_PAGE);
	const unsigned align = alignment > PS5WL_BIGHEAP_PAGE ? (unsigned)(alignment / PS5WL_BIGHEAP_PAGE) : 1u;
	for (;;) {   /* until served, or nothing more can be committed for it */
		struct release rels[MAX_RELEASES];
		unsigned nrel = 0;

		lock_take(h);
		void *p = take(h, pages, align);
		if (!p && h->quar_count) {   /* no room: the quarantine gives its blocks back before the heap commits a unit or refuses */
			nrel = quar_drain(h, rels);
			p = take(h, pages, align);
		}
		lock_drop(h);
		do_releases(h, rels, nrel);
		if (p) {
			const uint64_t bytes = (uint64_t)pages * PS5WL_BIGHEAP_PAGE;
			const uint64_t live = atomic_fetch_add_explicit(&h->st_live, bytes, memory_order_relaxed) + bytes;
			for (uint64_t peak = atomic_load(&h->st_live_peak); live > peak && !atomic_compare_exchange_weak(&h->st_live_peak, &peak, live););
			atomic_fetch_add_explicit(&h->st_alloc, 1, memory_order_relaxed);
			return p;
		}
		if (!grow(h, pages, align))
			return NULL;
	}
}

void ps5wl_bigheap_retry(struct ps5wl_bigheap *h) { atomic_store_explicit(&h->map_backoff, 0, memory_order_relaxed); }

bool ps5wl_bigheap_owns(const struct ps5wl_bigheap *h, const void *ptr)
{
	const uintptr_t off = (uintptr_t)ptr - h->base;
	return ps5wl_bigheap_enabled(h) && off < (size_t)h->npages * PS5WL_BIGHEAP_PAGE &&
		(!h->backend->place || atomic_load_explicit(&h->placed[off / PS5WL_BIGHEAP_UNIT], memory_order_relaxed));
}

size_t ps5wl_bigheap_usable(const struct ps5wl_bigheap *h, const void *ptr)
{
	if (!ps5wl_bigheap_owns(h, ptr))
		return 0;
	const size_t off = (uintptr_t)ptr - h->base;
	if (off % PS5WL_BIGHEAP_PAGE)
		return 0;
	const uint32_t hd = h->hd[off / PS5WL_BIGHEAP_PAGE];
	return (hd & USED) && !(hd & QUAR) ? (size_t)LEN(hd) * PS5WL_BIGHEAP_PAGE : 0;
}

bool ps5wl_bigheap_free_site(struct ps5wl_bigheap *h, void *ptr, uintptr_t from)
{
	if (!ps5wl_bigheap_owns(h, ptr))
		return false;
	struct release rels[MAX_RELEASES];
	unsigned nrel = 0;
	const size_t off = (uintptr_t)ptr - h->base;
	const unsigned page = (unsigned)(off / PS5WL_BIGHEAP_PAGE);
	lock_take(h);
	const uint32_t hd = h->hd[page];
	if ((off % PS5WL_BIGHEAP_PAGE) || !(hd & USED)) {
		lock_drop(h);   /* not a live block start of ours (double or interior free): ours by address, so never hand it to another allocator */
		return true;
	}
	if (hd & QUAR) {
		lock_drop(h);   /* freed already and still held back: a double free, counted and ignored */
		atomic_fetch_add_explicit(&h->st_double_free, 1, memory_order_relaxed);
		return true;
	}
	const unsigned freed = LEN(hd);
	poison(h, page, freed, from);
	h->hd[page] = hd | QUAR;
	h->quar_ring[(h->quar_head + h->quar_count) % QUAR_ENTRIES] = (struct quar){ page, freed };
	h->quar_count++;
	h->quar_pages += freed;
	atomic_fetch_add_explicit(&h->st_quar_pages, freed, memory_order_relaxed);
	while (nrel < MAX_RELEASES && h->quar_count && (h->quar_count == QUAR_ENTRIES || h->quar_pages > QUAR_PAGES))
		if (quar_pop(h, &rels[nrel]))
			nrel++;
	lock_drop(h);
	const uint64_t bytes = (uint64_t)freed * PS5WL_BIGHEAP_PAGE;
	atomic_fetch_sub_explicit(&h->st_live, bytes, memory_order_relaxed);
	atomic_fetch_add_explicit(&h->st_free, 1, memory_order_relaxed);
	do_releases(h, rels, nrel);
	return true;
}

bool ps5wl_bigheap_free(struct ps5wl_bigheap *h, void *ptr) { return ps5wl_bigheap_free_site(h, ptr, (uintptr_t)__builtin_return_address(0)); }

void ps5wl_bigheap_flush(struct ps5wl_bigheap *h)
{
	struct release rels[MAX_RELEASES];
	unsigned n;

	do {
		lock_take(h);
		n = quar_drain(h, rels);
		const bool more = h->quar_count != 0;
		lock_drop(h);
		do_releases(h, rels, n);
		if (!more)
			break;
	} while (n);
}

void ps5wl_bigheap_stats(struct ps5wl_bigheap *h, struct ps5wl_bigheap_stats *out)
{
	memset(out, 0, sizeof(*out));
	lock_take(h);
	out->units = h->units_live;
	out->budget_bytes = (uint64_t)h->limit_units * PS5WL_BIGHEAP_UNIT;
	lock_drop(h);
	out->units_peak = atomic_load(&h->st_units_peak);
	out->mapped_bytes = atomic_load(&h->st_mapped);
	out->live_bytes = atomic_load(&h->st_live);
	out->live_peak = atomic_load(&h->st_live_peak);
	out->alloc_n = atomic_load(&h->st_alloc);
	out->free_n = atomic_load(&h->st_free);
	out->map_n = atomic_load(&h->st_map);
	out->unmap_n = atomic_load(&h->st_unmap);
	out->map_failed = atomic_load(&h->st_map_failed);
	out->unmap_failed = atomic_load(&h->st_unmap_failed);
	out->fallback_cap = atomic_load(&h->st_fb_cap);
	out->fallback_map = atomic_load(&h->st_fb_map);
	out->fallback_busy = atomic_load(&h->st_fb_busy);
	out->fallback_full = atomic_load(&h->st_fb_full);
	out->quarantine_pages = atomic_load(&h->st_quar_pages);
	out->poison_hits = atomic_load(&h->st_poison_hits);
	out->poison_addr = atomic_load(&h->st_poison_addr);
	out->poison_val = atomic_load(&h->st_poison_val);
	out->poison_site = atomic_load(&h->st_poison_site);
	out->double_frees = atomic_load(&h->st_double_free);
}
