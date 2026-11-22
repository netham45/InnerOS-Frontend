#include "../src/backend/ps5/alloc_site.h"

#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <wlr/util/log.h>

static char lines[16][1024];
static unsigned line_count;
static pthread_barrier_t start;

typedef void *(*alloc_fn)(size_t);
typedef void *(*resize_fn)(void *, size_t);
typedef void (*free_fn)(void *);
typedef int (*unmap_fn)(void *, size_t);
static alloc_fn allocate, map_anon;
static free_fn release;

static void capture(enum wlr_log_importance importance, const char *fmt, va_list ap) {
	(void)importance;
	assert(line_count < 16);
	vsnprintf(lines[line_count++], sizeof(lines[0]), fmt, ap);
}

static void report(void) {
	line_count = 0;
	ps5wl_alloc_site_report();
	assert(line_count > 0);
	assert(strstr(lines[0], "scope=executable_link_relocations_and_instrumented_DSOs"));
}

static void growth(const char *kind, unsigned long long bytes) {
	char expected[128];
	snprintf(expected, sizeof(expected), "kind=%s delta=%llu live=%llu",
			kind, bytes, bytes);
	for (unsigned i = 1; i < line_count; ++i) {
		if (!strstr(lines[i], expected)) continue;
		char *caller_text = strstr(lines[i], " caller=");
		char *parent_text = strstr(lines[i], " parent=");
		void *caller = NULL, *parent = NULL;
		Dl_info info;
		assert(caller_text && parent_text);
		assert(sscanf(caller_text, " caller=%p", &caller) == 1);
		assert(sscanf(parent_text, " parent=%p", &parent) == 1);
		assert(caller && parent);
		assert(dladdr(caller, &info) && strstr(info.dli_fname, "alloc-site-dso"));
		assert(dladdr(parent, &info) && strstr(info.dli_fname, "alloc-site-dso"));
		return;
	}
	assert(!"DSO allocation must appear in the top-ten live growth sites");
}

static void no_growth(void) {
	for (unsigned i = 1; i < line_count; ++i)
		assert(!strstr(lines[i], "growth rank="));
	assert(strstr(lines[0], "unmatched_free=0"));
}

static void *worker(void *unused) {
	(void)unused;
	int rc = pthread_barrier_wait(&start);
	assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
	for (unsigned i = 0; i < 20000; ++i) {
		void *ptr = allocate(64);
		assert(ptr);
		release(ptr);
	}
	return NULL;
}

int main(int argc, char **argv) {
	assert(argc == 2);
	wlr_log_init(WLR_INFO, capture);
	/* RTLD_NOW and the missing-symbol failure make the diagnostic executable's
	 * narrow dynsym export observable; the DSO has a strong undefined hook. */
	assert(dlsym(RTLD_DEFAULT, "ps5wl_alloc_site_dso_event") == ps5wl_alloc_site_dso_event);
	void *module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	assert(module);
	allocate = (alloc_fn)dlsym(module, "fixture_alloc");
	resize_fn resize = (resize_fn)dlsym(module, "fixture_resize");
	release = (free_fn)dlsym(module, "fixture_free");
	map_anon = (alloc_fn)dlsym(module, "fixture_map");
	unmap_fn unmap_anon = (unmap_fn)dlsym(module, "fixture_unmap");
	assert(allocate && resize && release && map_anon && unmap_anon);

	void *ptr = allocate(1024 * 1024);
	assert(ptr);
	assert(line_count == 0); /* no per-allocation logging */
	report();
	growth("heap_requested", 1024 * 1024);
	ptr = resize(ptr, 2 * 1024 * 1024);
	assert(ptr);
	report();
	growth("heap_requested", 2 * 1024 * 1024);
	release(ptr);
	report();
	no_growth();
	ptr = allocate(1024 * 1024);
	assert(ptr);
	report();
	growth("heap_requested", 1024 * 1024);
	release(ptr);
	report();
	no_growth();

	ptr = map_anon(2 * 1024 * 1024);
	assert(ptr != MAP_FAILED);
	report();
	growth("anon_mmap_length", 2 * 1024 * 1024);
	assert(unmap_anon(ptr, 2 * 1024 * 1024) == 0);
	report();
	no_growth();
	ptr = map_anon(2 * 1024 * 1024);
	assert(ptr != MAP_FAILED);
	report();
	growth("anon_mmap_length", 2 * 1024 * 1024);
	assert(unmap_anon(ptr, 2 * 1024 * 1024) == 0);
	report();
	no_growth();

	assert(pthread_barrier_init(&start, NULL, 5) == 0);
	pthread_t threads[4];
	for (unsigned i = 0; i < 4; ++i)
		assert(pthread_create(&threads[i], NULL, worker, NULL) == 0);
	int rc = pthread_barrier_wait(&start);
	assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
	for (unsigned i = 0; i < 8; ++i) {
		/* The production sampler deliberately drops reports when a worker
		 * holds the trylock; only assert coverage once workers have joined. */
		line_count = 0;
		ps5wl_alloc_site_report();
	}
	struct timespec deadline;
	assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
	deadline.tv_sec += 10;
	for (unsigned i = 0; i < 4; ++i)
		assert(pthread_timedjoin_np(threads[i], NULL, &deadline) == 0);
	assert(pthread_barrier_destroy(&start) == 0);
	report();
	assert(!strstr(lines[0], "missed_lock=0 "));
	assert(dlclose(module) == 0);
	puts("alloc-site-dso-host: PASS");
	return 0;
}
