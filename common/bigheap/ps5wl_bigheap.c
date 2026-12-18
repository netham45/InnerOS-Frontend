/* Large-block heap; see ps5wl_bigheap.h. */
#include "ps5wl_bigheap.h"

#include <sched.h>
#include <stdatomic.h>
#include <string.h>

#define PAGES ((unsigned)(PS5WL_BIGHEAP_CHUNK / PS5WL_BIGHEAP_PAGE))
#define USED 0x8000u
#define QUAR 0x4000u   /* a freed block held back from reuse: still USED to every scan, never handed out, never freed twice */
#define LEN(h) ((unsigned)((h) & 0x3fffu))
#define MAP_BACKOFF 256u

/* A freed block is quarantined before its pages can be handed out again: a stale pointer into it (a destroyed object another thread still touches) then
 * writes into memory nobody owns instead of into the next block's data.  Taken back when space runs out (alloc drains it before mapping a chunk), when the
 * ring is full, or past QUAR_PAGES, so it never costs capacity, only reuse distance. */
#define QUAR_ENTRIES 32u
#define QUAR_PAGES 1024u            /* 16 MiB */
#define STAMP_STRIDE 4u             /* a stamp word at the first page of every 4th page (64 KiB) of a freed block: every block of the 64 KiB minimum has one */
#define STAMPS (PAGES / STAMP_STRIDE)
#define STAMP_MAGIC UINT64_C(0xF4EEDEADC0DEF00D)

enum { SLOT_EMPTY, SLOT_LIVE, SLOT_BUSY };   /* BUSY: being mapped, or being unmapped after its last block went */

/* A chunk is PAGES pages cut into runs.  hd[p] at a run's first page is (length | USED?), ft[p] at its last page is the length: the usual boundary tags,
 * so a freed run merges with both neighbours without a search.  All entries at other pages are stale and never read. */
struct chunk {
	_Atomic uintptr_t base;   /* nonzero exactly while the chunk is LIVE; the lock-free readers' test */
	uint64_t cookie;
	uint32_t free_pages;
	int state;
	uint16_t hd[PAGES], ft[PAGES];
	uint64_t stamped[STAMPS / 64];   /* stamp words written into freed memory and not yet checked */
	uintptr_t site[STAMPS];          /* who freed the block that holds each stamp */
};

struct quar { unsigned slot, page, len; };

static struct chunk chunks[PS5WL_BIGHEAP_MAX_CHUNKS];
static atomic_flag lock = ATOMIC_FLAG_INIT;
static const struct ps5wl_bigheap_backend *backend;
static uint64_t cap_bytes, reserve_bytes;
static unsigned live_chunks;                  /* under lock */
static uint64_t free_total;                   /* free pages over all live chunks, under lock */
static struct quar quar_ring[QUAR_ENTRIES];   /* under lock */
static unsigned quar_head, quar_count, quar_pages;
static atomic_bool enabled, growing;
static atomic_uint map_backoff;
static _Atomic uintptr_t range_lo = UINTPTR_MAX, range_hi;

static _Atomic uint64_t st_chunks_peak, st_mapped, st_live, st_live_peak, st_alloc, st_free, st_map, st_unmap, st_map_failed;
static _Atomic uint64_t st_fb_cap, st_fb_headroom, st_fb_busy, st_fb_full;
static _Atomic uint64_t st_poison_hits, st_poison_addr, st_poison_val, st_poison_site, st_double_free, st_quar_pages;

/* A chunk that went back to the backend while the lock was held: the unmap itself runs after the lock is dropped. */
struct release { void *base; uint64_t cookie; struct chunk *chunk; };
#define MAX_RELEASES (QUAR_ENTRIES + 2u)

static void lock_take(void)
{
	unsigned spins = 0;
	while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire))
		if (++spins > 128)
			sched_yield();
}

static void lock_drop(void) { atomic_flag_clear_explicit(&lock, memory_order_release); }

bool ps5wl_bigheap_init(const struct ps5wl_bigheap_backend *be, uint64_t max_bytes, uint64_t reserve)
{
	if (!be || !be->map || !be->unmap || max_bytes < PS5WL_BIGHEAP_CHUNK)
		return false;
	lock_take();
	bool first = !backend;
	if (first) {
		backend = be;
		cap_bytes = max_bytes > (uint64_t)PS5WL_BIGHEAP_MAX_CHUNKS * PS5WL_BIGHEAP_CHUNK ? (uint64_t)PS5WL_BIGHEAP_MAX_CHUNKS * PS5WL_BIGHEAP_CHUNK : max_bytes;
		reserve_bytes = reserve;
	}
	lock_drop();
	if (first)
		atomic_store_explicit(&enabled, true, memory_order_release);
	return first;
}

static void run_set(struct chunk *c, unsigned page, unsigned len, bool used)
{
	c->hd[page] = (uint16_t)(len | (used ? USED : 0u));
	c->ft[page + len - 1] = (uint16_t)len;
}

static uint64_t *stamp_at(struct chunk *c, unsigned page)
{
	return (uint64_t *)((char *)atomic_load_explicit(&c->base, memory_order_relaxed) + (size_t)page * PS5WL_BIGHEAP_PAGE);
}

/* Under lock.  A freed block gets a stamp word in its first page of every STAMP_STRIDE pages, made of its own address so a block copied over it does not
 * match.  The next time those pages are handed out the words are read back: a different value is a write into the block after it was freed. */
static void poison(struct chunk *c, unsigned page, unsigned len, uintptr_t site)
{
	for (unsigned p = (page + STAMP_STRIDE - 1) / STAMP_STRIDE * STAMP_STRIDE; p < page + len; p += STAMP_STRIDE) {
		uint64_t *w = stamp_at(c, p);
		*w = STAMP_MAGIC ^ (uint64_t)(uintptr_t)w;
		c->stamped[(p / STAMP_STRIDE) / 64] |= UINT64_C(1) << ((p / STAMP_STRIDE) % 64);
		c->site[p / STAMP_STRIDE] = site;
	}
}

static void poison_check(struct chunk *c, unsigned page, unsigned len)
{
	for (unsigned p = (page + STAMP_STRIDE - 1) / STAMP_STRIDE * STAMP_STRIDE; p < page + len; p += STAMP_STRIDE) {
		const unsigned s = p / STAMP_STRIDE;
		const uint64_t bit = UINT64_C(1) << (s % 64);
		if (!(c->stamped[s / 64] & bit))
			continue;
		c->stamped[s / 64] &= ~bit;
		uint64_t *w = stamp_at(c, p);
		const uint64_t seen = *w;
		if (seen == (STAMP_MAGIC ^ (uint64_t)(uintptr_t)w))
			continue;
		if (atomic_fetch_add_explicit(&st_poison_hits, 1, memory_order_relaxed) == 0) {   /* the first one is the evidence */
			atomic_store_explicit(&st_poison_addr, (uint64_t)(uintptr_t)w, memory_order_relaxed);
			atomic_store_explicit(&st_poison_val, seen, memory_order_relaxed);
			atomic_store_explicit(&st_poison_site, (uint64_t)c->site[s], memory_order_relaxed);
		}
	}
}

/* Under lock.  First fit over the runs of the first chunk that has room. */
static void *take(unsigned pages)
{
	for (unsigned s = 0; s < PS5WL_BIGHEAP_MAX_CHUNKS; s++) {
		struct chunk *c = &chunks[s];
		if (c->state != SLOT_LIVE || c->free_pages < pages)
			continue;
		for (unsigned i = 0; i < PAGES;) {
			const unsigned h = c->hd[i], len = LEN(h);
			if (!(h & USED) && len >= pages) {
				if (len > pages)
					run_set(c, i + pages, len - pages, false);
				run_set(c, i, pages, true);
				c->free_pages -= pages;
				free_total -= pages;
				poison_check(c, i, pages);
				return (char *)atomic_load_explicit(&c->base, memory_order_relaxed) + (size_t)i * PS5WL_BIGHEAP_PAGE;
			}
			i += len;
		}
	}
	return NULL;
}

/* Under lock.  The run [page, page+freed) is free for good now: merge it with its free neighbours, and when that leaves its chunk completely free (and
 * the others hold at least half a chunk of free space, so a mostly full heap does not map and unmap a chunk around every burst, and never the last
 * chunk) hand the chunk to `rel` for the caller to unmap once the lock is dropped.  Returns whether it did. */
static bool release_run(struct chunk *c, unsigned page, unsigned freed, struct release *rel)
{
	unsigned len = freed;

	if (page + len < PAGES && !(c->hd[page + len] & USED)) {
		const unsigned next = LEN(c->hd[page + len]);
		c->hd[page + len] = 0;
		len += next;
	}
	if (page > 0) {
		const unsigned before = c->ft[page - 1], start = page - before;
		if (before && !(c->hd[start] & USED)) {
			c->hd[page] = 0;
			page = start;
			len += before;
		}
	}
	run_set(c, page, len, false);
	c->free_pages += freed;
	free_total += freed;
	if (c->free_pages == PAGES && live_chunks > 1 && free_total - PAGES >= PAGES / 2) {
		rel->base = (void *)atomic_load_explicit(&c->base, memory_order_relaxed);
		rel->cookie = c->cookie;
		rel->chunk = c;
		atomic_store_explicit(&c->base, 0, memory_order_release);
		c->state = SLOT_BUSY;
		free_total -= PAGES;
		live_chunks--;
		return true;
	}
	return false;
}

/* Under lock.  The oldest quarantined block becomes free. */
static bool quar_pop(struct release *rel)
{
	const struct quar q = quar_ring[quar_head];
	struct chunk *c = &chunks[q.slot];

	quar_head = (quar_head + 1) % QUAR_ENTRIES;
	quar_count--;
	quar_pages -= q.len;
	atomic_fetch_sub_explicit(&st_quar_pages, q.len, memory_order_relaxed);
	c->hd[q.page] = (uint16_t)q.len;   /* the USED and QUAR marks go: release_run merges the run with its free neighbours */
	return release_run(c, q.page, q.len, rel);
}

/* Under lock.  Every quarantined block becomes free: the heap is out of room, or it is being flushed. */
static unsigned quar_drain(struct release *rels)
{
	unsigned n = 0;

	while (quar_count && n < MAX_RELEASES)
		if (quar_pop(&rels[n]))
			n++;
	return n;
}

static void do_releases(struct release *rels, unsigned n)
{
	for (unsigned k = 0; k < n; k++) {
		backend->unmap(rels[k].base, PS5WL_BIGHEAP_CHUNK, rels[k].cookie);
		atomic_fetch_add_explicit(&st_unmap, 1, memory_order_relaxed);
		atomic_fetch_sub_explicit(&st_mapped, PS5WL_BIGHEAP_CHUNK, memory_order_relaxed);
		lock_take();
		rels[k].chunk->state = SLOT_EMPTY;
		lock_drop();
	}
}

/* One thread at a time maps a chunk; the others fall back to the process allocator for that request instead of queueing behind a kernel call. */
static bool grow(void)
{
	if (atomic_exchange_explicit(&growing, true, memory_order_acquire)) {
		atomic_fetch_add_explicit(&st_fb_busy, 1, memory_order_relaxed);
		return false;
	}
	bool ok = false;
	unsigned backoff = atomic_load_explicit(&map_backoff, memory_order_relaxed);
	if (backoff) {
		atomic_store_explicit(&map_backoff, backoff - 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_fb_headroom, 1, memory_order_relaxed);
		goto out;
	}
	lock_take();
	unsigned slot = PS5WL_BIGHEAP_MAX_CHUNKS;
	if ((uint64_t)(live_chunks + 1) * PS5WL_BIGHEAP_CHUNK <= cap_bytes)
		for (unsigned s = 0; s < PS5WL_BIGHEAP_MAX_CHUNKS; s++)
			if (chunks[s].state == SLOT_EMPTY) {
				slot = s;
				chunks[s].state = SLOT_BUSY;
				break;
			}
	lock_drop();
	if (slot == PS5WL_BIGHEAP_MAX_CHUNKS) {
		atomic_fetch_add_explicit(&st_fb_cap, 1, memory_order_relaxed);
		goto out;
	}
	void *base = NULL;
	uint64_t cookie = 0;
	const bool short_of_room = backend->headroom && backend->headroom() < (uint64_t)PS5WL_BIGHEAP_CHUNK + reserve_bytes;
	const int rc = short_of_room ? -1 : backend->map(PS5WL_BIGHEAP_CHUNK, &base, &cookie);
	if (rc || !base) {
		if (!short_of_room)
			atomic_fetch_add_explicit(&st_map_failed, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_fb_headroom, 1, memory_order_relaxed);
		atomic_store_explicit(&map_backoff, MAP_BACKOFF, memory_order_relaxed);
		lock_take();
		chunks[slot].state = SLOT_EMPTY;
		lock_drop();
		goto out;
	}
	struct chunk *c = &chunks[slot];
	lock_take();
	memset(c->hd, 0, sizeof(c->hd));
	memset(c->ft, 0, sizeof(c->ft));
	memset(c->stamped, 0, sizeof(c->stamped));
	c->cookie = cookie;
	c->free_pages = PAGES;
	run_set(c, 0, PAGES, false);
	c->state = SLOT_LIVE;
	atomic_store_explicit(&c->base, (uintptr_t)base, memory_order_release);
	free_total += PAGES;
	const unsigned now = ++live_chunks;
	lock_drop();
	for (uintptr_t lo = atomic_load(&range_lo); (uintptr_t)base < lo && !atomic_compare_exchange_weak(&range_lo, &lo, (uintptr_t)base););
	for (uintptr_t hi = atomic_load(&range_hi); (uintptr_t)base + PS5WL_BIGHEAP_CHUNK > hi &&
	     !atomic_compare_exchange_weak(&range_hi, &hi, (uintptr_t)base + PS5WL_BIGHEAP_CHUNK););
	atomic_fetch_add_explicit(&st_map, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_mapped, PS5WL_BIGHEAP_CHUNK, memory_order_relaxed);
	for (uint64_t peak = atomic_load(&st_chunks_peak); now > peak && !atomic_compare_exchange_weak(&st_chunks_peak, &peak, now););
	ok = true;
out:
	atomic_store_explicit(&growing, false, memory_order_release);
	return ok;
}

void *ps5wl_bigheap_alloc(size_t size, size_t alignment)
{
	if (!atomic_load_explicit(&enabled, memory_order_acquire) || size < PS5WL_BIGHEAP_MIN || alignment > PS5WL_BIGHEAP_PAGE)
		return NULL;
	if (size > PS5WL_BIGHEAP_CHUNK) {
		atomic_fetch_add_explicit(&st_fb_full, 1, memory_order_relaxed);
		return NULL;
	}
	const unsigned pages = (unsigned)((size + PS5WL_BIGHEAP_PAGE - 1) / PS5WL_BIGHEAP_PAGE);
	for (int attempt = 0; attempt < 2; attempt++) {
		struct release rels[MAX_RELEASES];
		unsigned nrel = 0;

		lock_take();
		void *p = take(pages);
		if (!p && quar_count) {   /* no room: the quarantine gives its blocks back before the heap maps another chunk or refuses */
			nrel = quar_drain(rels);
			p = take(pages);
		}
		lock_drop();
		do_releases(rels, nrel);
		if (p) {
			const uint64_t bytes = (uint64_t)pages * PS5WL_BIGHEAP_PAGE;
			const uint64_t live = atomic_fetch_add_explicit(&st_live, bytes, memory_order_relaxed) + bytes;
			for (uint64_t peak = atomic_load(&st_live_peak); live > peak && !atomic_compare_exchange_weak(&st_live_peak, &peak, live););
			atomic_fetch_add_explicit(&st_alloc, 1, memory_order_relaxed);
			return p;
		}
		if (attempt == 0 && !grow())
			return NULL;
	}
	atomic_fetch_add_explicit(&st_fb_full, 1, memory_order_relaxed);
	return NULL;
}

static struct chunk *chunk_of(const void *ptr)
{
	const uintptr_t u = (uintptr_t)ptr;
	if (u < atomic_load_explicit(&range_lo, memory_order_relaxed) || u >= atomic_load_explicit(&range_hi, memory_order_relaxed))
		return NULL;
	for (unsigned s = 0; s < PS5WL_BIGHEAP_MAX_CHUNKS; s++) {
		const uintptr_t base = atomic_load_explicit(&chunks[s].base, memory_order_acquire);
		if (base && u - base < PS5WL_BIGHEAP_CHUNK)
			return &chunks[s];
	}
	return NULL;
}

bool ps5wl_bigheap_owns(const void *ptr) { return chunk_of(ptr) != NULL; }

size_t ps5wl_bigheap_usable(const void *ptr)
{
	struct chunk *c = chunk_of(ptr);
	if (!c)
		return 0;
	const size_t off = (uintptr_t)ptr - atomic_load_explicit(&c->base, memory_order_relaxed);
	if (off % PS5WL_BIGHEAP_PAGE)
		return 0;
	const unsigned h = c->hd[off / PS5WL_BIGHEAP_PAGE];
	return (h & USED) && !(h & QUAR) ? (size_t)LEN(h) * PS5WL_BIGHEAP_PAGE : 0;
}

bool ps5wl_bigheap_free_site(void *ptr, uintptr_t site)
{
	if (!chunk_of(ptr))
		return false;
	struct release rels[MAX_RELEASES];
	unsigned nrel = 0;
	lock_take();
	struct chunk *c = chunk_of(ptr);   /* again under the lock: a concurrent release may have emptied the slot (then the pointer was never live: ignore) */
	if (!c) {
		lock_drop();
		return true;
	}
	const size_t off = (uintptr_t)ptr - atomic_load_explicit(&c->base, memory_order_relaxed);
	const unsigned page = (unsigned)(off / PS5WL_BIGHEAP_PAGE);
	if ((off % PS5WL_BIGHEAP_PAGE) || !(c->hd[page] & USED)) {
		lock_drop();   /* not a live block start of ours (double or interior free): ours by address, so never hand it to the process allocator */
		return true;
	}
	if (c->hd[page] & QUAR) {
		lock_drop();   /* freed already and still held back: a double free, counted and ignored */
		atomic_fetch_add_explicit(&st_double_free, 1, memory_order_relaxed);
		return true;
	}
	const unsigned freed = LEN(c->hd[page]);
	poison(c, page, freed, site);
	c->hd[page] |= QUAR;
	quar_ring[(quar_head + quar_count) % QUAR_ENTRIES] = (struct quar){ (unsigned)(c - chunks), page, freed };
	quar_count++;
	quar_pages += freed;
	atomic_fetch_add_explicit(&st_quar_pages, freed, memory_order_relaxed);
	while (nrel < MAX_RELEASES && quar_count && (quar_count == QUAR_ENTRIES || quar_pages > QUAR_PAGES))
		if (quar_pop(&rels[nrel]))
			nrel++;
	lock_drop();
	const uint64_t bytes = (uint64_t)freed * PS5WL_BIGHEAP_PAGE;
	atomic_fetch_sub_explicit(&st_live, bytes, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_free, 1, memory_order_relaxed);
	do_releases(rels, nrel);
	return true;
}

bool ps5wl_bigheap_free(void *ptr) { return ps5wl_bigheap_free_site(ptr, (uintptr_t)__builtin_return_address(0)); }

void ps5wl_bigheap_flush(void)
{
	struct release rels[MAX_RELEASES];
	unsigned n;

	do {
		lock_take();
		n = quar_drain(rels);
		const bool more = quar_count != 0;
		lock_drop();
		do_releases(rels, n);
		if (!more)
			break;
	} while (n);
}

void ps5wl_bigheap_stats(struct ps5wl_bigheap_stats *out)
{
	memset(out, 0, sizeof(*out));
	lock_take();
	out->chunks = live_chunks;
	out->max_bytes = cap_bytes;
	out->reserve_bytes = reserve_bytes;
	lock_drop();
	out->chunks_peak = atomic_load(&st_chunks_peak);
	out->mapped_bytes = atomic_load(&st_mapped);
	out->live_bytes = atomic_load(&st_live);
	out->live_peak = atomic_load(&st_live_peak);
	out->alloc_n = atomic_load(&st_alloc);
	out->free_n = atomic_load(&st_free);
	out->map_n = atomic_load(&st_map);
	out->unmap_n = atomic_load(&st_unmap);
	out->map_failed = atomic_load(&st_map_failed);
	out->fallback_cap = atomic_load(&st_fb_cap);
	out->fallback_headroom = atomic_load(&st_fb_headroom);
	out->fallback_busy = atomic_load(&st_fb_busy);
	out->fallback_full = atomic_load(&st_fb_full);
	out->quarantine_pages = atomic_load(&st_quar_pages);
	out->poison_hits = atomic_load(&st_poison_hits);
	out->poison_addr = atomic_load(&st_poison_addr);
	out->poison_val = atomic_load(&st_poison_val);
	out->poison_site = atomic_load(&st_poison_site);
	out->double_frees = atomic_load(&st_double_free);
}
