/* Small-object heap: see ps5wl_slab.h. */
#include "ps5wl_slab.h"

#include <sched.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

void *__real_memalign(size_t alignment, size_t size);
void __real_free(void *ptr);

#define HDR ((size_t)64)
#define NSHARD 32u
#define SHARD_BITS 5u
#define NCLASS 24u
#define REG_BITS PS5WL_SLAB_REG_BITS
#define REG_SIZE (1u << REG_BITS)
#define REG_MAX_SPANS (REG_SIZE / 2)   /* half full at most: probes stay short */
#define SPAN_MAGIC 0x5350414eu

struct span {
	uint32_t magic;
	uint16_t shard;
	uint8_t cls, in_partial;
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

static struct shard shards[NSHARD];

static const uint16_t class_size[NCLASS] = {
	16, 32, 48, 64, 80, 96, 112, 128,
	160, 192, 224, 256, 320, 384, 448, 512,
	640, 768, 896, 1024, 1280, 1536, 1792, 2048,
};

static atomic_bool enabled;
static atomic_ullong max_span_bytes, span_bytes;
static atomic_ullong span_new_n, span_released_n, span_peak, double_frees, fallback_cap, fallback_sdk, registry_full_n;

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

static inline unsigned reg_hash(uintptr_t base) { return ((uint32_t)(base >> 14) * 2654435761u) >> (32u - REG_BITS); }

#ifdef PS5WL_SLAB_TEST
void ps5wl_slab_test_probe(uintptr_t entry);
#endif

static bool reg_find(uintptr_t base)
{
	for (;;) {
		const unsigned s = atomic_load_explicit(&reg_seq, memory_order_acquire);
		if (s & 1u) {
			relax();
			continue;
		}
		bool found = false;
		unsigned i = reg_hash(base);
		for (unsigned n = 0; n < REG_SIZE; n++) {
			const uintptr_t e = atomic_load_explicit(&reg[i], memory_order_relaxed);
#ifdef PS5WL_SLAB_TEST
			ps5wl_slab_test_probe(e);   /* a reader that stalls between two probes: the window a removal's shifting has to be harmless in */
#endif
			if (!e)
				break;
			if (e == base) {
				found = true;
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

static bool reg_insert(uintptr_t base)
{
	reg_begin();
	bool ok = reg_count < REG_MAX_SPANS;
	if (ok) {
		unsigned i = reg_hash(base);
		while (atomic_load_explicit(&reg[i], memory_order_relaxed))
			i = (i + 1) & (REG_SIZE - 1);
		atomic_store_explicit(&reg[i], base, memory_order_relaxed);
		reg_count++;
	}
	reg_end();
	return ok;
}

static void reg_remove(uintptr_t base)
{
	reg_begin();
	unsigned i = reg_hash(base);
	for (unsigned n = 0; n < REG_SIZE; n++) {
		const uintptr_t e = atomic_load_explicit(&reg[i], memory_order_relaxed);
		if (!e || e == base)
			break;
		i = (i + 1) & (REG_SIZE - 1);
	}
	if (atomic_load_explicit(&reg[i], memory_order_relaxed) == base) {
		/* backward-shift deletion: no tombstones, so a probe for an absent key always ends at an empty slot */
		unsigned j = i;
		for (;;) {
			j = (j + 1) & (REG_SIZE - 1);
			const uintptr_t e = atomic_load_explicit(&reg[j], memory_order_relaxed);
			if (!e)
				break;
			const unsigned k = reg_hash(e);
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

static struct span *span_new(unsigned shard, unsigned cls)
{
	const unsigned long long cap = atomic_load_explicit(&max_span_bytes, memory_order_relaxed);
	const unsigned long long held = atomic_fetch_add_explicit(&span_bytes, PS5WL_SLAB_SPAN, memory_order_relaxed) + PS5WL_SLAB_SPAN;
	if (held > cap) {
		atomic_fetch_sub_explicit(&span_bytes, PS5WL_SLAB_SPAN, memory_order_relaxed);
		atomic_fetch_add_explicit(&fallback_cap, 1, memory_order_relaxed);
		return NULL;
	}
	struct span *sp = __real_memalign(PS5WL_SLAB_SPAN, PS5WL_SLAB_SPAN);
	if (!sp || ((uintptr_t)sp & (PS5WL_SLAB_SPAN - 1))) {
		if (sp)
			__real_free(sp);
		atomic_fetch_sub_explicit(&span_bytes, PS5WL_SLAB_SPAN, memory_order_relaxed);
		atomic_fetch_add_explicit(&fallback_sdk, 1, memory_order_relaxed);
		return NULL;
	}
	memset(sp, 0, HDR);
	sp->magic = SPAN_MAGIC;
	sp->shard = (uint16_t)shard;
	sp->cls = (uint8_t)cls;
	sp->objsize = class_size[cls];
	sp->capacity = (uint32_t)((PS5WL_SLAB_SPAN - HDR) / sp->objsize);
	if (!reg_insert((uintptr_t)sp)) {
		__real_free(sp);
		atomic_fetch_sub_explicit(&span_bytes, PS5WL_SLAB_SPAN, memory_order_relaxed);
		atomic_fetch_add_explicit(&registry_full_n, 1, memory_order_relaxed);
		return NULL;
	}
	atomic_fetch_add_explicit(&span_new_n, 1, memory_order_relaxed);
	unsigned long long peak = atomic_load_explicit(&span_peak, memory_order_relaxed);
	while (held / PS5WL_SLAB_SPAN > peak &&
	       !atomic_compare_exchange_weak_explicit(&span_peak, &peak, held / PS5WL_SLAB_SPAN, memory_order_relaxed, memory_order_relaxed))
		;
	return sp;
}

static void span_release(struct span *sp)
{
	reg_remove((uintptr_t)sp);
	sp->magic = 0;
	__real_free(sp);
	atomic_fetch_sub_explicit(&span_bytes, PS5WL_SLAB_SPAN, memory_order_relaxed);
	atomic_fetch_add_explicit(&span_released_n, 1, memory_order_relaxed);
}

bool ps5wl_slab_init(uint64_t max_bytes)
{
	if (!max_bytes)
		return false;
	bool expected = false;
	if (atomic_compare_exchange_strong(&enabled, &expected, true))
		atomic_store_explicit(&max_span_bytes, max_bytes, memory_order_relaxed);
	return true;
}

void *ps5wl_slab_alloc(size_t size)
{
	if (size > PS5WL_SLAB_MAX || !atomic_load_explicit(&enabled, memory_order_relaxed))
		return NULL;
	const unsigned cls = class_of(size);
	const unsigned si = shard_of();
	struct shard *sh = &shards[si];
	for (;;) {
		lock(&sh->lock);
		struct span *sp = sh->partial[cls];
		if (sp) {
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
			unlock(&sh->lock);
			return obj;
		}
		unlock(&sh->lock);
		sp = span_new(si, cls);   /* the one SDK call, outside the shard's lock */
		if (!sp)
			return NULL;
		lock(&sh->lock);
		partial_push(sh, sp);
		unlock(&sh->lock);
	}
}

static struct span *span_of(const void *ptr)
{
	if (!atomic_load_explicit(&enabled, memory_order_relaxed) || !ptr)
		return NULL;
	const uintptr_t base = (uintptr_t)ptr & ~(uintptr_t)(PS5WL_SLAB_SPAN - 1);
	return reg_find(base) ? (struct span *)base : NULL;
}

size_t ps5wl_slab_usable(const void *ptr)
{
	const struct span *sp = span_of(ptr);
	return sp ? sp->objsize : 0;
}

bool ps5wl_slab_free(void *ptr)
{
	struct span *sp = span_of(ptr);
	if (!sp)
		return false;
	struct shard *sh = &shards[sp->shard];
	bool release = false;
	lock(&sh->lock);
	if (!sp->live) {   /* nothing of this span is allocated: a second free of the same block */
		unlock(&sh->lock);
		atomic_fetch_add_explicit(&double_frees, 1, memory_order_relaxed);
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
		span_release(sp);
	return true;
}

void ps5wl_slab_stats(struct ps5wl_slab_stats *out)
{
	memset(out, 0, sizeof(*out));
	for (unsigned i = 0; i < NSHARD; i++) {
		lock(&shards[i].lock);
		out->alloc_n += shards[i].alloc_n;
		out->free_n += shards[i].free_n;
		unlock(&shards[i].lock);
	}
	out->span_new = atomic_load(&span_new_n);
	out->span_released = atomic_load(&span_released_n);
	out->span_live = atomic_load(&span_bytes) / PS5WL_SLAB_SPAN;
	out->span_peak = atomic_load(&span_peak);
	out->max_bytes = atomic_load(&max_span_bytes);
	out->double_frees = atomic_load(&double_frees);
	out->fallback_cap = atomic_load(&fallback_cap);
	out->fallback_sdk = atomic_load(&fallback_sdk);
	out->registry_full = atomic_load(&registry_full_n);
}

#ifdef PS5WL_SLAB_TEST
/* host tests drive the registry directly with made-up span addresses */
bool ps5wl_slab_test_reg_insert(uintptr_t base) { return reg_insert(base); }
void ps5wl_slab_test_reg_remove(uintptr_t base) { reg_remove(base); }
bool ps5wl_slab_test_reg_find(uintptr_t base) { return reg_find(base); }
#endif
