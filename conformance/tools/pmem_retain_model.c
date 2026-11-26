/* P-MEM host MODEL of an allocator that never returns large blocks (LD_PRELOAD; a model, not a measurement of the console's libc).
 *
 * R43t on the console (vmmap anon-spans): hundreds to thousands of distinct anonymous regions of 64 KiB..1 MiB, ~150 KiB on average,
 * created at ~0.2 per GL transfer/submit and never returned after the client exits.  glibc returns a large free() at once (munmap),
 * so a host run cannot show that.  This preload makes every malloc-family request of at least PMEM_MODEL_MIN bytes (default 65536)
 * its own mapping (a separate VMA, page granular, a guard page after it) and makes free() of such a block a no-op: the mapping and its
 * pages stay.  Smaller requests go to glibc.  It exists so that "the same old code under an allocator that retains large blocks"
 * has a measurable region and RSS curve on the host; it proves nothing about which allocator the console has.
 *
 *   LD_PRELOAD=pmem_retain_model.so  PMEM_MODEL_MIN=bytes */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define WINDOW (UINT64_C(1) << 38)   /* 256 GiB of address space, reserved PROT_NONE, committed per block */
#define PAGE 4096u

static void *(*r_malloc)(size_t), *(*r_calloc)(size_t, size_t), *(*r_realloc)(void *, size_t), *(*r_memalign)(size_t, size_t);
static int (*r_posix_memalign)(void **, size_t, size_t);
static void (*r_free)(void *);
static size_t (*r_usable)(void *);
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *window, *bump;
static size_t min_size = 65536;
static volatile int state;
static char boot[1 << 16]; static size_t bootp;

static void *bootalloc(size_t n) { n = (n + 15) & ~(size_t)15; if (bootp + n > sizeof boot) abort(); void *p = boot + bootp; bootp += n; return p; }
static int inboot(void *p) { return (char *)p >= boot && (char *)p < boot + sizeof boot; }

static void init(void)
{
	if (state) return;
	state = 1;
	r_malloc = dlsym(RTLD_NEXT, "malloc"); r_calloc = dlsym(RTLD_NEXT, "calloc"); r_realloc = dlsym(RTLD_NEXT, "realloc");
	r_free = dlsym(RTLD_NEXT, "free"); r_memalign = dlsym(RTLD_NEXT, "memalign"); r_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
	r_usable = dlsym(RTLD_NEXT, "malloc_usable_size");
	const char *m = getenv("PMEM_MODEL_MIN");
	if (m) min_size = (size_t)atol(m);
	window = mmap(NULL, WINDOW, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	bump = window;
	state = 2;
}

static int ours(const void *p) { return window && (const uint8_t *)p >= window && (const uint8_t *)p < window + WINDOW; }

/* header page: payload size at its start; payload page-aligned after it; one guard page after the payload. */
static void *model_alloc(size_t n, size_t align)
{
	if (align < PAGE) align = PAGE;
	size_t span = PAGE + ((n + PAGE - 1) & ~(size_t)(PAGE - 1));
	pthread_mutex_lock(&mu);
	uintptr_t at = ((uintptr_t)bump + PAGE + align - 1) & ~(uintptr_t)(align - 1);   /* payload address, aligned */
	uint8_t *block = (uint8_t *)at - PAGE;
	if (block + span + PAGE > window + WINDOW) { pthread_mutex_unlock(&mu); errno = ENOMEM; return NULL; }
	bump = block + span + PAGE;
	pthread_mutex_unlock(&mu);
	if (mprotect(block, span, PROT_READ | PROT_WRITE)) return NULL;
	*(size_t *)block = n;
	return block + PAGE;
}

void *malloc(size_t n)
{
	if (!state) init();
	if (state != 2) return bootalloc(n);
	if (n >= min_size) return model_alloc(n, PAGE);
	return r_malloc(n);
}
void *calloc(size_t a, size_t b)
{
	if (state != 2) { if (!state) init(); if (state != 2) return bootalloc(a * b); }
	if (b && a > SIZE_MAX / b) { errno = ENOMEM; return NULL; }
	if (a * b >= min_size) return model_alloc(a * b, PAGE);   /* fresh anonymous pages are zero */
	return r_calloc(a, b);
}
void free(void *p)
{
	if (!p || inboot(p) || ours(p)) return;     /* the model: a large block is never returned */
	r_free(p);
}
void *realloc(void *q, size_t n)
{
	if (!state) init();
	if (!q) return malloc(n);
	if (inboot(q)) { void *p = malloc(n); if (p) memcpy(p, q, n < bootp ? n : bootp); return p; }
	if (ours(q)) {
		size_t old = *(size_t *)((uint8_t *)q - PAGE);
		void *p = malloc(n);
		if (p) memcpy(p, q, old < n ? old : n);
		return p;
	}
	if (n >= min_size) {
		size_t old = r_usable ? r_usable(q) : 0;
		void *p = model_alloc(n, PAGE);
		if (p) { memcpy(p, q, old < n ? old : n); r_free(q); }
		return p;
	}
	return r_realloc(q, n);
}
void *memalign(size_t a, size_t n)
{
	if (!state) init();
	if (state == 2 && n >= min_size && a <= (size_t)1 << 21) return model_alloc(n, a);
	return state == 2 ? r_memalign(a, n) : bootalloc(n);
}
int posix_memalign(void **o, size_t a, size_t n)
{
	if (!state) init();
	if (state == 2 && n >= min_size && a <= (size_t)1 << 21) { *o = model_alloc(n, a); return *o ? 0 : ENOMEM; }
	return state == 2 ? r_posix_memalign(o, a, n) : (*o = bootalloc(n), 0);
}
void *aligned_alloc(size_t a, size_t n) { return memalign(a, n); }
size_t malloc_usable_size(void *p)
{
	if (ours(p)) return *(size_t *)((uint8_t *)p - PAGE);
	return r_usable ? r_usable(p) : 0;
}
