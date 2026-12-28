/* Opt-in PS5 allocation census glue (-Dalloc_site_profile=true): GNU ld --wrap routes the executable's own malloc family and mmap/munmap
 * (compositor, wlroots, libwayland, pixman, gpud, vrend: everything linked statically) here; instrumented DSOs call ps5wl_alloc_site_dso_event.
 * The bookkeeping is common/census/ps5wl_census.c (host-tested with failing mutants, conformance/census_test.py); this file only captures the
 * call site and the block's real size. libc-internal mappings (the SDK allocator's own mmaps) are NOT visible here: the census says who holds
 * the live heap bytes, and comparing their sum with the anonymous bytes of the vm_map says whether the regions are live or retained.
 *
 * Hot paths allocate nothing, take no thread-local storage (the SDK's emulated TLS allocates on first touch) and print nothing. */
#include "alloc_site.h"
#include "../../mmap_census.h"
#include "../../runtime.h"

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <wlr/util/log.h>

#include "../../../../common/census/ps5wl_census.h"
#include "../../../../common/census/ps5wl_heap_account.h"

#include "../../../../common/bigheap/ps5wl_bigheap.h"
#include "../../../../common/bigheap/ps5wl_heap_route.h"
#include "ps5wl_gpu_guest.h"
#include "ps5wl_gpud.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../../../common/bigheap/ps5wl_slab.h"

extern const char __ehdr_start;

void *__real_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *address, size_t size);

/* The executable's heap is common/bigheap/ps5wl_heap_route.c (the slab, then the page heaps: flexible memory, then guest pages; never the SDK allocator, whose
 * pages are wired from the console's small VM domain 0); these wrappers add the census on top, and the Mesa DSOs call the same ps5wl_* entry points through the
 * dynamic exports (deps/mesa/ps5_alloc_dso_wrap.c).
 *
 * Flexible memory is the title's PS5WL_HOST_FLEXIBLE_MIB (runtime.h; param.json kernel.flexibleMemorySize).  The heap takes what it needs of it and leaves
 * PS5WL_HOST_FLEXIBLE_FLOOR_MIB to the system, which maps loaded modules, libc's own heap, default thread stacks and shared memory there.  Beyond that a block
 * lies in pages Linux gave the GPU server, once there is a guest (ps5wl_host_heap_guest_begin); the host memory of Venus devices lies there from the first
 * block on, as a game's own memory does on a PC.  When Linux has yet to bring the next pages, malloc waits for them. */
#define SLAB_CAP_MIB 2048u         /* together the two hold what the slab's registry does, 2 GiB of spans */
#define DEVICE_SLAB_CAP_MIB 2048u

extern int sceKernelAvailableFlexibleMemorySize(size_t *size);

static void *slab_span_alloc(size_t bytes) {
	void *span = ps5wl_bigheap_alloc(ps5wl_bigheap_flexible, bytes, bytes);
	return span ? span : ps5wl_bigheap_alloc(ps5wl_bigheap_guest, bytes, bytes);
}

static void slab_span_free(void *span) {
	if (!ps5wl_bigheap_free(ps5wl_bigheap_flexible, span))
		(void)ps5wl_bigheap_free(ps5wl_bigheap_guest, span);
}

static const struct ps5wl_slab_spans slab_spans = { slab_span_alloc, slab_span_free };

static int flexible_commit(void *at, size_t len, uint64_t *cookie) {
	size_t available = 0;
	const size_t floor = (size_t)PS5WL_HOST_FLEXIBLE_FLOOR_MIB << 20;
	if (sceKernelAvailableFlexibleMemorySize(&available) != 0 || available < len + floor / 2)
		return -1;
	/* what a thread needs that Linux's next pages wait for may come from half of the system's part */
	if (available < len + floor && !ps5wl_gpud_heap_urgent())
		return -1;
	return ps5wl_bigheap_ps5_flexible_backend.commit(at, len, cookie);
}

void ps5wl_heap_route_start(void) {
	static struct ps5wl_bigheap_backend flexible;
	flexible = ps5wl_bigheap_ps5_flexible_backend;
	flexible.commit = flexible_commit;
	(void)ps5wl_bigheap_init(ps5wl_bigheap_flexible, &flexible, (uint64_t)PS5WL_HOST_FLEXIBLE_MIB << 20, (uint64_t)PS5WL_HOST_FLEXIBLE_MIB << 20);
	(void)ps5wl_slab_init((uint64_t)SLAB_CAP_MIB << 20, &slab_spans);
}

bool ps5wl_heap_route_wait(size_t size, uint64_t *until) {
	return ps5wl_bigheap_enabled(ps5wl_bigheap_guest) && ps5wl_gpud_heap_wait(size, until);
}

static int guest_reserve(size_t len, void **base) { return ps5wl_gpud_heap_range(len, base); }
static void *guest_place(size_t len) { return ps5wl_gpud_heap_place(len, true); }
static int guest_decommit(void *at, size_t len, uint64_t cookie) {
	(void)cookie;
	ps5wl_gpud_heap_give_back(at, len, true);
	return 0;
}
static const struct ps5wl_bigheap_backend guest_backend = { .reserve = guest_reserve, .decommit = guest_decommit, .place = guest_place };

static void *device_place(size_t len) { return ps5wl_gpud_heap_place(len, false); }
static int device_decommit(void *at, size_t len, uint64_t cookie) {
	(void)cookie;
	ps5wl_gpud_heap_give_back(at, len, false);
	return 0;
}
static const struct ps5wl_bigheap_backend device_backend = { .reserve = guest_reserve, .decommit = device_decommit, .place = device_place };
static void *device_span_alloc(size_t bytes) { return ps5wl_bigheap_alloc(ps5wl_bigheap_device, bytes, bytes); }
static void device_span_free(void *span) { (void)ps5wl_bigheap_free(ps5wl_bigheap_device, span); }
static const struct ps5wl_slab_spans device_spans = { device_span_alloc, device_span_free };

int ps5wl_host_heap_guest_begin(void) {
	if ((!ps5wl_bigheap_enabled(ps5wl_bigheap_guest) &&
			!ps5wl_bigheap_init(ps5wl_bigheap_guest, &guest_backend, PS5WL_BIGHEAP_GUEST_RANGE, PS5WL_BIGHEAP_GUEST_RANGE)) ||
			(!ps5wl_bigheap_enabled(ps5wl_bigheap_device) &&
			!ps5wl_bigheap_init(ps5wl_bigheap_device, &device_backend, PS5WL_BIGHEAP_GUEST_RANGE, PS5WL_BIGHEAP_GUEST_RANGE)))
		return -ENOMEM;
	(void)ps5wl_slab_device_init((uint64_t)DEVICE_SLAB_CAP_MIB << 20, &device_spans);
	return 0;
}

/* RADV's buffers for the compositor's device and the queue when direct memory has no room (Mesa 0219). */
__attribute__((visibility("default"))) void *ps5wl_guest_block_alloc(uint64_t bytes) { return ps5wl_bigheap_alloc(ps5wl_bigheap_guest, bytes, 64u << 10); }
__attribute__((visibility("default"))) void ps5wl_guest_block_free(void *block) { (void)ps5wl_bigheap_free(ps5wl_bigheap_guest, block); }

bool ps5wl_host_heap_on_guest_pages(void) {
	struct ps5wl_bigheap_stats own, device;
	ps5wl_bigheap_stats(ps5wl_bigheap_guest, &own);
	ps5wl_bigheap_stats(ps5wl_bigheap_device, &device);
	return own.units || device.units;
}

#if PS5WL_ALLOC_CENSUS
static inline void note_alloc(const void *ptr, size_t size, uintptr_t frame) {
	if (!ptr) return;
	uintptr_t pcs[PS5WL_CENSUS_DEPTH];
	ps5wl_census_walk(frame, pcs);
	const size_t usable = ps5wl_malloc_usable_size((void *)ptr);
	ps5wl_census_alloc(ptr, usable ? usable : size, pcs);
}
static inline void note_free(const void *ptr) { if (ptr) ps5wl_census_free(ptr); }
#else
static inline void note_alloc(const void *ptr, size_t size, uintptr_t frame) { (void)ptr; (void)size; (void)frame; }
static inline void note_free(const void *ptr) { (void)ptr; }
#endif

size_t __wrap_malloc_usable_size(void *ptr) { return ps5wl_malloc_usable_size(ptr); }
__attribute__((noinline)) void *__wrap_malloc(size_t size) {
	void *ptr = ps5wl_malloc(size);
	note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}
__attribute__((noinline)) void *__wrap_calloc(size_t count, size_t size) {
	void *ptr = ps5wl_calloc(count, size);
	note_alloc(ptr, count * size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}
__attribute__((noinline)) void *__wrap_realloc(void *old, size_t size) {
	void *ptr = ps5wl_realloc(old, size);
	/* A failed nonzero resize leaves old live; a zero-size NULL result consumes old on this FreeBSD allocator. */
	if (ptr || size == 0) {
		note_free(old);
		note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	}
	return ptr;
}
__attribute__((noinline)) void __wrap_free(void *ptr) {
	note_free(ptr);
	ps5wl_free(ptr);
}
__attribute__((noinline)) int __wrap_posix_memalign(void **out, size_t alignment, size_t size) {
	int rc = ps5wl_posix_memalign(out, alignment, size);
	if (!rc) note_alloc(*out, size, (uintptr_t)__builtin_frame_address(0));
	return rc;
}
__attribute__((noinline)) void *__wrap_aligned_alloc(size_t alignment, size_t size) {
	void *ptr = ps5wl_aligned_alloc(alignment, size);
	note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}
__attribute__((noinline)) void *__wrap_memalign(size_t alignment, size_t size) {
	void *ptr = ps5wl_memalign(alignment, size);
	note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	return ptr;
}

#if PS5WL_ALLOC_CENSUS
/* mmap_census.c (always built into the session payload) keeps the executable-made-mapping table the vmmap sampler joins with; with the census on
 * its __wrap_mmap/__wrap_munmap are compiled out (one definition) and these feed both. */
__attribute__((noinline)) void *__wrap_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset) {
	void *result = __real_mmap(address, size, prot, flags, fd, offset);
	if (result != MAP_FAILED && size) {
		if (flags & MAP_FIXED) ps5wl_census_unmap(result, size);
		if (flags & MAP_ANON) {
			uintptr_t pcs[PS5WL_CENSUS_DEPTH];
			ps5wl_census_walk((uintptr_t)__builtin_frame_address(0), pcs);
			ps5wl_census_map(result, size, pcs);
			ps5wl_mmap_census_add(result, size, (void *)pcs[0]);
		}
	}
	return result;
}
__attribute__((noinline)) int __wrap_munmap(void *address, size_t size) {
	int rc = __real_munmap(address, size);
	if (!rc && size) {
		ps5wl_census_unmap(address, size);
		ps5wl_mmap_census_remove(address, size);
	}
	return rc;
}

/* DSO wrappers call this only after a successful real operation. */
void ps5wl_alloc_site_dso_event(void *old_ptr, void *new_ptr, size_t size, uintptr_t frame, unsigned op, int flags) {
	switch (op) {
	case PS5WL_ALLOC_HEAP:
		note_alloc(new_ptr, size, frame);
		break;
	case PS5WL_REALLOC:
		note_free(old_ptr);
		note_alloc(new_ptr, size, frame);
		break;
	case PS5WL_FREE:
		note_free(old_ptr);
		break;
	case PS5WL_ANON_MMAP:
		if (new_ptr && size) {
			uintptr_t pcs[PS5WL_CENSUS_DEPTH];
			if (flags & MAP_FIXED) ps5wl_census_unmap(new_ptr, size);
			ps5wl_census_walk(frame, pcs);
			ps5wl_census_map(new_ptr, size, pcs);
		}
		break;
	case PS5WL_MUNMAP:
		if (old_ptr && size) ps5wl_census_unmap(old_ptr, size);
		break;
	}
}

void ps5wl_alloc_site_dso_module(const void *ehdr) {
	ps5wl_census_module_from_elf(ehdr, "dso");
}
#endif

static void emit(void *ctx, const char *line) {
	(void)ctx;
	wlr_log(WLR_INFO, "%s", line);
}

/* The executable is module 0 of the census: registered before main so every site and ledger row resolves to it from the first allocation. */
__attribute__((constructor)) static void register_executable(void) {
	ps5wl_census_module_from_elf(&__ehdr_start, "ps5wl");
}

void ps5wl_alloc_site_report(void) {
	/* The 15 s memory sample: the by-site census (eight sites per ranking) and the heap accounting lines (totals, owners, modules, threads, top sites). */
	/* The module table comes from the dynamic loader's object list (the ELF-header registration never took on the console: every module row was "other"): objects
	 * loaded since the last sample (the Mesa and Vulkan DSOs load with the first guest context) join the table, so sites and fatal frames read as module+offset. */
	const unsigned modules_added = ps5wl_census_modules_from_loader();
	if (modules_added) {
		char modules_line[96];
		snprintf(modules_line, sizeof(modules_line), "census: modules registered from the loader +%u", modules_added);
		emit(NULL, modules_line);
	}
	/* One line per module, once, with its build id: the offsets of the Venus PC sampler and of a fatal frame are read against the release's unstripped objects. */
	static unsigned modules_logged;
	char module_line[192];
	while (ps5wl_census_module_line(modules_logged, module_line, sizeof(module_line))) {
		emit(NULL, module_line);
		modules_logged++;
	}
#if PS5WL_ALLOC_CENSUS
	ps5wl_census_report(emit, NULL, NULL, 8);
	ps5wl_heap_account_text(emit, NULL, 3);   /* the diagnostics worker may wait: include Sony libc's in-use total */
#endif
	static const char *const heap_names[3] = { "flexible", "guest", "device" };
	struct ps5wl_bigheap_stats heap_stats[3];
	ps5wl_bigheap_stats(ps5wl_bigheap_flexible, &heap_stats[0]);
	ps5wl_bigheap_stats(ps5wl_bigheap_guest, &heap_stats[1]);
	ps5wl_bigheap_stats(ps5wl_bigheap_device, &heap_stats[2]);
	char line[768];
	for (unsigned h = 0; h < 3; h++) {
		const struct ps5wl_bigheap_stats b = heap_stats[h];
		snprintf(line, sizeof(line),
		"heap-big: heap=%s units=%llu peak_units=%llu mapped=%llu live=%llu live_peak=%llu allocs=%llu frees=%llu maps=%llu unmaps=%llu map_failed=%llu unmap_failed=%llu "
		"fb_cap=%llu fb_map=%llu fb_busy=%llu fb_full=%llu budget=%llu", heap_names[h],
		(unsigned long long)b.units, (unsigned long long)b.units_peak, (unsigned long long)b.mapped_bytes, (unsigned long long)b.live_bytes,
		(unsigned long long)b.live_peak, (unsigned long long)b.alloc_n, (unsigned long long)b.free_n, (unsigned long long)b.map_n,
		(unsigned long long)b.unmap_n, (unsigned long long)b.map_failed, (unsigned long long)b.unmap_failed, (unsigned long long)b.fallback_cap,
		(unsigned long long)b.fallback_map, (unsigned long long)b.fallback_busy, (unsigned long long)b.fallback_full, (unsigned long long)b.budget_bytes);
		emit(NULL, line);
	}
	struct ps5wl_slab_stats s;
	ps5wl_slab_stats(&s);
	snprintf(line, sizeof(line),
		"heap-slab: allocs=%llu frees=%llu live_blocks=%llu spans_live=%llu spans_peak=%llu span_kib=%llu span_new=%llu span_released=%llu cap_mib=%llu "
		"fb_cap=%llu steal=%llu large_kib=%llu fb_span=%llu registry_full=%llu double_frees=%llu span_reused=%llu pooled_kib=%llu",
		(unsigned long long)s.alloc_n, (unsigned long long)s.free_n, (unsigned long long)(s.alloc_n - s.free_n), (unsigned long long)s.span_live,
		(unsigned long long)s.span_peak, (unsigned long long)(s.span_live * (PS5WL_SLAB_SPAN >> 10)), (unsigned long long)s.span_new,
		(unsigned long long)s.span_released, (unsigned long long)(s.max_bytes >> 20), (unsigned long long)s.fallback_cap, (unsigned long long)s.steal,
		(unsigned long long)(s.large_bytes >> 10), (unsigned long long)s.fallback_span, (unsigned long long)s.registry_full,
		(unsigned long long)s.double_frees,
		(unsigned long long)s.span_reused, (unsigned long long)(s.pool_spans * (PS5WL_SLAB_SPAN >> 10)));
	emit(NULL, line);
#if PS5WL_ALLOC_CENSUS
	/* What still reaches the SDK allocator's one mutex, and the TSC ticks inside it (the wait for the mutex included): the cost the Venus compile rings pay per size class. */
	struct ps5wl_route_stats r;
	ps5wl_route_stats_get(&r);
	static const char *const names[PS5WL_ROUTE_BUCKETS] = {"le2k", "le8k", "le32k", "le64k", "gt64k", "free"};
	int len = snprintf(line, sizeof(line), "heap-sdk:");
	for (unsigned i = 0; i < PS5WL_ROUTE_BUCKETS && len > 0 && (size_t)len < sizeof(line); i++)
		len += snprintf(line + len, sizeof(line) - (size_t)len, " %s=%llu/%llu/%llu/%llu/%llu/%llu", names[i], (unsigned long long)r.calls[i], (unsigned long long)(r.ticks[i] >> 10),
		                (unsigned long long)r.slow[i], (unsigned long long)(r.slow_ticks[i] >> 10), (unsigned long long)(r.max_ticks[i] >> 10), (unsigned long long)r.cxx_declined[i]);
	emit(NULL, line);
	/* Who is in the SDK allocator: the threads and the call sites that spend the most ticks there (waiting for the mutex included), six of each.  A thread with few calls and a
	 * large max is one that held the mutex through something slow; the census row of the same pthread says which role and Venus context it is. */
	{
		struct ps5wl_route_who who[6];
		static struct ps5wl_census_thread_row rows[256];
		const unsigned nrows = ps5wl_census_threads(rows, 256);
		unsigned n = ps5wl_route_who_threads(who, 6);
		for (unsigned i = 0; i < n; i++) {
			unsigned owner = 0, role = 0;
			for (unsigned k = 0; k < nrows; k++)
				if ((rows[k].key & ~(uintptr_t)1) == who[i].key && !rows[k].dead) {
					owner = rows[k].owner;
					role = rows[k].role;
					break;
				}
			snprintf(line, sizeof(line), "heap-sdk-thread: pthread=0x%llx owner=%u role=%u calls=%llu ticks_k=%llu slow_k=%llu max_k=%llu",
			         (unsigned long long)who[i].key, owner, role, (unsigned long long)who[i].calls, (unsigned long long)(who[i].ticks >> 10),
			         (unsigned long long)(who[i].slow_ticks >> 10), (unsigned long long)(who[i].max_ticks >> 10));
			emit(NULL, line);
		}
		n = ps5wl_route_who_sites(who, 6);
		for (unsigned i = 0; i < n; i++) {
			const char *mod = NULL;
			uintptr_t off = 0;
			if (!ps5wl_census_pc_module(who[i].key, &mod, &off) || !mod) {
				mod = "?";
				off = who[i].key;
			}
			snprintf(line, sizeof(line), "heap-sdk-site: %.48s+0x%llx calls=%llu ticks_k=%llu slow_k=%llu max_k=%llu dropped=%llu", mod, (unsigned long long)off,
			         (unsigned long long)who[i].calls, (unsigned long long)(who[i].ticks >> 10), (unsigned long long)(who[i].slow_ticks >> 10),
			         (unsigned long long)(who[i].max_ticks >> 10), (unsigned long long)ps5wl_route_who_dropped());
			emit(NULL, line);
		}
		/* Who is inside the SDK allocator right now for half a second or more, the longest first: the thread that holds its mutex while it sleeps (every compile ring was at the mutex's
		 * wait path for minutes in the pf222 stall).  An empty list while threads wait means the holder is in libc's own allocations (stdio, thread creation, TLS), not the router's. */
		static uint64_t cal_ns, cal_tsc;
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		const uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec, now_tsc = __builtin_ia32_rdtsc();
		if (!cal_ns) { cal_ns = now_ns; cal_tsc = now_tsc; }
		uint64_t tsc_per_ms = now_ns - cal_ns > 2000000000u ? (now_tsc - cal_tsc) / ((now_ns - cal_ns) / 1000000u) : 1596000u;   /* the console's TSC until a second sample exists */
		if (!tsc_per_ms) tsc_per_ms = 1596000u;
		struct ps5wl_route_inflight inflight[8];
		const unsigned ni = ps5wl_route_inflight(inflight, 8, 500u * tsc_per_ms);
		for (unsigned i = 0; i < ni; i++) {
			unsigned owner = 0, role = 0;
			for (unsigned k = 0; k < nrows; k++)
				if ((rows[k].key & ~(uintptr_t)1) == inflight[i].key && !rows[k].dead) {
					owner = rows[k].owner;
					role = rows[k].role;
					break;
				}
			const char *mod = NULL;
			uintptr_t off = 0;
			if (!ps5wl_census_pc_module(inflight[i].site, &mod, &off) || !mod) {
				mod = "?";
				off = inflight[i].site;
			}
			snprintf(line, sizeof(line), "heap-sdk-inflight: pthread=0x%llx owner=%u role=%u bucket=%u age_ms=%llu site=%.48s+0x%llx", (unsigned long long)inflight[i].key, owner, role,
			         inflight[i].bucket, (unsigned long long)(inflight[i].age_ticks / tsc_per_ms), mod, (unsigned long long)off);
			emit(NULL, line);
		}
	}
#endif
	/* Write-after-free evidence: the first stamp found changed when a freed block was handed out again (the address, the value found, the free call that
	 * released the block as module+offset), and frees of a block already freed.  A stale pointer into a freed block is the only thing that changes one. */
	for (unsigned h = 0; h < 3; h++) {
	const struct ps5wl_bigheap_stats b = heap_stats[h];
	char site[96] = "-";
	Dl_info info;
	if (b.poison_site && dladdr((const void *)(uintptr_t)b.poison_site, &info) && info.dli_fname && info.dli_fbase)
		snprintf(site, sizeof(site), "%.60s+0x%llx", info.dli_fname,
			(unsigned long long)((uintptr_t)b.poison_site - (uintptr_t)info.dli_fbase));
	else if (b.poison_site)
		snprintf(site, sizeof(site), "0x%llx", (unsigned long long)b.poison_site);
	snprintf(line, sizeof(line),
		"heap-big-uaf: heap=%s quarantine_pages=%llu poison_hits=%llu first_addr=0x%llx first_val=0x%llx free_site=%s double_frees=%llu",
		heap_names[h], (unsigned long long)b.quarantine_pages, (unsigned long long)b.poison_hits, (unsigned long long)b.poison_addr,
		(unsigned long long)b.poison_val, site, (unsigned long long)b.double_frees);
	emit(NULL, line);
	}
}
