/* A stand-in for libgallium/libvulkan: allocates through plain malloc/calloc/realloc/posix_memalign/mmap, linked with deps/mesa/ps5_alloc_dso_wrap.c
 * and --wrap, so every call reaches the executable's census through ps5wl_alloc_site_dso_event. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <sys/mman.h>
#include <string.h>

__attribute__((noinline)) void *dso_site_malloc(size_t n) { void *p = malloc(n); if (p) memset(p, 1, 1); return p; }
__attribute__((noinline)) void *dso_site_calloc(size_t n) { void *p = calloc(1, n); return p; }
__attribute__((noinline)) void *dso_site_aligned(size_t n) { void *p; return posix_memalign(&p, 64, n) ? NULL : p; }
__attribute__((noinline)) void *dso_site_realloc(void *q, size_t n) { return realloc(q, n); }
__attribute__((noinline)) void dso_site_free(void *p) { free(p); }
__attribute__((noinline)) void *dso_site_map(size_t n) { return mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); }
__attribute__((noinline)) void dso_site_unmap(void *p, size_t n) { munmap(p, n); }
/* a libc-made block handed to the DSO (glibc's strdup allocates inside libc, past every --wrap): the DSO's free must reach libc */
__attribute__((noinline)) void dso_site_free_foreign(void) { char *s = strdup("foreign"); free(s); }
