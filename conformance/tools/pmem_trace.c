/* P-MEM host tracer (LD_PRELOAD): per call-site counts of every large allocation and every address-space call of the process.
 *
 * Sites are call stacks (12 frames).  Tracked: malloc family of at least PMEM_MIN bytes (default 16384), mmap, munmap, mremap,
 * mprotect, madvise (the libc-internal calls of glibc are not interposable, so strace -f covers those; this tool covers what the
 * libraries call and which library code it was).  For every site: calls, frees (matched by pointer / by address range for
 * mmap), live count, live bytes, total bytes, smallest and largest size.  Dump to $PMEM_TRACE_OUT (appended) on SIGUSR1 and at
 * exit; the dump lists sites by call count.  Never prints from the traced paths.
 *
 *   LD_PRELOAD=pmem_trace.so PMEM_TRACE_OUT=file  (PMEM_MIN=bytes)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define DEPTH 12
#define SLOTS (1u << 21)
#define STKS 16384u

enum kind { K_MALLOC, K_MMAP, K_MUNMAP, K_MPROTECT, K_MADVISE, K_MREMAP, K_KINDS };
static const char *kind_name[K_KINDS] = { "malloc", "mmap", "munmap", "mprotect", "madvise", "mremap" };

struct ent { uintptr_t p; size_t n; uint32_t site; };   /* p==0 empty, 1 deleted */
struct site {
	uint64_t h; void *f[DEPTH]; int nf; uint32_t kind;
	uint64_t calls, frees, bytes, live_n, live_bytes; size_t smin, smax;
};
static struct ent *tab;
static struct site *sites;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static __thread int busy;
static size_t min_size = 16384;

static void *(*r_malloc)(size_t), *(*r_calloc)(size_t, size_t), *(*r_realloc)(void *, size_t), *(*r_memalign)(size_t, size_t);
static void *(*r_mmap)(void *, size_t, int, int, int, off_t);
static void *(*r_mremap)(void *, size_t, size_t, int, ...);
static void (*r_free)(void *);
static int (*r_posix_memalign)(void **, size_t, size_t), (*r_munmap)(void *, size_t), (*r_mprotect)(void *, size_t, int), (*r_madvise)(void *, size_t, int);
static int state;
static char boot[1 << 17]; static size_t bootp;
static void *bump(size_t n) { n = (n + 15) & ~(size_t)15; if (bootp + n > sizeof boot) abort(); void *p = boot + bootp; bootp += n; return p; }
static int inboot(void *p) { return (char *)p >= boot && (char *)p < boot + sizeof boot; }

static void init(void)
{
	if (state) return;
	state = 1;
	r_malloc = dlsym(RTLD_NEXT, "malloc"); r_calloc = dlsym(RTLD_NEXT, "calloc"); r_realloc = dlsym(RTLD_NEXT, "realloc"); r_free = dlsym(RTLD_NEXT, "free");
	r_memalign = dlsym(RTLD_NEXT, "memalign"); r_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
	r_mmap = dlsym(RTLD_NEXT, "mmap"); r_munmap = dlsym(RTLD_NEXT, "munmap"); r_mprotect = dlsym(RTLD_NEXT, "mprotect");
	r_madvise = dlsym(RTLD_NEXT, "madvise"); r_mremap = dlsym(RTLD_NEXT, "mremap");
	tab = r_mmap(0, sizeof(struct ent) * SLOTS, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	sites = r_mmap(0, sizeof(struct site) * STKS, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	const char *m = getenv("PMEM_MIN");
	if (m) min_size = (size_t)atol(m);
	state = 2;
}

static size_t hp(uintptr_t p) { return (p >> 4) * 0x9e3779b97f4a7c15ull >> 43 & (SLOTS - 1); }

static uint32_t site_id(uint32_t kind)
{
	void *f[DEPTH + 3];
	int n = backtrace(f, DEPTH + 3), s = getenv("PMEM_SKIP") ? atoi(getenv("PMEM_SKIP")) : 3;
	if (n < s) s = n;
	n -= s;
	if (n > DEPTH) n = DEPTH;
	uint64_t h = 1469598103934665603ull ^ kind;
	for (int i = 0; i < n; i++) { h ^= (uintptr_t)f[s + i]; h *= 1099511628211ull; }
	uint32_t i = (uint32_t)(h % STKS);
	for (uint32_t k = 0; k < STKS; k++, i = (i + 1) % STKS) {
		if (!sites[i].nf) { sites[i].h = h; sites[i].kind = kind; sites[i].nf = n ? n : 1; memcpy(sites[i].f, f + s, sizeof(void *) * n); sites[i].smin = (size_t)-1; return i; }
		if (sites[i].h == h) return i;
	}
	return 0;
}

static void note(uint32_t kind, uintptr_t p, size_t n, int track)
{
	if (state != 2 || busy) return;
	busy = 1;
	uint32_t id = site_id(kind);
	pthread_mutex_lock(&mu);
	struct site *s = &sites[id];
	s->calls++; s->bytes += n;
	if (n < s->smin) s->smin = n;
	if (n > s->smax) s->smax = n;
	if (track && p) {
		s->live_n++; s->live_bytes += n;
		for (size_t i = hp(p), k = 0; k < SLOTS; i = (i + 1) & (SLOTS - 1), k++)
			if (tab[i].p <= 1) { tab[i] = (struct ent){ p, n, id }; break; }
	}
	pthread_mutex_unlock(&mu);
	busy = 0;
}

static void forget(uintptr_t p)
{
	if (!p || state != 2) return;
	pthread_mutex_lock(&mu);
	for (size_t i = hp(p), k = 0; k < SLOTS; i = (i + 1) & (SLOTS - 1), k++) {
		if (tab[i].p == 0) break;
		if (tab[i].p == p) {
			struct site *s = &sites[tab[i].site];
			s->frees++; s->live_n--; s->live_bytes -= tab[i].n;
			tab[i].p = 1;
			break;
		}
	}
	pthread_mutex_unlock(&mu);
}

void *malloc(size_t n) { if (!state) init(); if (state != 2) return bump(n); void *p = r_malloc(n); if (p && n >= min_size) note(K_MALLOC, (uintptr_t)p, n, 1); return p; }
void *calloc(size_t a, size_t b) { if (state != 2) { if (!state) init(); if (state != 2) return bump(a * b); } void *p = r_calloc(a, b); if (p && a * b >= min_size) note(K_MALLOC, (uintptr_t)p, a * b, 1); return p; }
void *realloc(void *q, size_t n)
{
	if (!state) init();
	if (q && inboot(q)) { void *p = malloc(n); memcpy(p, q, n); return p; }
	if (q) forget((uintptr_t)q);
	void *p = r_realloc(q, n);
	if (p && n >= min_size) note(K_MALLOC, (uintptr_t)p, n, 1);
	return p;
}
void free(void *p) { if (!p || inboot(p)) return; if (state != 2) return; forget((uintptr_t)p); r_free(p); }
void *memalign(size_t a, size_t n) { if (!state) init(); void *p = r_memalign(a, n); if (p && n >= min_size) note(K_MALLOC, (uintptr_t)p, n, 1); return p; }
int posix_memalign(void **o, size_t a, size_t n) { if (!state) init(); int r = r_posix_memalign(o, a, n); if (!r && n >= min_size) note(K_MALLOC, (uintptr_t)*o, n, 1); return r; }
void *aligned_alloc(size_t a, size_t n) { return memalign(a, n); }

void *mmap(void *a, size_t n, int pr, int fl, int fd, off_t o)
{
	if (!state) init();
	void *p = r_mmap(a, n, pr, fl, fd, o);
	if (p != MAP_FAILED && state == 2 && (fl & MAP_ANONYMOUS)) note(K_MMAP, (uintptr_t)p, n, 1);
	return p;
}
int munmap(void *a, size_t n)
{
	if (!state) init();
	if (state == 2 && n < (1u << 30)) note(K_MUNMAP, (uintptr_t)a, n, 0);
	forget((uintptr_t)a);
	return r_munmap(a, n);
}
int mprotect(void *a, size_t n, int pr) { if (!state) init(); if (state == 2) note(K_MPROTECT, (uintptr_t)a, n, 0); return r_mprotect(a, n, pr); }
int madvise(void *a, size_t n, int adv) { if (!state) init(); if (state == 2) note(K_MADVISE, (uintptr_t)a, n, 0); return r_madvise(a, n, adv); }
void *mremap(void *old, size_t os, size_t ns, int fl, ...)
{
	if (!state) init();
	void *want = NULL;
	if (fl & MREMAP_FIXED) { va_list ap; va_start(ap, fl); want = va_arg(ap, void *); va_end(ap); }
	void *p = (fl & MREMAP_FIXED) ? r_mremap(old, os, ns, fl, want) : r_mremap(old, os, ns, fl);
	if (p != MAP_FAILED && state == 2) { forget((uintptr_t)old); note(K_MREMAP, (uintptr_t)p, ns, 1); }
	return p;
}

static void dump(void)
{
	if (state != 2) return;
	const char *path = getenv("PMEM_TRACE_OUT");
	FILE *f = fopen(path ? path : "/tmp/pmem_trace.out", "a");
	if (!f) return;
	busy = 1;
	pthread_mutex_lock(&mu);
	fprintf(f, "=== pmem-trace min=%zu\n", min_size);
	static uint8_t done[STKS];
	memset(done, 0, sizeof done);
	for (int top = 0; top < 40; top++) {
		uint32_t b = STKS;
		for (uint32_t i = 0; i < STKS; i++)
			if (sites[i].nf && !done[i] && (b == STKS || sites[i].calls > sites[b].calls)) b = i;
		if (b == STKS) break;
		done[b] = 1;
		struct site *s = &sites[b];
		fprintf(f, "--- #%d %s calls=%lu frees=%lu live=%lu live_bytes=%lu total_bytes=%lu size=[%zu..%zu]\n", top + 1, kind_name[s->kind],
		        (unsigned long)s->calls, (unsigned long)s->frees, (unsigned long)s->live_n, (unsigned long)s->live_bytes,
		        (unsigned long)s->bytes, s->smin == (size_t)-1 ? 0 : s->smin, s->smax);
		for (int k = 0; k < s->nf; k++) {
			Dl_info d;
			if (dladdr(s->f[k], &d) && d.dli_fname)
				fprintf(f, "    %s+0x%lx %s\n", d.dli_fname, (unsigned long)((char *)s->f[k] - (char *)d.dli_fbase), d.dli_sname ? d.dli_sname : "");
			else
				fprintf(f, "    %p\n", s->f[k]);
		}
	}
	pthread_mutex_unlock(&mu);
	busy = 0;
	fclose(f);
}
static void onusr1(int s) { (void)s; dump(); }
__attribute__((constructor)) static void ctor(void) { init(); signal(SIGUSR1, onusr1); }
__attribute__((destructor)) static void dtor(void) { dump(); }
