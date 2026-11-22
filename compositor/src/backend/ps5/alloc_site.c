/* Opt-in PS5 executable/static-object allocation diagnostics. GNU ld --wrap
 * rewrites references in the final executable, NOT already linked DSOs nor
 * calls internal to libc/jemalloc. The opt-in DSO event entrypoint shares
 * this accounting for instrumented Gallium/RADV relocations. These are
 * requested (not usable/RSS) bytes; uninstrumented DSOs can still free a
 * tracked allocation without notifying us. Compare independent own-pid VMMAP.
 */
#include "alloc_site.h"

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <wlr/util/log.h>

#define HEAP_SLOTS 65536u
#define MAP_SLOTS 4096u
#define SITE_SLOTS 8192u
#define TOP_SITES 10u

struct allocation {
	uintptr_t address, end, pc, parent;
};
struct site {
	uintptr_t pc, parent;
	uint64_t previous, current;
	unsigned epoch, kind;
};
static struct allocation heap[HEAP_SLOTS], maps[MAP_SLOTS];
static struct site sites[SITE_SLOTS];
static atomic_flag gate = ATOMIC_FLAG_INIT;
static atomic_uint_fast64_t missed_lock, missed_capacity, missed_site, untracked_free;
static unsigned epoch;

static bool enter(void) {
	if (atomic_flag_test_and_set_explicit(&gate, memory_order_acquire)) {
		atomic_fetch_add_explicit(&missed_lock, 1, memory_order_relaxed);
		return false;
	}
	return true;
}
static void leave(void) {
	atomic_flag_clear_explicit(&gate, memory_order_release);
}
static size_t hash(uintptr_t value, unsigned mask) {
	return (size_t)((value >> 4) * UINT64_C(11400714819323198485)) & mask;
}

/* The wrapper itself is built with a frame pointer. The caller may not be:
 * only read its saved parent when that frame lies above ours, nearby, and
 * properly aligned. Zero means no reliable second frame; an omitted caller
 * frame pointer can instead expose a more distant ancestor. */
__attribute__((noinline)) static uintptr_t parent_pc(void *frame) {
	uintptr_t here = (uintptr_t)frame;
	uintptr_t parent = *(uintptr_t *)frame;
	if (parent <= here || parent - here > 65536 || (parent & (sizeof(void *) - 1)))
		return 0;
	return *((uintptr_t *)parent + 1);
}
#define SITE_PC ((uintptr_t)__builtin_return_address(0))
#define PARENT_PC parent_pc(__builtin_frame_address(0))

static void heap_remove(uintptr_t address) {
	if (!address) return;
	size_t pos = hash(address, HEAP_SLOTS - 1);
	for (size_t n = 0; n < HEAP_SLOTS; ++n, pos = (pos + 1) & (HEAP_SLOTS - 1)) {
		if (!heap[pos].address) break;
		if (heap[pos].address == address) {
			heap[pos].address = 1; /* tombstone preserves probe chains */
			return;
		}
	}
	atomic_fetch_add_explicit(&untracked_free, 1, memory_order_relaxed);
}
static void heap_insert(uintptr_t address, size_t bytes, uintptr_t pc, uintptr_t parent) {
	if (!address || address == 1) return;
	size_t pos = hash(address, HEAP_SLOTS - 1), vacant = HEAP_SLOTS;
	for (size_t n = 0; n < HEAP_SLOTS; ++n, pos = (pos + 1) & (HEAP_SLOTS - 1)) {
		if (heap[pos].address == 1 && vacant == HEAP_SLOTS) vacant = pos;
		if (heap[pos].address == address) { vacant = pos; break; }
		if (!heap[pos].address) { if (vacant == HEAP_SLOTS) vacant = pos; break; }
	}
	if (vacant == HEAP_SLOTS) {
		atomic_fetch_add_explicit(&missed_capacity, 1, memory_order_relaxed);
		return;
	}
	heap[vacant] = (struct allocation){address, bytes, pc, parent};
}

/* mmap is a range operation: munmap and MAP_FIXED can remove a middle
 * segment. Splits retain the original allocation site, not the unmapper. */
static void map_remove(uintptr_t start, uintptr_t end) {
	for (size_t i = 0; i < MAP_SLOTS; ++i) {
		struct allocation *a = &maps[i];
		if (!a->address || a->end <= start || a->address >= end) continue;
		if (start <= a->address && end >= a->end) {
			a->address = 0;
		} else if (start <= a->address) {
			a->address = end;
		} else if (end >= a->end) {
			a->end = start;
		} else {
			struct allocation right = *a;
			right.address = end;
			a->end = start;
			size_t slot = 0;
			while (slot < MAP_SLOTS && maps[slot].address) ++slot;
			if (slot == MAP_SLOTS)
				atomic_fetch_add_explicit(&missed_capacity, 1, memory_order_relaxed);
			else maps[slot] = right;
		}
	}
}
static void map_insert(uintptr_t start, size_t bytes, uintptr_t pc, uintptr_t parent) {
	for (size_t i = 0; i < MAP_SLOTS; ++i) if (!maps[i].address) {
		maps[i] = (struct allocation){start, start + bytes, pc, parent};
		return;
	}
	atomic_fetch_add_explicit(&missed_capacity, 1, memory_order_relaxed);
}

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *ptr, size_t size);
void __real_free(void *ptr);
void *__real_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *address, size_t size);

__attribute__((noinline)) void *__wrap_malloc(size_t size) {
	uintptr_t pc = SITE_PC, parent = PARENT_PC;
	void *ptr = __real_malloc(size);
	if (ptr && enter()) { heap_insert((uintptr_t)ptr, size, pc, parent); leave(); }
	return ptr;
}
__attribute__((noinline)) void *__wrap_calloc(size_t count, size_t size) {
	uintptr_t pc = SITE_PC, parent = PARENT_PC;
	void *ptr = __real_calloc(count, size);
	if (ptr && enter()) { heap_insert((uintptr_t)ptr, count * size, pc, parent); leave(); }
	return ptr;
}
__attribute__((noinline)) void *__wrap_realloc(void *old, size_t size) {
	uintptr_t pc = SITE_PC, parent = PARENT_PC;
	void *ptr = __real_realloc(old, size);
	/* A failed nonzero resize leaves old live; a zero-size NULL result
	 * consumes old on this FreeBSD allocator. */
	if ((ptr || size == 0) && enter()) {
		if (old) heap_remove((uintptr_t)old);
		if (ptr) heap_insert((uintptr_t)ptr, size, pc, parent);
		leave();
	}
	return ptr;
}
__attribute__((noinline)) void __wrap_free(void *ptr) {
	if (ptr && enter()) { heap_remove((uintptr_t)ptr); leave(); }
	__real_free(ptr);
}
__attribute__((noinline)) void *__wrap_mmap(void *address, size_t size, int prot,
		int flags, int fd, off_t offset) {
	uintptr_t pc = SITE_PC, parent = PARENT_PC;
	void *result = __real_mmap(address, size, prot, flags, fd, offset);
	if (result != MAP_FAILED && size && (uintptr_t)result <= UINTPTR_MAX - size && enter()) {
		uintptr_t start = (uintptr_t)result;
		if (flags & MAP_FIXED) map_remove(start, start + size);
		if (flags & MAP_ANON) map_insert(start, size, pc, parent);
		leave();
	}
	return result;
}
__attribute__((noinline)) int __wrap_munmap(void *address, size_t size) {
	int rc = __real_munmap(address, size);
	if (!rc && size && (uintptr_t)address <= UINTPTR_MAX - size && enter()) {
		map_remove((uintptr_t)address, (uintptr_t)address + size);
		leave();
	}
	return rc;
}

/* DSO wrappers call this only after a successful real operation. Their caller
 * and parent PCs are passed through unchanged: PS5 SDK dladdr cannot resolve
 * custom-loaded DSOs, so report the raw PCs even when symbolization fails. */
void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr, size_t size,
		uintptr_t caller, uintptr_t parent, unsigned op, int flags) {
	if (!enter()) return;
	switch (op) {
	case PS5WL_ALLOC_HEAP:
		if (new_ptr) heap_insert((uintptr_t)new_ptr, size, caller, parent);
		break;
	case PS5WL_REALLOC:
		if (old_ptr) heap_remove((uintptr_t)old_ptr);
		if (new_ptr) heap_insert((uintptr_t)new_ptr, size, caller, parent);
		break;
	case PS5WL_FREE:
		if (old_ptr) heap_remove((uintptr_t)old_ptr);
		break;
	case PS5WL_ANON_MMAP:
		if (new_ptr && size && (uintptr_t)new_ptr <= UINTPTR_MAX - size) {
			uintptr_t start = (uintptr_t)new_ptr;
			if (flags & MAP_FIXED) map_remove(start, start + size);
			map_insert(start, size, caller, parent);
		}
		break;
	case PS5WL_MUNMAP:
		if (old_ptr && size && (uintptr_t)old_ptr <= UINTPTR_MAX - size)
			map_remove((uintptr_t)old_ptr, (uintptr_t)old_ptr + size);
		break;
	}
	leave();
}

static void add_site(uintptr_t pc, uintptr_t parent, uint64_t bytes, unsigned kind) {
	size_t slot = hash(pc ^ (parent << 1) ^ (uintptr_t)kind, SITE_SLOTS - 1);
	for (size_t n = 0; n < SITE_SLOTS; ++n, slot = (slot + 1) & (SITE_SLOTS - 1)) {
		struct site *s = &sites[slot];
		if (!s->pc) { *s = (struct site){.pc = pc, .parent = parent, .kind = kind}; }
		if (s->pc == pc && s->parent == parent && s->kind == kind) {
			if (s->epoch != epoch) { s->current = 0; s->epoch = epoch; }
			s->current += bytes;
			return;
		}
	}
	atomic_fetch_add_explicit(&missed_site, 1, memory_order_relaxed);
}

struct growth { uintptr_t pc, parent; uint64_t live, delta; unsigned kind; };
void ps5wl_alloc_site_report(void) {
	struct growth top[TOP_SITES] = {{0}};
	if (!enter()) return; /* worker never blocks the Wayland loop */
	++epoch;
	for (size_t i = 0; i < HEAP_SLOTS; ++i)
		if (heap[i].address > 1) add_site(heap[i].pc, heap[i].parent, heap[i].end, 0);
	for (size_t i = 0; i < MAP_SLOTS; ++i)
		if (maps[i].address) add_site(maps[i].pc, maps[i].parent,
				maps[i].end - maps[i].address, 1);
	for (size_t i = 0; i < SITE_SLOTS; ++i) {
		struct site *s = &sites[i];
		if (!s->pc) continue;
		uint64_t live = s->epoch == epoch ? s->current : 0;
		uint64_t delta = live > s->previous ? live - s->previous : 0;
		if (delta > top[TOP_SITES - 1].delta) {
			unsigned rank = 0;
			while (rank + 1 < TOP_SITES && delta <= top[rank].delta) ++rank;
			for (unsigned j = TOP_SITES - 1; j > rank; --j) top[j] = top[j - 1];
			top[rank] = (struct growth){s->pc, s->parent, live, delta, s->kind};
		}
		s->previous = live;
	}
	leave();
	wlr_log(WLR_INFO, "alloc-site: scope=executable_link_relocations_and_instrumented_DSOs_not_libc_internal cross_DSO_frees_may_leave_stale_entries=1 heap_slots=%u map_slots=%u missed_lock=%llu missed_capacity=%llu missed_site=%llu unmatched_free=%llu bytes=heap_requested_or_anon_mmap_length_not_resident parent_capture=frame_pointer_best_effort",
			HEAP_SLOTS, MAP_SLOTS,
			(unsigned long long)atomic_load_explicit(&missed_lock, memory_order_relaxed),
			(unsigned long long)atomic_load_explicit(&missed_capacity, memory_order_relaxed),
			(unsigned long long)atomic_load_explicit(&missed_site, memory_order_relaxed),
			(unsigned long long)atomic_load_explicit(&untracked_free, memory_order_relaxed));
	for (unsigned i = 0; i < TOP_SITES && top[i].delta; ++i) {
		Dl_info caller = {0}, parent = {0};
		bool caller_ok = dladdr((void *)top[i].pc, &caller) && caller.dli_fbase;
		bool parent_ok = top[i].parent && dladdr((void *)top[i].parent, &parent) && parent.dli_fbase;
		wlr_log(WLR_INFO, "alloc-site: growth rank=%u kind=%s delta=%llu live=%llu caller=%p module=%s base=%p offset=0x%llx parent=%p parent_module=%s parent_base=%p parent_offset=0x%llx",
				i + 1, top[i].kind ? "anon_mmap_length" : "heap_requested",
				(unsigned long long)top[i].delta, (unsigned long long)top[i].live,
				(void *)top[i].pc, caller_ok && caller.dli_fname ? caller.dli_fname : "(unresolved)",
				caller_ok ? caller.dli_fbase : NULL,
				caller_ok ? (unsigned long long)(top[i].pc - (uintptr_t)caller.dli_fbase) : 0,
				(void *)top[i].parent, parent_ok && parent.dli_fname ? parent.dli_fname : "(unresolved)",
				parent_ok ? parent.dli_fbase : NULL,
				parent_ok ? (unsigned long long)(top[i].parent - (uintptr_t)parent.dli_fbase) : 0);
	}
}
