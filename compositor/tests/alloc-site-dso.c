#define _GNU_SOURCE
#include "../src/backend/ps5/alloc_site.h"

#include <stdlib.h>
#include <sys/mman.h>

/* Keep the call sites in this DSO: the host test checks the raw PC and parent
 * survive even though PS5 SDK dladdr cannot resolve custom-loaded DSOs. */
__attribute__((noinline)) static void record(void *old_ptr, void *new_ptr,
		size_t size, unsigned op, int flags) {
	ps5wl_alloc_site_dso_event(old_ptr, new_ptr, size,
			(uintptr_t)__builtin_return_address(0),
			(uintptr_t)&record, op, flags);
}

__attribute__((noinline)) void *fixture_alloc(size_t bytes) {
	void *ptr = malloc(bytes);
	if (ptr) record(NULL, ptr, bytes, PS5WL_ALLOC_HEAP, 0);
	return ptr;
}

__attribute__((noinline)) void *fixture_resize(void *old_ptr, size_t bytes) {
	void *ptr = realloc(old_ptr, bytes);
	if (ptr) record(old_ptr, ptr, bytes, PS5WL_REALLOC, 0);
	return ptr;
}

__attribute__((noinline)) void fixture_free(void *ptr) {
	if (!ptr) return;
	uintptr_t address = (uintptr_t)ptr;
	free(ptr);
	record((void *)address, NULL, 0, PS5WL_FREE, 0);
}

__attribute__((noinline)) void *fixture_map(size_t bytes) {
	void *ptr = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (ptr != MAP_FAILED)
		record(NULL, ptr, bytes, PS5WL_ANON_MMAP, MAP_PRIVATE | MAP_ANONYMOUS);
	return ptr;
}

__attribute__((noinline)) int fixture_unmap(void *ptr, size_t bytes) {
	int rc = munmap(ptr, bytes);
	if (!rc) record(ptr, NULL, bytes, PS5WL_MUNMAP, 0);
	return rc;
}
