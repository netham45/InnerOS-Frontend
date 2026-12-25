/* Small-object heap: see ps5wl_slab.h. */
#include "ps5wl_slab.h"

#include <sched.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>


#define HDR ((size_t)64)
#define NSHARD 32u
#define SHARD_BITS 5u
#define NSMALL 24u                    /* 16 B .. 2 KiB, 16 KiB spans */
#define NLARGE 20u                    /* 2.5 KiB .. 64 KiB (65535), 256 KiB spans (the size histogram of ACO / NIR / RADV compiles: 98% of the allocations are up to 2 KiB, 1.9% up to 64 KiB) */
#define NCLASS (NSMALL + NLARGE)
#define LARGE_ORDER 4u                /* a large span is 16 pages of 16 KiB = 256 KiB, aligned to its size */
#define LARGE_SHARDS 4u               /* large classes spread over 4 shards, not 32: an idle partly filled 256 KiB span per shard per class is the memory cost */
#define REG_BITS PS5WL_SLAB_REG_BITS
#define REG_SIZE (1u << REG_BITS)
#define REG_MAX_SPANS (REG_SIZE / 2)   /* half full at most: probes stay short */
#define SPAN_MAGIC 0x5350414eu

struct span {
	uint32_t magic;
	uint16_t shard;
	uint8_t cls, in_partial, order, kind;   /* order: the span is 16 KiB << order, aligned to that; kind: its slab (slabs[]) */
	uint32_t capacity, live, bump, objsize;
	void *free_head;
	struct span *prev, *next;   /* the shard's list of spans of this class that have a free slot */
};
_Static_assert(sizeof(struct span) <= HDR, "span header");
_Static_assert(PS5WL_SLAB_SPAN == 16384 && (PS5WL_SLAB_SPAN & (PS5WL_SLAB_SPAN - 1)) == 0, "span size");

struct shard {
	atomic_uint lock;
	uint64_t alloc_n, free_n;
	struct span *partial[NCLASS];
} __attribute__((aligned(128)));

static const uint32_t class_size[NCLASS] = {
	16, 32, 48, 64, 80, 96, 112, 128,
	160, 192, 224, 256, 320, 384, 448, 512,
	640, 768, 896, 1024, 1280, 1536, 1792, 2048,
	2560, 3072, 3584, 4096, 5120, 6144, 7168, 8192,
	10240, 12288, 14336, 16384, 20480, 24576, 28672, 32768,
	40960, 49152, 57344, 65536,
};
_Static_assert(sizeof(class_size) / sizeof(class_size[0]) == NCLASS, "class table");

/* Empty spans are kept, not handed back: giving a span back and taking a new one costs the span source's lock and, when a page heap unit goes, a VM call, and the
 * next compile phase faults every page of it in again.  A compile of one pipeline creates and empties ~500 spans; on kvmhost's model the large classes' 256 KiB spans alone were
 * 44 mmap + 44 munmap and 3,000 minor faults per pipeline (9x glibc's own 350).  The pool keeps up to 32 MiB of 16 KiB spans and 64 MiB of 256 KiB spans, counted in the cap. */
#define POOL_MAX_SMALL 2048u
#define POOL_MAX_LARGE 256u
/* The device slab's empty spans hold guest pages, which Linux wants back: 4 MiB of each size. */
#define POOL_MAX_DEVICE_SMALL 256u
#define POOL_MAX_DEVICE_LARGE 16u

/* The process heap's slab and the Venus devices' slab: shards, spans and caps of their own over one registry, so a pointer of either is found, sized and freed alike. */
enum { SLAB_HEAP, SLAB_DEVICE, NSLAB };
struct slab {
	struct shard shards[NSHARD];
	atomic_bool enabled, claimed;
	atomic_ullong max_span_bytes, span_bytes, large_bytes;
	const struct ps5wl_slab_spans *span_source;   /* set before `enabled` */
	atomic_uint pool_lock;
	struct span *pool_head[2];
	unsigned pool_n[2];
	atomic_ullong span_reused_n, span_new_n, span_released_n, span_peak, double_frees, fallback_cap, fallback_span, registry_full_n, steal_n;
};
static struct slab slabs[NSLAB];
static atomic_bool any_enabled;   /* the registry may hold spans */

static inline void relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#endif
}

/* A short spin, then give the CPU away: a holder that was descheduled (the console shares its cores with the guest's vCPUs) must not be spun on. */
static inline void lock(atomic_uint *l)
{
	unsigned spins = 0;
	while (atomic_exchange_explicit(l, 1, memory_order_acquire)) {
		while (atomic_load_explicit(l, memory_order_relaxed)) {
			if (++spins >= 256) {
				sched_yield();
				spins = 0;
			} else {
				relax();
			}
		}
	}
}

static inline void unlock(atomic_uint *l) { atomic_store_explicit(l, 0, memory_order_release); }

/* Size classes: 16-byte steps to 128, then four classes per power of two. */
static inline unsigned class_of(size_t size)
{
	if (size <= 128)
		return size ? (unsigned)((size - 1) >> 4) : 0;
	const size_t m = size - 1;
	const unsigned msb = 63u - (unsigned)__builtin_clzl(m);   /* 7 for sizes 129..256 */
	/* four classes per power of two all the way up: 8 + 4 * (msb - 7) + quarter; the table's large part is that series from 2560 on */
	return 8u + 4u * (msb - 7u) + (unsigned)((m >> (msb - 2u)) & 3u);
}

static inline unsigned shard_of(void)
{
	uint64_t t = (uint64_t)(uintptr_t)pthread_self();
	t ^= t >> 17;
	t *= UINT64_C(0x9E3779B97F4A7C15);
	return (unsigned)(t >> (64 - SHARD_BITS));
}

/* The registry of spans: open addressing over the span's 16 KiB page, entries are written under reg_lock and read without one.  A reader retries when
 * reg_seq moved (a removal shifts entries, so a read that overlaps one could miss a live span). */
static _Atomic uintptr_t reg[REG_SIZE];
static atomic_uint reg_seq, reg_lock;
static unsigned reg_count;

/* An entry is a 16 KiB page of a span with the span's order in the low bits: a span of 16 KiB << order registers every one of its pages, so a pointer anywhere in a
 * large span finds it from the page it lies in (the span's base is that page rounded down to the span size). */
#define REG_ORDER_MASK ((uintptr_t)(PS5WL_SLAB_SPAN - 1))
static inline uintptr_t reg_page(uintptr_t e) { return e & ~REG_ORDER_MASK; }
static inline unsigned reg_hash(uintptr_t base) { return ((uint32_t)(base >> 14) * 2654435761u) >> (32u - REG_BITS); }

#ifdef PS5WL_SLAB_TEST
void ps5wl_slab_test_probe(uintptr_t entry);
#endif

/* The entry of the page `base` (page address | order), or 0. */
static uintptr_t reg_find(uintptr_t base)
{
	for (;;) {
		const unsigned s = atomic_load_explicit(&reg_seq, memory_order_acquire);
		if (s & 1u) {
			relax();
			continue;
		}
		uintptr_t found = 0;
		unsigned i = reg_hash(base);
		for (unsigned n = 0; n < REG_SIZE; n++) {
			const uintptr_t e = atomic_load_explicit(&reg[i], memory_order_relaxed);
#ifdef PS5WL_SLAB_TEST
			ps5wl_slab_test_probe(e);   /* a reader that stalls between two probes: the window a removal's shifting has to be harmless in */
#endif
			if (!e)
				break;
			if (reg_page(e) == base) {
				found = e;
				break;
			}
			i = (i + 1) & (REG_SIZE - 1);
		}
		atomic_thread_fence(memory_order_acquire);
		if (atomic_load_explicit(&reg_seq, memory_order_relaxed) == s)
			return found;
	}
}

static inline void reg_begin(void)
{
	lock(&reg_lock);
	atomic_store_explicit(&reg_seq, atomic_load_explicit(&reg_seq, memory_order_relaxed) + 1u, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);
}

static inline void reg_end(void)
{
	atomic_store_explicit(&reg_seq, atomic_load_explicit(&reg_seq, memory_order_relaxed) + 1u, memory_order_release);
	unlock(&reg_lock);
}

/* Register every page of the span at `base` (16 KiB << order), all or none. */
static bool reg_insert_span(uintptr_t base, unsigned order)
{
	const unsigned pages = 1u << order;
	reg_begin();
	bool ok = reg_count + pages <= REG_MAX_SPANS;
	if (ok) {
		for (unsigned k = 0; k < pages; k++) {
			const uintptr_t page = base + (uintptr_t)k * PS5WL_SLAB_SPAN;
			unsigned i = reg_hash(page);
			while (atomic_load_explicit(&reg[i], memory_order_relaxed))
				i = (i + 1) & (REG_SIZE - 1);
			atomic_store_explicit(&reg[i], page | order, memory_order_relaxed);
			reg_count++;
		}
	}
	reg_end();
	return ok;
}

static void reg_remove_page(uintptr_t base)
{
	reg_begin();
	unsigned i = reg_hash(base);
	for (unsigned n = 0; n < REG_SIZE; n++) {
		const uintptr_t e = atomic_load_explicit(&reg[i], memory_order_relaxed);
		if (!e || reg_page(e) == base)
			break;
		i = (i + 1) & (REG_SIZE - 1);
	}
	if (reg_page(atomic_load_explicit(&reg[i], memory_order_relaxed)) == base) {
		/* backward-shift deletion: no tombstones, so a probe for an absent key always ends at an empty slot */
		unsigned j = i;
		for (;;) {
			j = (j + 1) & (REG_SIZE - 1);
			const uintptr_t e = atomic_load_explicit(&reg[j], memory_order_relaxed);
			if (!e)
				break;
			const unsigned k = reg_hash(reg_page(e));
			if (i <= j ? (i < k && k <= j) : (i < k || k <= j))
				continue;   /* its home is between the hole and here: it stays */
			atomic_store_explicit(&reg[i], e, memory_order_relaxed);
			i = j;
		}
		atomic_store_explicit(&reg[i], 0, memory_order_relaxed);
		reg_count--;
	}
	reg_end();
}

static void partial_push(struct shard *sh, struct span *sp)
{
	struct span *head = sh->partial[sp->cls];
	sp->prev = NULL;
	sp->next = head;
	if (head)
		head->prev = sp;
	sh->partial[sp->cls] = sp;
	sp->in_partial = 1;
}

static void partial_unlink(struct shard *sh, struct span *sp)
{
	if (sp->prev)
		sp->prev->next = sp->next;
	else
		sh->partial[sp->cls] = sp->next;
	if (sp->next)
		sp->next->prev = sp->prev;
	sp->prev = sp->next = NULL;
	sp->in_partial = 0;
}

static inline unsigned cls_order(unsigned cls) { return cls >= NSMALL ? LARGE_ORDER : 0u; }

static void span_init(const struct slab *s, struct span *sp, unsigned shard, unsigned cls, unsigned order, unsigned long long bytes)
{
	memset(sp, 0, HDR);
	sp->magic = SPAN_MAGIC;
	sp->kind = (uint8_t)(s - slabs);
	sp->shard = (uint16_t)shard;
	sp->cls = (uint8_t)cls;
	sp->order = (uint8_t)order;
	sp->objsize = class_size[cls];
	sp->capacity = (uint32_t)((bytes - HDR) / sp->objsize);
}

/* A span that is in no list and not registered goes back to its source. */
static void span_give_back(struct slab *s, struct span *sp, unsigned order)
{
	const unsigned long long bytes = (unsigned long long)PS5WL_SLAB_SPAN << order;
	s->span_source->free(sp);
	atomic_fetch_sub_explicit(&s->span_bytes, bytes, memory_order_relaxed);
	if (order)
		atomic_fetch_sub_explicit(&s->large_bytes, bytes, memory_order_relaxed);
}

static struct span *span_new(struct slab *s, unsigned shard, unsigned cls)
{
	const unsigned order = cls_order(cls);
	const unsigned long long bytes = (unsigned long long)PS5WL_SLAB_SPAN << order;
	{   /* a pooled span: already counted in the cap, already in memory, no VM call */
		const unsigned pi = order ? 1u : 0u;
		struct span *sp;
		lock(&s->pool_lock);
		sp = s->pool_head[pi];
		if (sp) {
			s->pool_head[pi] = sp->next;
			s->pool_n[pi]--;
		}
		unlock(&s->pool_lock);
		if (sp) {
			span_init(s, sp, shard, cls, order, bytes);
			if (reg_insert_span((uintptr_t)sp, order)) {
				atomic_fetch_add_explicit(&s->span_reused_n, 1, memory_order_relaxed);
				return sp;
			}
			span_give_back(s, sp, order);   /* the registry is full: this span is gone, its bytes are not held any more */
			atomic_fetch_add_explicit(&s->registry_full_n, 1, memory_order_relaxed);
			return NULL;
		}
	}
	const unsigned long long cap = atomic_load_explicit(&s->max_span_bytes, memory_order_relaxed);
	const unsigned long long held = atomic_fetch_add_explicit(&s->span_bytes, bytes, memory_order_relaxed) + bytes;
	/* The large spans may hold three quarters of the cap at most: a few classes of 256 KiB spans must not crowd the 16 KiB spans every small block needs.  (A quarter, 96 MiB at the
	 * old 384 MiB cap, was full before the pf95b Fossilize replay started and every 2.5-56 KiB block of its 12 compile rings went to the SDK allocator's mutex; half of 768 MiB was
	 * full 100 s into the pf222 replay of Half-Life 2's shader database: 630,000 blocks through that mutex, single waits of 2.6 s, 7 s and 17 s, the renderer lock held through them.) */
	const unsigned long long big = order ? atomic_fetch_add_explicit(&s->large_bytes, bytes, memory_order_relaxed) + bytes : 0;
	if (held > cap || (order && big > cap / 4 * 3)) {
		atomic_fetch_sub_explicit(&s->span_bytes, bytes, memory_order_relaxed);
		if (order)
			atomic_fetch_sub_explicit(&s->large_bytes, bytes, memory_order_relaxed);
		atomic_fetch_add_explicit(&s->fallback_cap, 1, memory_order_relaxed);
		return NULL;
	}
	struct span *sp = s->span_source->alloc((size_t)bytes);
	if (!sp || ((uintptr_t)sp & (bytes - 1))) {
		if (sp)
			s->span_source->free(sp);
		atomic_fetch_sub_explicit(&s->span_bytes, bytes, memory_order_relaxed);
		if (order)
			atomic_fetch_sub_explicit(&s->large_bytes, bytes, memory_order_relaxed);
		atomic_fetch_add_explicit(&s->fallback_span, 1, memory_order_relaxed);
		return NULL;
	}
	span_init(s, sp, shard, cls, order, bytes);
	if (!reg_insert_span((uintptr_t)sp, order)) {
		span_give_back(s, sp, order);
		atomic_fetch_add_explicit(&s->registry_full_n, 1, memory_order_relaxed);
		return NULL;
	}
	atomic_fetch_add_explicit(&s->span_new_n, 1, memory_order_relaxed);
	unsigned long long peak = atomic_load_explicit(&s->span_peak, memory_order_relaxed);
	while (held / PS5WL_SLAB_SPAN > peak &&
	       !atomic_compare_exchange_weak_explicit(&s->span_peak, &peak, held / PS5WL_SLAB_SPAN, memory_order_relaxed, memory_order_relaxed))
		;
	return sp;
}

/* An empty span that is in no list any more: it leaves the registry and waits in the pool, or goes back (`keep` false, or the pool is full). */
static void span_release(struct slab *s, struct span *sp, bool keep)
{
	const unsigned order = sp->order, pi = order ? 1u : 0u;
	for (unsigned k = 0; k < (1u << order); k++)
		reg_remove_page((uintptr_t)sp + (uintptr_t)k * PS5WL_SLAB_SPAN);
	sp->magic = 0;
	atomic_fetch_add_explicit(&s->span_released_n, 1, memory_order_relaxed);
	if (keep) {
		const unsigned most = s == &slabs[SLAB_DEVICE] ? (order ? POOL_MAX_DEVICE_LARGE : POOL_MAX_DEVICE_SMALL) : (order ? POOL_MAX_LARGE : POOL_MAX_SMALL);
		lock(&s->pool_lock);
		keep = s->pool_n[pi] < most;
		if (keep) {
			sp->next = s->pool_head[pi];
			s->pool_head[pi] = sp;
			s->pool_n[pi]++;
		}
		unlock(&s->pool_lock);
	}
	if (!keep)
		span_give_back(s, sp, order);
}

static bool slab_init(struct slab *s, uint64_t max_bytes, const struct ps5wl_slab_spans *spans)
{
	if (!max_bytes || !spans || !spans->alloc || !spans->free)
		return false;
	bool expected = false;
	if (atomic_compare_exchange_strong(&s->claimed, &expected, true)) {
		s->span_source = spans;
		atomic_store_explicit(&s->max_span_bytes, max_bytes, memory_order_relaxed);
		atomic_store_explicit(&any_enabled, true, memory_order_release);   /* first: a block may be freed as soon as there is one */
		atomic_store_explicit(&s->enabled, true, memory_order_release);
	}
	return true;
}

bool ps5wl_slab_init(uint64_t max_bytes, const struct ps5wl_slab_spans *spans) { return slab_init(&slabs[SLAB_HEAP], max_bytes, spans); }
bool ps5wl_slab_device_init(uint64_t max_bytes, const struct ps5wl_slab_spans *spans) { return slab_init(&slabs[SLAB_DEVICE], max_bytes, spans); }

/* One block of `sp`, a span of `sh` listed in its partial[]; the shard's lock is held. */
static inline void *span_take(struct shard *sh, struct span *sp)
{
	void *obj;
	if (sp->free_head) {
		obj = sp->free_head;
		sp->free_head = *(void **)obj;
	} else {
		obj = (char *)sp + HDR + (size_t)sp->bump++ * sp->objsize;
	}
	if (++sp->live == sp->capacity)
		partial_unlink(sh, sp);
	sh->alloc_n++;
	return obj;
}

/* No span of the class may be made (the byte cap, the span source refused): a free slot in another shard's span of the class is as good as one in our own.  The shard that
 * owns the span serves the block and takes the free of it, so a block taken here is freed like any other.  Without this a (class, shard) that holds no span would be refused
 * block by block while other shards' spans of the class have room. */
static void *span_steal(struct slab *s, unsigned si, unsigned cls)
{
	const unsigned n = cls >= NSMALL ? LARGE_SHARDS : NSHARD;
	for (unsigned k = 1; k < n; k++) {
		struct shard *sh = &s->shards[(si + k) % n];
		lock(&sh->lock);
		struct span *sp = sh->partial[cls];
		if (sp) {
			void *obj = span_take(sh, sp);
			unlock(&sh->lock);
			atomic_fetch_add_explicit(&s->steal_n, 1, memory_order_relaxed);
			return obj;
		}
		unlock(&sh->lock);
	}
	return NULL;
}

static void *slab_alloc(struct slab *s, size_t size)
{
	if (size > PS5WL_SLAB_MAX || !atomic_load_explicit(&s->enabled, memory_order_acquire))
		return NULL;
	const unsigned cls = class_of(size);
	const unsigned si = cls >= NSMALL ? shard_of() / (NSHARD / LARGE_SHARDS) : shard_of();   /* large classes: shards 0..3 only */
	struct shard *sh = &s->shards[si];
	for (;;) {
		lock(&sh->lock);
		struct span *sp = sh->partial[cls];
		if (sp) {
			void *obj = span_take(sh, sp);
			unlock(&sh->lock);
			return obj;
		}
		unlock(&sh->lock);
		sp = span_new(s, si, cls);   /* the one span source call, outside the shard's lock */
		if (!sp)
			return span_steal(s, si, cls);
		lock(&sh->lock);
		partial_push(sh, sp);
		unlock(&sh->lock);
	}
}

void *ps5wl_slab_alloc(size_t size) { return slab_alloc(&slabs[SLAB_HEAP], size); }
void *ps5wl_slab_device_alloc(size_t size) { return slab_alloc(&slabs[SLAB_DEVICE], size); }

static struct span *span_of(const void *ptr)
{
	if (!atomic_load_explicit(&any_enabled, memory_order_acquire) || !ptr)
		return NULL;
	const uintptr_t page = (uintptr_t)ptr & ~(uintptr_t)(PS5WL_SLAB_SPAN - 1);
	const uintptr_t e = reg_find(page);
	if (!e)
		return NULL;
	const unsigned order = (unsigned)(e & REG_ORDER_MASK);   /* the span is 16 KiB << order, aligned to that */
	return (struct span *)(page & ~(((uintptr_t)PS5WL_SLAB_SPAN << order) - 1));
}

/* The start of the block `ptr` lies in: an aligned request returns an address inside its block (see ps5wl_slab_alloc_aligned), every other pointer is the block's start. */
static inline char *block_start(const struct span *sp, const void *ptr)
{
	const uintptr_t base = (uintptr_t)sp + HDR;
	const uintptr_t off = (uintptr_t)ptr - base;
	return (char *)(base + off - off % sp->objsize);
}

size_t ps5wl_slab_usable(const void *ptr)
{
	const struct span *sp = span_of(ptr);
	return sp ? sp->objsize - (size_t)((const char *)ptr - block_start(sp, ptr)) : 0;
}

/* A block of `size` bytes at an address that is a multiple of `alignment` (a power of two up to 4 KiB): a block of size + alignment, the address rounded up inside it.  free,
 * realloc and usable_size find the block from the span's geometry, so the interior address frees like any other.  NULL when the request does not fit the classes (the caller
 * asks the page heaps). */
void *ps5wl_slab_alloc_aligned(size_t size, size_t alignment)
{
	if (alignment <= PS5WL_SLAB_ALIGN)
		return ps5wl_slab_alloc(size);
	if (alignment > PS5WL_SLAB_ALIGN_MAX || (alignment & (alignment - 1)) || size > PS5WL_SLAB_MAX - alignment)
		return NULL;
	char *p = ps5wl_slab_alloc(size + alignment);
	return p ? (void *)(((uintptr_t)p + alignment - 1) & ~(uintptr_t)(alignment - 1)) : NULL;
}

bool ps5wl_slab_free(void *ptr)
{
	struct span *sp = span_of(ptr);
	if (sp)
		ptr = block_start(sp, ptr);
	if (!sp)
		return false;
	struct slab *s = &slabs[sp->kind];
	struct shard *sh = &s->shards[sp->shard];
	bool release = false;
	lock(&sh->lock);
	if (!sp->live) {   /* nothing of this span is allocated: a second free of the same block */
		unlock(&sh->lock);
		atomic_fetch_add_explicit(&s->double_frees, 1, memory_order_relaxed);
		return true;
	}
	const bool was_full = sp->live == sp->capacity;
	*(void **)ptr = sp->free_head;
	sp->free_head = ptr;
	sp->live--;
	sh->free_n++;
	if (was_full) {
		partial_push(sh, sp);
	} else if (!sp->live && (sp->prev || sp->next)) {   /* empty, and the shard has another span of the class with room: give this one back */
		partial_unlink(sh, sp);
		release = true;
	}
	unlock(&sh->lock);
	if (release)
		span_release(s, sp, true);
	return true;
}

/* Every empty span of the slab goes back to its source: the one a shard keeps per class, and the pool's. */
static void slab_trim(struct slab *s)
{
	for (unsigned i = 0; i < NSHARD; i++)
		for (unsigned cls = 0; cls < NCLASS; cls++) {
			struct shard *sh = &s->shards[i];
			struct span *empty = NULL;
			lock(&sh->lock);
			for (struct span *sp = sh->partial[cls], *next; sp; sp = next) {
				next = sp->next;
				if (!sp->live) {
					partial_unlink(sh, sp);
					sp->next = empty;
					empty = sp;
				}
			}
			unlock(&sh->lock);
			while (empty) {
				struct span *sp = empty;
				empty = sp->next;
				span_release(s, sp, false);
			}
		}
	for (unsigned pi = 0; pi < 2; pi++) {
		lock(&s->pool_lock);
		struct span *sp = s->pool_head[pi];
		s->pool_head[pi] = NULL;
		s->pool_n[pi] = 0;
		unlock(&s->pool_lock);
		while (sp) {
			struct span *next = sp->next;
			span_give_back(s, sp, pi ? LARGE_ORDER : 0u);
			sp = next;
		}
	}
}

bool ps5wl_slab_device_idle(void)
{
	static uint64_t seen_allocs, live_peak;   /* the one caller's thread */
	struct slab *s = &slabs[SLAB_DEVICE];
	uint64_t allocs = 0, frees = 0;
	for (unsigned i = 0; i < NSHARD; i++) {
		lock(&s->shards[i].lock);
		allocs += s->shards[i].alloc_n;
		frees += s->shards[i].free_n;
		unlock(&s->shards[i].lock);
	}
	const uint64_t live = allocs - frees;
	const bool quiet = allocs == seen_allocs, ended = live < live_peak / 2;
	seen_allocs = allocs;
	if (live > live_peak || quiet || ended)
		live_peak = live;
	if (!quiet && !ended)
		return false;
	slab_trim(s);
	return true;
}

static void slab_stats(struct slab *s, struct ps5wl_slab_stats *out)
{
	memset(out, 0, sizeof(*out));
	for (unsigned i = 0; i < NSHARD; i++) {
		lock(&s->shards[i].lock);
		out->alloc_n += s->shards[i].alloc_n;
		out->free_n += s->shards[i].free_n;
		unlock(&s->shards[i].lock);
	}
	out->span_reused = atomic_load(&s->span_reused_n);
	lock(&s->pool_lock);
	out->pool_spans = s->pool_n[0] + (uint64_t)s->pool_n[1] * (1u << LARGE_ORDER);   /* in 16 KiB units */
	unlock(&s->pool_lock);
	out->span_new = atomic_load(&s->span_new_n);
	out->span_released = atomic_load(&s->span_released_n);
	out->span_live = atomic_load(&s->span_bytes) / PS5WL_SLAB_SPAN;
	out->span_peak = atomic_load(&s->span_peak);
	out->max_bytes = atomic_load(&s->max_span_bytes);
	out->double_frees = atomic_load(&s->double_frees);
	out->fallback_cap = atomic_load(&s->fallback_cap);
	out->steal = atomic_load(&s->steal_n);
	out->large_bytes = atomic_load(&s->large_bytes);
	out->fallback_span = atomic_load(&s->fallback_span);
	out->registry_full = atomic_load(&s->registry_full_n);
}

void ps5wl_slab_stats(struct ps5wl_slab_stats *out) { slab_stats(&slabs[SLAB_HEAP], out); }
void ps5wl_slab_device_stats(struct ps5wl_slab_stats *out) { slab_stats(&slabs[SLAB_DEVICE], out); }

#ifdef PS5WL_SLAB_TEST
/* host tests drive the registry directly with made-up span addresses */
bool ps5wl_slab_test_reg_insert(uintptr_t base) { return reg_insert_span(base, 0); }
void ps5wl_slab_test_reg_remove(uintptr_t base) { reg_remove_page(base); }
bool ps5wl_slab_test_reg_find(uintptr_t base) { return reg_find(base) != 0; }
#endif
