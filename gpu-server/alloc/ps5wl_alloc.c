/* ps5wl process allocator layer; see ps5wl_alloc.h for the contract. */
#include "ps5wl_alloc.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include <mimalloc.h>

/* Where the arena goes. RADV's PS5 winsys (Mesa src/amd/vulkan/winsys/ps5) takes its 32-bit-address buffers from wherever the kernel places a
 * mapping that names no address -- the window [0x200000000, 0x300000000) (radv_ps5_platform.h RADV_PS5_WINDOW_BASE/BYTES) -- and maps its
 * device memory at fixed addresses in [0x4000000000, 0x8000000000) (RADV_PS5_REGION_BASE/BYTES). mimalloc reserves an arena over 1 GiB with no
 * address hint, so the kernel put it in the window: R55 (A4, 4 GiB arena) had heap pointers at 0x208xxxxxx, and wlroots' Vulkan renderer and the
 * Zink screen failed to create RADV devices. The arena is therefore reserved here, at an address hint below RADV's region and far above the
 * window, and refused (the layer stays off, everything on libc) if the kernel puts it anywhere that overlaps either range. */
#define ARENA_HINT ((uintptr_t)0x1000000000u)              /* 64 GiB */
#define RADV_WINDOW_LO ((uintptr_t)0x200000000u)
#define RADV_WINDOW_HI ((uintptr_t)0x300000000u)
#define RADV_REGION_LO ((uintptr_t)0x4000000000u)
#define RADV_REGION_HI ((uintptr_t)0x8000000000u)
#define ARENA_ALIGN ((uintptr_t)32 << 20)                  /* mimalloc's segment/arena block alignment */

/* Resolved by GNU ld --wrap to the libc allocator. */
extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t count, size_t size);
extern void *__real_realloc(void *ptr, size_t size);
extern void __real_free(void *ptr);
extern void *__real_memalign(size_t alignment, size_t size);
extern int __real_posix_memalign(void **out, size_t alignment, size_t size);
extern void *__real_aligned_alloc(size_t alignment, size_t size);
extern size_t __real_malloc_usable_size(void *ptr);

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

enum { ST_UNINIT = 0, ST_INITIALISING = 1, ST_READY = 2, ST_DISABLED = 3 };

static _Atomic int state;
static _Atomic size_t arena_request = (size_t)PS5WL_ALLOC_ARENA_MIB << 20;
/* Written once by the initialising thread before the release store of ST_READY. */
static uintptr_t arena_lo;
static size_t arena_len;

static bool overlaps(uintptr_t lo, size_t len, uintptr_t a, uintptr_t b) { return lo < b && a < lo + len; }

/* Address space for the arena: PROT_NONE, committed by mimalloc (mprotect) on first use, never in RADV's ranges. NULL if refused. */
static void *reserve_arena(size_t bytes) {
	/* the hint is ARENA_ALIGN-aligned: a kernel that honours it gives exactly one mapping */
	void *p = mmap((void *)ARENA_HINT, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED) return NULL;
	size_t span = bytes;
	uintptr_t raw = (uintptr_t)p;
	if (raw & (ARENA_ALIGN - 1)) {    /* placed elsewhere, unaligned: take room to align the start */
		munmap(p, bytes);
		span = bytes + ARENA_ALIGN;
		p = mmap((void *)ARENA_HINT, span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED) return NULL;
		raw = (uintptr_t)p;
	}
	if (overlaps(raw, span, RADV_WINDOW_LO, RADV_WINDOW_HI) || overlaps(raw, span, RADV_REGION_LO, RADV_REGION_HI)) {
		munmap(p, span);
		return NULL;
	}
	const uintptr_t lo = (raw + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1);
	if (lo > raw) munmap(p, lo - raw);
	if (raw + span > lo + bytes) munmap((void *)(lo + bytes), raw + span - (lo + bytes));
	return (void *)lo;
}

static _Atomic unsigned long n_fallback_size, n_fallback_exhausted, n_fallback_init, n_misrouted;

static inline bool in_arena(const void *p) {
	return (uintptr_t)p - arena_lo < arena_len;
}

static inline bool is_ready(void) {
	return LIKELY(atomic_load_explicit(&state, memory_order_acquire) == ST_READY);
}

/* Runs on exactly one thread (the CAS winner). Nothing here calls malloc;
 * anything libc or mimalloc allocates meanwhile is routed to the libc
 * allocator because state is not READY yet. */
static void init_arena(void) {
	/* Explicit values shadow any MIMALLOC_* environment settings. */
	mi_option_set(mi_option_purge_delay, -1);        /* never decommit/reset */
	mi_option_set(mi_option_arena_reserve, 0);       /* never reserve a second arena */
	mi_option_set_enabled(mi_option_limit_os_alloc, true); /* no OS memory for allocation */
	mi_option_set(mi_option_reserve_os_memory, 0);
	mi_option_set(mi_option_reserve_huge_os_pages, 0);
	mi_option_set_enabled(mi_option_allow_large_os_pages, false);
	mi_option_set(mi_option_use_numa_nodes, 1);
	mi_option_set_enabled(mi_option_show_errors, false);
	mi_option_set_enabled(mi_option_show_stats, false);
	mi_option_set_enabled(mi_option_verbose, false);
	mi_option_set_enabled(mi_option_destroy_on_exit, false);
	mi_process_init();

	mi_arena_id_t id = 0;
	size_t bytes = atomic_load_explicit(&arena_request, memory_order_relaxed);
	bytes = (bytes + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1);
	/* not committed: the arena is address space; slices are committed (mprotect) on first use */
	void *start = reserve_arena(bytes);
	if (!start) {
		atomic_store_explicit(&state, ST_DISABLED, memory_order_release);
		return;
	}
	if (!mi_manage_os_memory_ex(start, bytes, false, false, true, -1, false, &id)) {
		munmap(start, bytes);
		atomic_store_explicit(&state, ST_DISABLED, memory_order_release);
		return;
	}
	size_t area = 0;
	if (mi_arena_area(id, &area) != start || area != bytes) {
		atomic_store_explicit(&state, ST_DISABLED, memory_order_release);
		return;
	}
	arena_lo = (uintptr_t)start;
	arena_len = area;
	atomic_store_explicit(&state, ST_READY, memory_order_release);
}

/* True when the arena can be used for this call; first caller initialises. */
static bool ready_or_init(void) {
	int s = atomic_load_explicit(&state, memory_order_acquire);
	if (LIKELY(s == ST_READY)) return true;
	if (s == ST_UNINIT) {
		int expected = ST_UNINIT;
		if (atomic_compare_exchange_strong_explicit(&state, &expected, ST_INITIALISING,
		        memory_order_acq_rel, memory_order_acquire)) {
			init_arena();
			return atomic_load_explicit(&state, memory_order_acquire) == ST_READY;
		}
	}
	atomic_fetch_add_explicit(&n_fallback_init, 1, memory_order_relaxed);
	return false;
}

static inline void *checked(void *p) {
	if (UNLIKELY(!in_arena(p))) {
		/* Impossible with limit_os_alloc and no extra arena; never hand out a
		 * pointer that free() could not route back. */
		atomic_fetch_add_explicit(&n_misrouted, 1, memory_order_relaxed);
		mi_free(p);
		return NULL;
	}
	return p;
}

static inline bool alignment_served(size_t alignment) {
	return alignment <= PS5WL_ALLOC_MAX_ALIGN && alignment && (alignment & (alignment - 1)) == 0;
}

int ps5wl_alloc_configure(size_t arena_bytes) {
	if (!arena_bytes || atomic_load_explicit(&state, memory_order_acquire) != ST_UNINIT)
		return -1;
	atomic_store_explicit(&arena_request, arena_bytes, memory_order_relaxed);
	/* If initialisation began meanwhile it may have read the old size. */
	return atomic_load_explicit(&state, memory_order_acquire) == ST_UNINIT ? 0 : -1;
}

int ps5wl_alloc_owns(const void *p) {
	return is_ready() && in_arena(p);
}

void ps5wl_alloc_get_stats(struct ps5wl_alloc_stats *out) {
	out->state = atomic_load_explicit(&state, memory_order_acquire);
	out->arena_bytes = out->state == ST_READY ? arena_len : 0;
	out->arena_base = out->state == ST_READY ? arena_lo : 0;
	out->fallback_size = atomic_load_explicit(&n_fallback_size, memory_order_relaxed);
	out->fallback_exhausted = atomic_load_explicit(&n_fallback_exhausted, memory_order_relaxed);
	out->fallback_init = atomic_load_explicit(&n_fallback_init, memory_order_relaxed);
	out->misrouted = atomic_load_explicit(&n_misrouted, memory_order_relaxed);
}

/* mimalloc prints its statistics in pieces; whole lines are collected here and the memory ones handed out. */
struct mi_lines {
	void (*emit)(const char *line, void *arg);
	void *arg;
	char line[256];
	size_t used;
};

static void mi_line_done(struct mi_lines *m) {
	static const char *const keep[] = { "reserved", "committed", "touched", "segments", "arenas", "mmaps", "commits" };
	m->line[m->used] = '\0';
	m->used = 0;
	const char *s = m->line;
	while (*s == ' ')
		s++;
	const char *colon = strchr(s, ':');
	if (!colon)
		return;
	for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
		if ((size_t)(colon - s) != strlen(keep[i]) || strncmp(s, keep[i], (size_t)(colon - s)))
			continue;
		char out[256];   /* runs of blanks squeezed to one */
		size_t n = 0;
		for (const char *c = s; *c && n + 1 < sizeof(out); c++)
			if (*c != ' ' || (n && out[n - 1] != ' '))
				out[n++] = *c;
		out[n] = '\0';
		m->emit(out, m->arg);
		return;
	}
}

static void mi_line_out(const char *msg, void *arg) {
	struct mi_lines *m = arg;
	for (; *msg; msg++) {
		if (*msg == '\n')
			mi_line_done(m);
		else if (m->used + 1 < sizeof(m->line))
			m->line[m->used++] = *msg;
	}
}

void ps5wl_alloc_mi_stats(void (*emit)(const char *line, void *arg), void *arg) {
	if (!is_ready())
		return;
	struct mi_lines m = { .emit = emit, .arg = arg, .used = 0 };
	mi_stats_print_out(mi_line_out, &m);
	if (m.used)
		mi_line_done(&m);
}

void *ps5wl_malloc(size_t size) {
	if (LIKELY(size <= PS5WL_ALLOC_MAX_SERVED)) {
		if (ready_or_init()) {
			void *p = mi_malloc(size);
			if (LIKELY(p != NULL)) {
				p = checked(p);
				if (LIKELY(p != NULL)) return p;
			}
			atomic_fetch_add_explicit(&n_fallback_exhausted, 1, memory_order_relaxed);
		}
	} else {
		atomic_fetch_add_explicit(&n_fallback_size, 1, memory_order_relaxed);
	}
	return __real_malloc(size);
}

void *ps5wl_calloc(size_t count, size_t size) {
	/* A product that overflows size_t is rejected by the libc calloc. */
	if (LIKELY(count == 0 || size <= PS5WL_ALLOC_MAX_SERVED / count)) {
		if (ready_or_init()) {
			void *p = mi_calloc(count, size);
			if (LIKELY(p != NULL)) {
				p = checked(p);
				if (LIKELY(p != NULL)) return p;
			}
			atomic_fetch_add_explicit(&n_fallback_exhausted, 1, memory_order_relaxed);
		}
	} else {
		atomic_fetch_add_explicit(&n_fallback_size, 1, memory_order_relaxed);
	}
	return __real_calloc(count, size);
}

void ps5wl_free(void *ptr) {
	if (!ptr) return;
	if (is_ready() && in_arena(ptr)) {
		mi_free(ptr);
		return;
	}
	__real_free(ptr);
}

size_t ps5wl_malloc_usable_size(void *ptr) {
	if (!ptr) return 0;
	if (is_ready() && in_arena(ptr)) return mi_usable_size(ptr);
	return __real_malloc_usable_size(ptr);
}

void *ps5wl_realloc(void *ptr, size_t size) {
	if (!ptr) return ps5wl_malloc(size);
	if (!(is_ready() && in_arena(ptr))) return __real_realloc(ptr, size);
	/* realloc(ptr, 0) frees and returns NULL on this platform's libc
	 * (compositor/src/backend/ps5/alloc_site.c relies on that); match it. */
	if (size == 0) {
		mi_free(ptr);
		return NULL;
	}
	if (size <= PS5WL_ALLOC_MAX_SERVED) {
		void *q = mi_realloc(ptr, size);
		if (LIKELY(q != NULL)) {
			if (LIKELY(in_arena(q))) return q;
			/* Impossible (see checked()); q holds the data, move it to libc. */
			atomic_fetch_add_explicit(&n_misrouted, 1, memory_order_relaxed);
			void *r = __real_malloc(size);
			if (r) memcpy(r, q, size);
			mi_free(q);
			return r;
		}
		atomic_fetch_add_explicit(&n_fallback_exhausted, 1, memory_order_relaxed);
	} else {
		atomic_fetch_add_explicit(&n_fallback_size, 1, memory_order_relaxed);
	}
	/* Move to libc; on failure ptr stays valid, as realloc requires. */
	void *q = __real_malloc(size);
	if (!q) return NULL;
	size_t old = mi_usable_size(ptr);
	memcpy(q, ptr, old < size ? old : size);
	mi_free(ptr);
	return q;
}

void *ps5wl_memalign(size_t alignment, size_t size) {
	if (alignment_served(alignment) && size <= PS5WL_ALLOC_MAX_SERVED) {
		if (ready_or_init()) {
			void *p = mi_malloc_aligned(size, alignment);
			if (LIKELY(p != NULL)) {
				p = checked(p);
				if (LIKELY(p != NULL)) return p;
			}
			atomic_fetch_add_explicit(&n_fallback_exhausted, 1, memory_order_relaxed);
		}
	} else {
		atomic_fetch_add_explicit(&n_fallback_size, 1, memory_order_relaxed);
	}
	return __real_memalign(alignment, size);
}

void *ps5wl_aligned_alloc(size_t alignment, size_t size) {
	if (alignment_served(alignment) && size <= PS5WL_ALLOC_MAX_SERVED) {
		if (ready_or_init()) {
			void *p = mi_malloc_aligned(size, alignment);
			if (LIKELY(p != NULL)) {
				p = checked(p);
				if (LIKELY(p != NULL)) return p;
			}
			atomic_fetch_add_explicit(&n_fallback_exhausted, 1, memory_order_relaxed);
		}
	} else {
		atomic_fetch_add_explicit(&n_fallback_size, 1, memory_order_relaxed);
	}
	return __real_aligned_alloc(alignment, size);
}

int ps5wl_posix_memalign(void **out, size_t alignment, size_t size) {
	/* Argument validation (EINVAL) is the libc allocator's job. */
	if (alignment_served(alignment) && (alignment % sizeof(void *)) == 0 &&
	    size <= PS5WL_ALLOC_MAX_SERVED) {
		if (ready_or_init()) {
			void *p = mi_malloc_aligned(size, alignment);
			if (LIKELY(p != NULL)) {
				p = checked(p);
				if (LIKELY(p != NULL)) {
					*out = p;
					return 0;
				}
			}
			atomic_fetch_add_explicit(&n_fallback_exhausted, 1, memory_order_relaxed);
		}
	} else {
		atomic_fetch_add_explicit(&n_fallback_size, 1, memory_order_relaxed);
	}
	return __real_posix_memalign(out, alignment, size);
}
