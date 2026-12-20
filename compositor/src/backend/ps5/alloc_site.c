/* Opt-in PS5 allocation census glue (-Dalloc_site_profile=true): GNU ld --wrap routes the executable's own malloc family and mmap/munmap
 * (compositor, wlroots, libwayland, pixman, gpud, vrend: everything linked statically) here; instrumented DSOs call ps5wl_alloc_site_dso_event.
 * The bookkeeping is common/census/ps5wl_census.c (host-tested with failing mutants, conformance/census_test.py); this file only captures the
 * call site and the block's real size. libc-internal mappings (the SDK allocator's own mmaps) are NOT visible here: the census says who holds
 * the live heap bytes, and comparing their sum with the anonymous bytes of the vm_map says whether the regions are live or retained.
 *
 * Hot paths allocate nothing, take no thread-local storage (the SDK's emulated TLS allocates on first touch) and print nothing. */
#include "alloc_site.h"
#include "../../mmap_census.h"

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

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../../../common/bigheap/ps5wl_slab.h"

extern const char __ehdr_start;

void *__real_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *address, size_t size);

/* The executable's heap is common/bigheap/ps5wl_heap_route.c (large blocks from direct memory, the rest from the SDK allocator); these wrappers add
 * the census on top, and the Mesa DSOs call the same ps5wl_* entry points through the dynamic exports (deps/mesa/ps5_alloc_dso_wrap.c). */
/* Large blocks from direct memory unless PS5WL_BIGHEAP_MIB=0.  The cap is what the heap may hold at once (default 1536 MiB: the pf95b bursts held 0.85-1.0 GB of
 * blocks >= 64 KiB with 12-15 new Venus contexts, and a run with 39 devices would want ~2 GB); PS5WL_BIGHEAP_RESERVE_MIB (default 1024) is the direct memory
 * left to the GPU, the guest and the thread stacks, and is what actually bounds the heap while direct memory is short (largest free run 2.6-3.0 GB in the logs). */
__attribute__((constructor)) static void bigheap_start(void) {
	const char *cap = getenv("PS5WL_BIGHEAP_MIB"), *reserve = getenv("PS5WL_BIGHEAP_RESERVE_MIB");
	const uint64_t cap_mib = cap ? strtoull(cap, NULL, 10) : 1536, reserve_mib = reserve ? strtoull(reserve, NULL, 10) : 1024;
	if (cap_mib) ps5wl_bigheap_init(&ps5wl_bigheap_ps5_backend, cap_mib << 20, reserve_mib << 20);
}

/* Blocks of up to 56 KiB from the sharded small-object heap (common/bigheap/ps5wl_slab.c) unless PS5WL_SLAB_MIB=0: the SDK allocator is one mspace behind one
 * mutex and the Venus compile rings slept on it for ~80% of their in-batch time.  The cap (default 1024 MiB, the 256 KiB spans of the large classes up to three quarters of it) is the span memory the layer may hold at once;
 * beyond it the SDK allocator serves, as it does for everything else.  The old 64 MiB default was full two minutes into a BL4 load (heap-slab: spans_live=4096,
 * fb_cap 7.4M of 9.0M allocations at t=274 s, 19.8M of 19.0M at t=395 s), and the 384 MiB one (96 MiB for the large classes) before the pf95b Fossilize replay (fb_cap 8442 at
 * 5218 s, 311,817 at 5341 s: every 2.5-56 KiB block of the 12 compile rings, 173 s of mutex wait in 17 s): from then on every such block went back to the one mutex the layer exists to avoid. */
extern int sceKernelAvailableFlexibleMemorySize(size_t *size);

/* The SDK allocator's pool is the console's flexible memory (1 GiB in all, shared with the 4K image spill, whose floor is 256 MiB, the gpud's exportable images, which keep 64 MiB free,
 * and thread stacks).  The slab cap above only bounds what the layer may hold: it reserves nothing, a span is taken when a block asks for one.  A new span is made only while the
 * flexible memory left afterwards stays at 384 MiB (the spill's 256 MiB floor and 128 MiB of margin) or more, so the layer can never be what takes the pool under the 64 MiB the images
 * keep (the pf95b replay took flexible memory 738 -> 603 MiB in 17 s through the SDK allocator alone).  A failed query leaves the layer under its cap only. */
static uint64_t slab_flex_available(void) {
	size_t available = 0;
	return sceKernelAvailableFlexibleMemorySize(&available) == 0 ? (uint64_t)available : UINT64_MAX;
}

__attribute__((constructor)) static void slab_start(void) {
	const char *cap = getenv("PS5WL_SLAB_MIB");
	const uint64_t cap_mib = cap ? strtoull(cap, NULL, 10) : 1024;
	if (cap_mib) {
		ps5wl_slab_set_headroom(slab_flex_available, (uint64_t)384 << 20);
		ps5wl_slab_init(cap_mib << 20);
	}
}

static inline void note_alloc(const void *ptr, size_t size, uintptr_t frame) {
	if (!ptr) return;
	uintptr_t pcs[PS5WL_CENSUS_DEPTH];
	ps5wl_census_walk(frame, pcs);
	const size_t usable = ps5wl_malloc_usable_size((void *)ptr);
	ps5wl_census_alloc(ptr, usable ? usable : size, pcs);
}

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
		if (old) ps5wl_census_free(old);
		note_alloc(ptr, size, (uintptr_t)__builtin_frame_address(0));
	}
	return ptr;
}
__attribute__((noinline)) void __wrap_free(void *ptr) {
	if (ptr) ps5wl_census_free(ptr);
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
		if (old_ptr) ps5wl_census_free(old_ptr);
		note_alloc(new_ptr, size, frame);
		break;
	case PS5WL_FREE:
		if (old_ptr) ps5wl_census_free(old_ptr);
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
	ps5wl_census_report(emit, NULL, NULL, 8);
	ps5wl_heap_account_text(emit, NULL, 3);   /* the diagnostics worker may wait: include Sony libc's in-use total */
	struct ps5wl_bigheap_stats b;
	ps5wl_bigheap_stats(&b);
	char line[768];
	snprintf(line, sizeof(line),
		"heap-big: chunks=%llu peak_chunks=%llu mapped=%llu live=%llu live_peak=%llu allocs=%llu frees=%llu maps=%llu unmaps=%llu map_failed=%llu "
		"fb_cap=%llu fb_headroom=%llu fb_busy=%llu fb_full=%llu cap=%llu reserve=%llu",
		(unsigned long long)b.chunks, (unsigned long long)b.chunks_peak, (unsigned long long)b.mapped_bytes, (unsigned long long)b.live_bytes,
		(unsigned long long)b.live_peak, (unsigned long long)b.alloc_n, (unsigned long long)b.free_n, (unsigned long long)b.map_n,
		(unsigned long long)b.unmap_n, (unsigned long long)b.map_failed, (unsigned long long)b.fallback_cap, (unsigned long long)b.fallback_headroom,
		(unsigned long long)b.fallback_busy, (unsigned long long)b.fallback_full, (unsigned long long)b.max_bytes, (unsigned long long)b.reserve_bytes);
	emit(NULL, line);
	struct ps5wl_slab_stats s;
	ps5wl_slab_stats(&s);
	snprintf(line, sizeof(line),
		"heap-slab: allocs=%llu frees=%llu live_blocks=%llu spans_live=%llu spans_peak=%llu span_kib=%llu span_new=%llu span_released=%llu cap_mib=%llu "
		"fb_cap=%llu steal=%llu fb_flex=%llu large_kib=%llu fb_sdk=%llu registry_full=%llu double_frees=%llu span_reused=%llu pooled_kib=%llu",
		(unsigned long long)s.alloc_n, (unsigned long long)s.free_n, (unsigned long long)(s.alloc_n - s.free_n), (unsigned long long)s.span_live,
		(unsigned long long)s.span_peak, (unsigned long long)(s.span_live * (PS5WL_SLAB_SPAN >> 10)), (unsigned long long)s.span_new,
		(unsigned long long)s.span_released, (unsigned long long)(s.max_bytes >> 20), (unsigned long long)s.fallback_cap, (unsigned long long)s.steal,
		(unsigned long long)s.fallback_flex, (unsigned long long)(s.large_bytes >> 10), (unsigned long long)s.fallback_sdk, (unsigned long long)s.registry_full,
		(unsigned long long)s.double_frees,
		(unsigned long long)s.span_reused, (unsigned long long)(s.pool_spans * (PS5WL_SLAB_SPAN >> 10)));
	emit(NULL, line);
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
	/* Write-after-free evidence: the first stamp found changed when a freed block was handed out again (the address, the value found, the free call that
	 * released the block as module+offset), and frees of a block already freed.  A stale pointer into a freed block is the only thing that changes one. */
	char site[96] = "-";
	Dl_info info;
	if (b.poison_site && dladdr((const void *)(uintptr_t)b.poison_site, &info) && info.dli_fname && info.dli_fbase)
		snprintf(site, sizeof(site), "%.60s+0x%llx", info.dli_fname,
			(unsigned long long)((uintptr_t)b.poison_site - (uintptr_t)info.dli_fbase));
	else if (b.poison_site)
		snprintf(site, sizeof(site), "0x%llx", (unsigned long long)b.poison_site);
	snprintf(line, sizeof(line),
		"heap-big-uaf: quarantine_pages=%llu poison_hits=%llu first_addr=0x%llx first_val=0x%llx free_site=%s double_frees=%llu",
		(unsigned long long)b.quarantine_pages, (unsigned long long)b.poison_hits, (unsigned long long)b.poison_addr,
		(unsigned long long)b.poison_val, site, (unsigned long long)b.double_frees);
	emit(NULL, line);
}
