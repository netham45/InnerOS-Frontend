/* Large-block heap; see ps5wl_bigheap.h. */
#include "ps5wl_bigheap.h"

#include <sched.h>
#include <stdatomic.h>
#include <string.h>

#define PAGES ((unsigned)(PS5WL_BIGHEAP_CHUNK / PS5WL_BIGHEAP_PAGE))
#define USED 0x8000u
#define LEN(h) ((unsigned)((h) & 0x7fffu))
#define MAP_BACKOFF 256u

enum { SLOT_EMPTY, SLOT_LIVE, SLOT_BUSY };   /* BUSY: being mapped, or being unmapped after its last block went */

/* A chunk is PAGES pages cut into runs.  hd[p] at a run's first page is (length | USED?), ft[p] at its last page is the length: the usual boundary tags,
 * so a freed run merges with both neighbours without a search.  All entries at other pages are stale and never read. */
struct chunk {
	_Atomic uintptr_t base;   /* nonzero exactly while the chunk is LIVE; the lock-free readers' test */
	uint64_t cookie;
	uint32_t free_pages;
	int state;
	uint16_t hd[PAGES], ft[PAGES];
};

static struct chunk chunks[PS5WL_BIGHEAP_MAX_CHUNKS];
static atomic_flag lock = ATOMIC_FLAG_INIT;
static const struct ps5wl_bigheap_backend *backend;
static uint64_t cap_bytes, reserve_bytes;
static unsigned live_chunks;                  /* under lock */
static uint64_t free_total;                   /* free pages over all live chunks, under lock */
static atomic_bool enabled, growing;
static atomic_uint map_backoff;
static _Atomic uintptr_t range_lo = UINTPTR_MAX, range_hi;

static _Atomic uint64_t st_chunks_peak, st_mapped, st_live, st_live_peak, st_alloc, st_free, st_map, st_unmap, st_map_failed;
static _Atomic uint64_t st_fb_cap, st_fb_headroom, st_fb_busy, st_fb_full;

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
				return (char *)atomic_load_explicit(&c->base, memory_order_relaxed) + (size_t)i * PS5WL_BIGHEAP_PAGE;
			}
			i += len;
		}
	}
	return NULL;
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
		lock_take();
		void *p = take(pages);
		lock_drop();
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
	return (h & USED) ? (size_t)LEN(h) * PS5WL_BIGHEAP_PAGE : 0;
}

bool ps5wl_bigheap_free(void *ptr)
{
	if (!chunk_of(ptr))
		return false;
	lock_take();
	struct chunk *c = chunk_of(ptr);   /* again under the lock: a concurrent release may have emptied the slot (then the pointer was never live: ignore) */
	if (!c) {
		lock_drop();
		return true;
	}
	const size_t off = (uintptr_t)ptr - atomic_load_explicit(&c->base, memory_order_relaxed);
	unsigned page = (unsigned)(off / PS5WL_BIGHEAP_PAGE), len;
	if ((off % PS5WL_BIGHEAP_PAGE) || !(c->hd[page] & USED)) {
		lock_drop();   /* not a live block start of ours (double or interior free): ours by address, so never hand it to the process allocator */
		return true;
	}
	len = LEN(c->hd[page]);
	const unsigned freed = len;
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
	void *release_base = NULL;
	uint64_t release_cookie = 0;
	/* A completely free chunk goes back to the backend only while the other chunks hold at least half a chunk of free space (so a heap that is
	 * mostly full does not map and unmap a chunk around every burst), and never the last chunk. */
	if (c->free_pages == PAGES && live_chunks > 1 && free_total - PAGES >= PAGES / 2) {
		release_base = (void *)atomic_load_explicit(&c->base, memory_order_relaxed);
		release_cookie = c->cookie;
		atomic_store_explicit(&c->base, 0, memory_order_release);
		c->state = SLOT_BUSY;
		free_total -= PAGES;
		live_chunks--;
	}
	lock_drop();
	const uint64_t bytes = (uint64_t)freed * PS5WL_BIGHEAP_PAGE;
	atomic_fetch_sub_explicit(&st_live, bytes, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_free, 1, memory_order_relaxed);
	if (release_base) {
		backend->unmap(release_base, PS5WL_BIGHEAP_CHUNK, release_cookie);
		atomic_fetch_add_explicit(&st_unmap, 1, memory_order_relaxed);
		atomic_fetch_sub_explicit(&st_mapped, PS5WL_BIGHEAP_CHUNK, memory_order_relaxed);
		lock_take();
		c->state = SLOT_EMPTY;
		lock_drop();
	}
	return true;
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
}
