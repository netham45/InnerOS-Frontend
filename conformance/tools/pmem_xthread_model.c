/* P-MEM host MODEL of an allocator that never reuses a heap block freed by another thread than the one that allocated it (LD_PRELOAD).
 *
 *   LD_PRELOAD=pmem_xthread_model.so [PMEM_XMODEL_OUT=file]
 *
 * glibc gives a block freed by thread B back to the arena of thread A at once, so on the host a churn of blocks allocated by one thread and
 * freed by another costs nothing.  This model keeps every such block (the free is swallowed; the memory stays resident), which is what the
 * console's compositor looks like if its libc parks a cross-thread free where the allocating thread never takes it again (R45 / the R45b
 * sessions: ~200 bytes of never-returned anonymous memory per GL draw while the same code on glibc holds nothing).  It is an ASSUMPTION about the
 * console's allocator, used to show what the GL path's cross-thread churn turns into under it; conformance/drawgrowth.py --xmodel runs it.
 * Same-thread frees go to the real free.  At exit (and on SIGUSR2) one line "xmodel: retained_n=... retained_bytes=... xfree_n=..." is appended to
 * $PMEM_XMODEL_OUT. Never prints from the hooks. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define SLOTS (1u << 23)
struct slot { _Atomic uintptr_t p; uint32_t tag; };
static struct slot *tab;
static void *(*r_malloc)(size_t), *(*r_calloc)(size_t, size_t), *(*r_realloc)(void *, size_t), *(*r_memalign)(size_t, size_t),
    *(*r_aligned_alloc)(size_t, size_t);
static void (*r_free)(void *);
static int (*r_posix_memalign)(void **, size_t, size_t);
static volatile int state;
static char boot[1 << 16];
static size_t boot_used;
static atomic_ullong retained_n, retained_bytes, tracked_full;

static uint64_t mix(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
    return x;
}
static uint32_t tag(void) { return (uint32_t)(mix((uint64_t)(uintptr_t)pthread_self()) >> 32) | 1u; }
static int in_boot(const void *p) { return (const char *)p >= boot && (const char *)p < boot + sizeof boot; }

static void *bootalloc(size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (boot_used + n > sizeof boot) abort();
    void *p = boot + boot_used;
    boot_used += n;
    return p;
}

static void report(void)
{
    const char *path = getenv("PMEM_XMODEL_OUT");
    if (!path) return;
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "xmodel: retained_n=%llu retained_bytes=%llu tracked_full=%llu\n", (unsigned long long)atomic_load(&retained_n),
            (unsigned long long)atomic_load(&retained_bytes), (unsigned long long)atomic_load(&tracked_full));
    fclose(f);
}
static void on_usr2(int sig) { (void)sig; report(); }

static void init(void)
{
    if (state) return;
    state = 1;
    r_malloc = dlsym(RTLD_NEXT, "malloc"); r_calloc = dlsym(RTLD_NEXT, "calloc"); r_realloc = dlsym(RTLD_NEXT, "realloc");
    r_free = dlsym(RTLD_NEXT, "free"); r_memalign = dlsym(RTLD_NEXT, "memalign"); r_aligned_alloc = dlsym(RTLD_NEXT, "aligned_alloc");
    r_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
    tab = mmap(NULL, (size_t)SLOTS * sizeof *tab, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (tab == MAP_FAILED) abort();
    state = 2;
    signal(SIGUSR2, on_usr2);
    atexit(report);
}

/* lock-free open addressing: insert claims an empty slot (or a deleted one, p == 1) by CAS */
static void track(void *ptr)
{
    if (!ptr || state != 2) return;
    const uintptr_t p = (uintptr_t)ptr;
    uint64_t i = mix(p >> 4);
    for (unsigned n = 0; n < 4096; ++n, ++i) {
        struct slot *s = &tab[i & (SLOTS - 1u)];
        uintptr_t cur = atomic_load_explicit(&s->p, memory_order_relaxed);
        if (cur == 0 || cur == 1) {
            if (atomic_compare_exchange_strong(&s->p, &cur, p)) { s->tag = tag(); return; }
        }
    }
    atomic_fetch_add(&tracked_full, 1);
}

/* 1: the caller must swallow the free (another thread allocated the block) */
static int untrack_keep(void *ptr)
{
    if (state != 2) return 0;
    const uintptr_t p = (uintptr_t)ptr;
    uint64_t i = mix(p >> 4);
    for (unsigned n = 0; n < 4096; ++n, ++i) {
        struct slot *s = &tab[i & (SLOTS - 1u)];
        uintptr_t cur = atomic_load_explicit(&s->p, memory_order_relaxed);
        if (cur == 0) return 0;
        if (cur == p) {
            const uint32_t owner = s->tag;
            atomic_store(&s->p, (uintptr_t)1);
            if (owner != tag()) {
                atomic_fetch_add(&retained_n, 1);
                atomic_fetch_add(&retained_bytes, malloc_usable_size(ptr));
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

void *malloc(size_t n)
{
    if (state != 2) { if (state == 1) return bootalloc(n); init(); }
    void *p = r_malloc(n);
    track(p);
    return p;
}
void *calloc(size_t a, size_t b)
{
    if (state != 2) {
        if (state == 1) { void *p = bootalloc(a * b); memset(p, 0, a * b); return p; }
        init();
    }
    void *p = r_calloc(a, b);
    track(p);
    return p;
}
void free(void *p)
{
    if (!p || in_boot(p)) return;
    if (state != 2) init();
    if (untrack_keep(p)) return;
    r_free(p);
}
void *realloc(void *old, size_t n)
{
    if (state != 2) init();
    if (!old || in_boot(old)) {
        void *p = r_malloc(n);
        if (p && old) memcpy(p, old, n);
        track(p);
        return p;
    }
    if (untrack_keep(old)) {          /* another thread's block: a new block, the old one is kept */
        void *p = r_malloc(n);
        if (p) { size_t u = malloc_usable_size(old); memcpy(p, old, u < n ? u : n); }
        track(p);
        return p;
    }
    void *p = r_realloc(old, n);
    track(p ? p : NULL);
    return p;
}
int posix_memalign(void **out, size_t a, size_t n)
{
    if (state != 2) init();
    int rc = r_posix_memalign(out, a, n);
    if (!rc) track(*out);
    return rc;
}
void *memalign(size_t a, size_t n)
{
    if (state != 2) init();
    void *p = r_memalign(a, n);
    track(p);
    return p;
}
void *aligned_alloc(size_t a, size_t n)
{
    if (state != 2) init();
    void *p = r_aligned_alloc(a, n);
    track(p);
    return p;
}
